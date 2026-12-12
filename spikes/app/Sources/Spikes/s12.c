// S1 (sign Mach-O on device + dlopen) and S2/S2' (signed non-dyld mapping via F_ADDFILESIGS_RETURN + mmap).
#include "spikes.h"
#include <dlfcn.h>
#include <errno.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#endif
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#ifdef __APPLE__
#include <sys/xattr.h>
#endif
#include <unistd.h>

#ifndef F_ADDFILESIGS_RETURN
#define F_ADDFILESIGS_RETURN 97
#endif
#ifndef F_ADDSIGS
#define F_ADDSIGS 59
#endif
#ifndef F_CHECK_LV
#define F_CHECK_LV 98
#endif
// Same layout as <sys/fcntl.h>; declared here in case the iOS SDK hides them. [VERIFY] against the SDK.
struct fs_sigs { off_t fs_file_start; void *fs_blob_start; size_t fs_blob_size; size_t fs_fsignatures_size; char fs_cdhash[20]; int fs_hash_type; };
struct fs_checklv { off_t lv_file_start; size_t lv_error_message_size; void *lv_error_message; };

static void os_version(spike_log_fn log) {
	char v[64] = ""; size_t n = sizeof v;
	sysctlbyname("kern.osversion", v, &n, NULL, 0);
	log("  kern.osversion=%s", v);
}

static int write_file(spike_log_fn log, const char *path, const uint8_t *p, size_t n) {
	unlink(path);
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0 || write(fd, p, n) != (ssize_t)n) { log("  write %s failed: errno=%d %s", path, errno, strerror(errno)); if (fd >= 0) close(fd); return -1; }
	close(fd);
	return 0;
}

static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

// Reads our own executable's SuperBlob and points s->ents/ents_der/ident at copies of its entitlements and
// CodeDirectory identifier. Returns 0 if both entitlement blobs were found.
const char *spike_ents_source;  // NULL = this process's executable; else another signed Mach-O (e.g. the host app)

int spike_borrow_own_entitlements(spike_log_fn log, struct spike_signer *s) {
#ifdef __APPLE__
	const char *path = spike_ents_source ? spike_ents_source : _dyld_get_image_name(0);
	int fd = open(path, O_RDONLY);
	uint8_t hdr[0x8000];
	if (fd < 0 || pread(fd, hdr, sizeof hdr, 0) < (ssize_t)sizeof(struct mach_header_64)) {
		log("  entitlement source %s unreadable: %s", path, strerror(errno)); if (fd >= 0) close(fd); return -1;
	}
	const struct mach_header_64 *mh = (const struct mach_header_64 *)hdr;
	const struct load_command *lc = (const struct load_command *)(mh + 1);
	const struct linkedit_data_command *cs = NULL;
	for (uint32_t i = 0; i < mh->ncmds && (const uint8_t *)lc < hdr + sizeof hdr - 8;
	     i++, lc = (const struct load_command *)((const char *)lc + lc->cmdsize))
		if (lc->cmd == LC_CODE_SIGNATURE) cs = (const struct linkedit_data_command *)lc;
	if (!cs) { log("  own signature: no LC_CODE_SIGNATURE"); close(fd); return -1; }
	uint8_t *sb = malloc(cs->datasize);
	ssize_t got = pread(fd, sb, cs->datasize, cs->dataoff);
	close(fd);
	if (got != (ssize_t)cs->datasize || rd32(sb) != 0xfade0cc0) { log("  own signature: unreadable"); free(sb); return -1; }
	uint32_t n = rd32(sb + 8);
	for (uint32_t i = 0; i < n; i++) {
		uint32_t type = rd32(sb + 12 + 8 * i), off = rd32(sb + 16 + 8 * i);
		const uint8_t *b = sb + off;
		if (type == 5) { s->ents = b; s->ents_len = rd32(b + 4); }
		if (type == 7) { s->ents_der = b; s->ents_der_len = rd32(b + 4); }
		if (type == 0) s->ident = (const char *)b + rd32(b + 20);  // CodeDirectory identOffset
	}
	log("  %s signature: ident=%s ents=%zu der=%zu", spike_ents_source ? "borrowed" : "own",
	    s->ident ? s->ident : "?", s->ents_len, s->ents_der_len);
	return s->ents && s->ents_der ? 0 : -1;  // sb stays allocated: the signer points into it
#else
	(void)log; (void)s;
	return -1;
#endif
}

// For non-Mach-O files Security.framework reads the signature from com.apple.cs.* xattrs, not from the file body.
static void set_cs_xattrs(spike_log_fn log, const char *path, const uint8_t *sb) {
#ifdef __APPLE__
	uint32_t n = rd32(sb + 8);
	for (uint32_t i = 0; i < n; i++) {
		uint32_t type = rd32(sb + 12 + 8 * i), off = rd32(sb + 16 + 8 * i);
		const char *name = type == 0 ? "com.apple.cs.CodeDirectory" : type == 2 ? "com.apple.cs.CodeRequirements"
		                 : type == 5 ? "com.apple.cs.CodeEntitlements" : type == 7 ? "com.apple.cs.CodeEntitlementsDER"
		                 : type == 0x10000 ? "com.apple.cs.CodeSignature" : NULL;
		if (!name) continue;
		// CodeSignature xattr = raw CMS DER (amfid failed to decode it with the 8-byte 0xfade0b01 wrapper); others = full blobs.
		uint32_t skip = type == 0x10000 ? 8 : 0, len = rd32(sb + off + 4) - skip;
		int r = setxattr(path, name, sb + off + skip, len, 0, 0);
		log("  setxattr %s (%u bytes) -> %d%s%s", name, len, r, r ? " " : "", r ? strerror(errno) : "");
	}
#else
	(void)log; (void)path; (void)sb;
#endif
}

void spike_s1(spike_log_fn log, const struct spike_signer *s, const char *path) {
	log("S1: sign a generated Mach-O dylib on device, then dlopen it");
	os_version(log);
	size_t len, code, boff, blen; char err[128];
	int answer = 40 + (int)(arc4random_uniform(1000));  // unique bytes per run -> new cdhash every time
	uint8_t *img = spike_build_image(1, answer, "com.fairyland.spike.s1", s, &len, &code, &boff, &blen, err, sizeof err);
	if (!img) { log("  FAIL build/sign: %s", err); return; }
	log("  built %zu bytes, signature %zu bytes at 0x%zx, expected answer %d", len, blen, boff, answer);
	if (write_file(log, path, img, len)) { free(img); return; }
	free(img);
	log("  dlopen(%s)... (a crash here = kernel rejected the signature)", path);
	void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
	if (!h) { log("  FAIL dlopen: %s", dlerror()); return; }
	int (*fn)(void) = (int (*)(void))dlsym(h, "s1_answer");
	if (!fn) { log("  FAIL dlsym: %s", dlerror()); return; }
	int got = fn();
	log("  s1_answer() = %d -> %s", got, got == answer ? "PASS" : "FAIL (wrong value)");
}

// Control: register our own (xtool-signed, already loaded) executable's signature the same way.
// Success here + failure on our blob => our blob is the problem, not the fcntl call.
static void control(spike_log_fn log) {
#ifdef __APPLE__
	const struct mach_header_64 *mh = (const struct mach_header_64 *)_dyld_get_image_header(0);
	const char *exe = _dyld_get_image_name(0);
	const struct load_command *lc = (const struct load_command *)(mh + 1);
	for (uint32_t i = 0; i < mh->ncmds; i++, lc = (const struct load_command *)((const char *)lc + lc->cmdsize)) {
		if (lc->cmd != LC_CODE_SIGNATURE) continue;
		const struct linkedit_data_command *cs = (const struct linkedit_data_command *)lc;
		int fd = open(exe, O_RDONLY);
		struct fs_sigs sig = {0, (void *)(uintptr_t)cs->dataoff, cs->datasize, 0, {0}, 0};
		int r = fcntl(fd, F_ADDFILESIGS_RETURN, &sig);
		log("  control (own executable, blob 0x%x+%u): F_ADDFILESIGS_RETURN -> %d errno=%d (%s) covered=0x%llx",
		    cs->dataoff, cs->datasize, r, r ? errno : 0, r ? strerror(errno) : "ok", (unsigned long long)sig.fs_file_start);
		close(fd);
		return;
	}
	log("  control: no LC_CODE_SIGNATURE in main executable?");
#else
	(void)log;
#endif
}

void spike_s2(spike_log_fn log, const struct spike_signer *s, const char *path, int macho) {
	log(macho ? "S2': Mach-O file, signature registered + mapped by us (no dyld)"
	          : "S2: ELF file, signature in xattrs + F_ADDSIGS, mapped by us");
	os_version(log);
	log("  sizeof(fsignatures)=%zu", sizeof(struct fs_sigs));
	control(log);
	size_t len, code, boff, blen; char err[128];
	int answer = 40 + (int)(arc4random_uniform(1000));
	uint8_t *img = spike_build_image(macho, answer, macho ? "com.fairyland.spike.s2m" : "com.fairyland.spike.s2",
	                                 s, &len, &code, &boff, &blen, err, sizeof err);
	if (!img) { log("  FAIL build/sign: %s", err); return; }
	log("  built %zu bytes, code at 0x%zx, signature %zu bytes at 0x%zx, expected %d", len, code, blen, boff, answer);
	// Non-Mach-O: amfid hashes the whole file, so the file must end at codeLimit. The signature lives in
	// com.apple.cs.* xattrs (for amfid) and is handed to the kernel from memory with F_ADDSIGS.
	if (write_file(log, path, img, macho ? len : boff)) { free(img); return; }
	if (!macho) set_cs_xattrs(log, path, img + boff);
	int fd = open(path, O_RDONLY);
	if (fd < 0) { log("  FAIL open: errno=%d %s", errno, strerror(errno)); free(img); return; }

	struct fs_sigs sig = {0};
	sig.fs_file_start = 0;
	sig.fs_blob_size = blen;
	int r;
	if (macho) {
		sig.fs_blob_start = (void *)(uintptr_t)boff;  // offset in file, as dyld passes it
		r = fcntl(fd, F_ADDFILESIGS_RETURN, &sig);
		log("  F_ADDFILESIGS_RETURN -> %d errno=%d (%s); covered up to 0x%llx", r, r ? errno : 0, r ? strerror(errno) : "ok",
		    (unsigned long long)sig.fs_file_start);
	} else {
		sig.fs_blob_start = img + boff;  // pointer to the blob in our memory
		r = fcntl(fd, F_ADDSIGS, &sig);
		log("  F_ADDSIGS (blob from memory) -> %d errno=%d (%s)", r, r ? errno : 0, r ? strerror(errno) : "ok");
	}
	free(img);
	if (r) { close(fd); log("  FAIL registering the signature"); return; }

	char msg[1024] = "";
	struct fs_checklv lv = {0, sizeof msg, msg};
	r = fcntl(fd, F_CHECK_LV, &lv);
	log("  F_CHECK_LV -> %d errno=%d message=\"%s\"", r, r ? errno : 0, msg);

	// Reserve 64 KiB, then map the 16 KiB code page MAP_FIXED at a 16K-aligned spot inside it.
	uint8_t *res = mmap(NULL, 0x10000, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
	uint8_t *at = (uint8_t *)(((uintptr_t)res + 0x7fff) & ~(uintptr_t)0x3fff);
	off_t page = (off_t)(code & ~(size_t)0x3fff);
	void *m = mmap(at, 0x4000, PROT_READ | PROT_EXEC, MAP_FIXED | MAP_PRIVATE, fd, page);
	log("  mmap(%p, 16K, R|X, FIXED|PRIVATE, fd, 0x%llx) -> %p errno=%d", (void *)at, (long long)page, m,
	    m == MAP_FAILED ? errno : 0);
	close(fd);
	if (m == MAP_FAILED) { log("  FAIL mmap: %s", strerror(errno)); return; }
	int (*fn)(void) = (int (*)(void))(at + (code - (size_t)page));
	log("  calling mapped code at %p... (a crash here = page not validated)", (void *)fn);
	int got = fn();
	log("  result = %d -> %s", got, got == answer ? "PASS" : "FAIL (wrong value)");
	munmap(res, 0x10000);
}

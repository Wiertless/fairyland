// S4: end-to-end smoke. A static busybox converted by lxconv (-t ios) is wrapped + signed ON DEVICE with
// lxconv's signer (lxmacho.c), registered with F_ADDFILESIGS_RETURN + F_CHECK_LV, its PT_LOADs mapped by us,
// and entered on a guest stack. Converted svc sites call s4_entry through lx_thread.syscall; a tiny syscall
// table logs every call and handles the few busybox needs for `echo`. PASS = guest wrote its text and called
// exit_group(0).
#include "spikes.h"
#include "macho.h"
#include "lx_abi.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

#define PG 0x4000ul

// Minimal ELF64 (Darwin has no <elf.h>)
typedef struct { unsigned char e_ident[16]; uint16_t e_type, e_machine; uint32_t e_version; uint64_t e_entry, e_phoff, e_shoff;
                 uint32_t e_flags; uint16_t e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx; } Elf64_Ehdr;
typedef struct { uint32_t p_type, p_flags; uint64_t p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align; } Elf64_Phdr;
enum { PT_LOAD = 1, PT_PHDR = 6, PF_X = 1, AT_NULL = 0, AT_PHDR = 3, AT_PHENT = 4, AT_PHNUM = 5, AT_PAGESZ = 6,
       AT_BASE = 7, AT_ENTRY = 9, AT_UID = 11, AT_EUID = 12, AT_GID = 13, AT_EGID = 14, AT_HWCAP = 16, AT_SECURE = 23,
       AT_RANDOM = 25 };

struct fs_sigs { off_t fs_file_start; void *fs_blob_start; size_t fs_blob_size; size_t fs_fsignatures_size;
                 char *fs_cdhash; int fs_hash_type; };
struct fs_checklv { off_t lv_file_start; size_t lv_error_message_size; void *lv_error_message; };
#ifndef F_ADDFILESIGS_RETURN
#define F_ADDFILESIGS_RETURN 97
#endif
#ifndef F_CHECK_LV
#define F_CHECK_LV 98
#endif

struct lx_thread { uint64_t x18, tp, syscall, pad[5]; };
_Static_assert(sizeof(struct lx_thread) == LX_THREAD_SIZE, "lx_thread");

static spike_log_fn L;
static sigjmp_buf back;
static int nsys, wrote, exit_code = -1;
static char out_text[256];
extern unsigned long spike_lx_key(void);

// Guest-visible syscalls (Linux aarch64 numbers). Runs on the guest stack.
long s4_syscall(long a0, long a1, long a2, long a3, long a4, long a5, long nr) {
	if (++nsys <= 100) L("  sys %ld (%lx, %lx, %lx, %lx)", nr, a0, a1, a2, a3);
	switch (nr) {
	case 96: case 172: case 178: return 1000;               // set_tid_address, getpid, gettid
	case 174: case 175: case 176: case 177: return 0;       // get[e]uid, get[e]gid
	case 134: case 135: return 0;                           // rt_sigaction, rt_sigprocmask
	case 29: return -25;                                    // ioctl: ENOTTY
	case 214: return -12;                                   // brk: ENOMEM, musl falls back to mmap
	case 64: case 66: {                                     // write, writev
		struct iovec one = {(void *)a1, (size_t)a2}, *iov = nr == 64 ? &one : (struct iovec *)a1;
		int cnt = nr == 64 ? 1 : (int)a2; long total = 0;
		for (int i = 0; i < cnt; i++) {
			size_t k = strlen(out_text), n = iov[i].iov_len;
			if (n > sizeof out_text - 1 - k) n = sizeof out_text - 1 - k;
			memcpy(out_text + k, iov[i].iov_base, n); out_text[k + n] = 0;
			total += (long)iov[i].iov_len;
		}
		wrote = 1;
		L("  guest fd %ld: \"%s\"", a0, out_text);
		return total;
	}
	case 222: {                                             // mmap: anonymous only
		if (!(a3 & 0x20)) return -19;
		void *p = mmap((void *)a0, (size_t)a1, (int)a2 & 3, MAP_PRIVATE | MAP_ANON | (a3 & 0x10 ? MAP_FIXED : 0), -1, 0);
		return p == MAP_FAILED ? -errno : (long)p;
	}
	case 215: return munmap((void *)a0, (size_t)a1) ? -errno : 0;
	case 226: return mprotect((void *)a0, (size_t)a1, (int)a2 & 3) ? -errno : 0;
	case 93: case 94: exit_code = (int)a0; siglongjmp(back, 1);
	}
	L("  -> ENOSYS");
	return -38;
}

// Called by svc stubs: x16 = lx_thread*, x30 = stub return, guest x0-x8 live, guest x16/x30 at [sp], [sp+8].
// Saves everything the C call may clobber (Linux syscalls preserve all registers but x0, incl. NZCV and SIMD).
void s4_entry(void);
__asm__(
	".text\n.p2align 2\n.globl _s4_entry\n_s4_entry:\n"
	"  sub sp, sp, #(16*12 + 16*24)\n"
	"  stp x1, x2, [sp, #0]\n  stp x3, x4, [sp, #16]\n  stp x5, x6, [sp, #32]\n  stp x7, x8, [sp, #48]\n"
	"  stp x9, x10, [sp, #64]\n  stp x11, x12, [sp, #80]\n  stp x13, x14, [sp, #96]\n  stp x15, x16, [sp, #112]\n"
	"  stp x17, x29, [sp, #128]\n  mrs x9, nzcv\n  stp x30, x9, [sp, #144]\n"
	"  add x9, sp, #192\n"
	"  stp q0, q1, [x9, #0]\n  stp q2, q3, [x9, #32]\n  stp q4, q5, [x9, #64]\n  stp q6, q7, [x9, #96]\n"
	"  stp q16, q17, [x9, #128]\n  stp q18, q19, [x9, #160]\n  stp q20, q21, [x9, #192]\n  stp q22, q23, [x9, #224]\n"
	"  stp q24, q25, [x9, #256]\n  stp q26, q27, [x9, #288]\n  stp q28, q29, [x9, #320]\n  stp q30, q31, [x9, #352]\n"
	"  mov x6, x8\n  mov x29, sp\n  bl _s4_syscall\n"
	"  add x9, sp, #192\n"
	"  ldp q0, q1, [x9, #0]\n  ldp q2, q3, [x9, #32]\n  ldp q4, q5, [x9, #64]\n  ldp q6, q7, [x9, #96]\n"
	"  ldp q16, q17, [x9, #128]\n  ldp q18, q19, [x9, #160]\n  ldp q20, q21, [x9, #192]\n  ldp q22, q23, [x9, #224]\n"
	"  ldp q24, q25, [x9, #256]\n  ldp q26, q27, [x9, #288]\n  ldp q28, q29, [x9, #320]\n  ldp q30, q31, [x9, #352]\n"
	"  ldp x30, x9, [sp, #144]\n  msr nzcv, x9\n  ldp x17, x29, [sp, #128]\n"
	"  ldp x1, x2, [sp, #0]\n  ldp x3, x4, [sp, #16]\n  ldp x5, x6, [sp, #32]\n  ldp x7, x8, [sp, #48]\n"
	"  ldp x9, x10, [sp, #64]\n  ldp x11, x12, [sp, #80]\n  ldp x13, x14, [sp, #96]\n  ldp x15, x16, [sp, #112]\n"
	"  add sp, sp, #(16*12 + 16*24)\n  ret\n"
	".globl _s4_enter\n_s4_enter:\n  mov sp, x0\n  mov x16, x1\n"
	"  mov x0, #0\n  mov x1, #0\n  mov x2, #0\n  mov x3, #0\n  mov x29, #0\n  mov x30, #0\n  br x16\n");
void s4_enter(uint64_t sp, uint64_t pc);

static void on_fault(int sig, siginfo_t *si, void *uc) {
	(void)uc;
	L("  guest fault: signal %d addr %p", sig, si->si_addr);
	exit_code = -100 - sig;
	siglongjmp(back, 1);
}

static uint8_t *slurp(const char *p, size_t *n) {
	int fd = open(p, O_RDONLY); struct stat st;
	if (fd < 0 || fstat(fd, &st)) { if (fd >= 0) close(fd); return NULL; }
	uint8_t *b = malloc((size_t)st.st_size);
	*n = (size_t)read(fd, b, (size_t)st.st_size);
	close(fd);
	return b;
}

static void run_one(spike_log_fn log, const struct spike_signer *ss, const char *path, const char *workdir, int is_bb);

// Runs every Documents/s4-*.elf (pushed by devloop). busybox gets `echo`; others run with no arguments.
void spike_s4(spike_log_fn log, const struct spike_signer *ss, const char *docs, const char *workdir) {
	L = log;
	log("S4: converted static ELFs, wrapped + signed on device, mapped by us, run to exit_group");
	DIR *d = opendir(docs);
	struct dirent *e;
	char path[1024];
	while (d && (e = readdir(d))) {
		size_t k = strlen(e->d_name);
		if (strncmp(e->d_name, "s4-", 3) || k < 8 || strcmp(e->d_name + k - 4, ".elf")) continue;
		snprintf(path, sizeof path, "%s/%s", docs, e->d_name);
		log("S4 %s", e->d_name);
		run_one(log, ss, path, workdir, !strcmp(e->d_name, "s4-busybox.elf"));
	}
	if (d) closedir(d);
}

static void run_one(spike_log_fn log, const struct spike_signer *ss, const char *elfpath, const char *workdir, int is_bb) {
	char path[1024];
	snprintf(path, sizeof path, "%s", elfpath);
	size_t n; uint8_t *elf = slurp(path, &n);
	if (!elf) { log("  FAIL: %s unreadable", path); return; }
	unsigned long key = spike_lx_key();
	if (key != LX_IOS_TSD_SLOT) { log("  FAIL: TSD key %lu != %d (stubs hardcode it)", key, LX_IOS_TSD_SLOT); return; }

	struct lx_signer s;
	memcpy(&s, ss, sizeof s);  // same layout as spike_signer
	_Static_assert(sizeof(struct lx_signer) == sizeof(struct spike_signer), "signer layout");
	char err[256]; size_t wn;
	uint8_t *w = lx_wrap_sign(elf, n, &s, &wn, err, sizeof err);
	if (!w) { log("  FAIL wrap/sign: %s", err); return; }
	size_t sig_off = (LXW_ELF_OFFSET + n + PG - 1) & ~(PG - 1);
	snprintf(path, sizeof path, "%s/s4-%u.bin", workdir, arc4random());
	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (fd < 0 || write(fd, w, wn) != (ssize_t)wn) { log("  FAIL write %s", path); return; }
	free(w);
	log("  wrapped %zu -> %zu bytes, signature at 0x%zx", n, wn, sig_off);
	struct fs_sigs sg = {0, (void *)(uintptr_t)sig_off, wn - sig_off, 0, 0, 0};
	int r = fcntl(fd, F_ADDFILESIGS_RETURN, &sg);
	log("  F_ADDFILESIGS_RETURN -> %d (%s), covered to 0x%llx", r, r ? strerror(errno) : "ok", (long long)sg.fs_file_start);
	if (r) return;
	char msg[512] = ""; struct fs_checklv lv = {0, sizeof msg, msg};
	r = fcntl(fd, F_CHECK_LV, &lv);
	log("  F_CHECK_LV -> %d \"%s\"", r, msg);

	// Map the PT_LOADs (ELF offsets + 16K) into a 16K-aligned reservation.
	const Elf64_Ehdr *eh = (const Elf64_Ehdr *)elf;
	const Elf64_Phdr *ph = (const Elf64_Phdr *)(elf + eh->e_phoff);
	uint64_t hi = 0, phdr = 0;
	for (int i = 0; i < eh->e_phnum; i++)
		if (ph[i].p_type == PT_LOAD && ph[i].p_vaddr + ph[i].p_memsz > hi) hi = ph[i].p_vaddr + ph[i].p_memsz;
	hi = (hi + PG - 1) & ~(PG - 1);
	uint8_t *res = mmap(NULL, hi + PG, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
	uint8_t *base = (uint8_t *)(((uintptr_t)res + PG - 1) & ~(PG - 1));
	for (int i = 0; i < eh->e_phnum; i++) {
		if (ph[i].p_type == PT_PHDR) phdr = (uint64_t)base + ph[i].p_vaddr;
		if (ph[i].p_type != PT_LOAD) continue;
		uint64_t start = ph[i].p_vaddr & ~(PG - 1), fend = ph[i].p_vaddr + ph[i].p_filesz;
		uint64_t mend = (ph[i].p_vaddr + ph[i].p_memsz + PG - 1) & ~(PG - 1);
		int x = ph[i].p_flags & PF_X, prot = PROT_READ | (x ? PROT_EXEC : PROT_WRITE);
		void *m = mmap(base + start, fend - start, prot, MAP_FIXED | MAP_PRIVATE, fd,
		               (off_t)((ph[i].p_offset & ~(PG - 1)) + LXW_ELF_OFFSET));
		log("  PT_LOAD vaddr 0x%llx %s -> %p%s%s", (long long)ph[i].p_vaddr, x ? "R-X" : "RW-", m,
		    m == MAP_FAILED ? " " : "", m == MAP_FAILED ? strerror(errno) : "");
		if (m == MAP_FAILED) return;
		if (!x) {
			uint64_t fpage = (fend + PG - 1) & ~(PG - 1);
			memset(base + fend, 0, fpage - fend);
			if (mend > fpage) mmap(base + fpage, mend - fpage, PROT_READ | PROT_WRITE, MAP_FIXED | MAP_PRIVATE | MAP_ANON, -1, 0);
		}
	}
	close(fd);
	if (!phdr) phdr = (uint64_t)base + eh->e_phoff;  // first PT_LOAD maps offset 0 at vaddr 0

	// Guest stack: argc, argv, envp, auxv.
	size_t ssz = 1 << 20;
	uint8_t *stk = mmap(NULL, ssz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
	char *strs = (char *)stk + ssz - 256;
	strcpy(strs, "busybox"); strcpy(strs + 16, "echo"); strcpy(strs + 32, "hello from linux on the iPad");
	uint8_t *rnd = (uint8_t *)strs - 16; arc4random_buf(rnd, 16);
	uint64_t *sp = (uint64_t *)(((uintptr_t)rnd - 64 * 8) & ~15ul), *q = sp;
	*q++ = 3; *q++ = (uint64_t)strs; *q++ = (uint64_t)(strs + 16); *q++ = (uint64_t)(strs + 32); *q++ = 0; *q++ = 0;
#define AUX(k, v) (*q++ = (k), *q++ = (uint64_t)(v))
	AUX(AT_PHDR, phdr); AUX(AT_PHENT, sizeof(Elf64_Phdr)); AUX(AT_PHNUM, eh->e_phnum); AUX(AT_PAGESZ, PG);
	AUX(AT_BASE, 0); AUX(AT_ENTRY, base + eh->e_entry); AUX(AT_RANDOM, rnd); AUX(AT_SECURE, 0);
	AUX(AT_UID, 0); AUX(AT_EUID, 0); AUX(AT_GID, 0); AUX(AT_EGID, 0); AUX(AT_HWCAP, 0); AUX(AT_NULL, 0);
#undef AUX

	static struct lx_thread thr;
	memset(&thr, 0, sizeof thr);
	thr.syscall = (uint64_t)s4_entry;
	pthread_setspecific((pthread_key_t)key, &thr);
	static uint8_t altstk[64 << 10];
	stack_t as = {.ss_sp = altstk, .ss_size = sizeof altstk};
	sigaltstack(&as, NULL);
	struct sigaction sa = {.sa_sigaction = on_fault, .sa_flags = SA_SIGINFO | SA_ONSTACK}, old[3];
	sigaction(SIGSEGV, &sa, &old[0]); sigaction(SIGBUS, &sa, &old[1]); sigaction(SIGILL, &sa, &old[2]);
	nsys = 0; wrote = 0; exit_code = -1; out_text[0] = 0;
	log("  entering guest at %p (base %p), sp %p", (void *)(base + eh->e_entry), (void *)base, (void *)sp);
	if (!sigsetjmp(back, 1)) s4_enter((uint64_t)sp, (uint64_t)(base + eh->e_entry));
	sigaction(SIGSEGV, &old[0], NULL); sigaction(SIGBUS, &old[1], NULL); sigaction(SIGILL, &old[2], NULL);
	log("  guest exit_group(%d) after %d syscalls -> %s", exit_code, nsys,
	    exit_code == 0 && (!is_bb || (wrote && strstr(out_text, "hello from linux"))) ? "PASS" : "FAIL");
	munmap(res, hi + PG); munmap(stk, ssz);
	free(elf);
}

// ELF loading. Executable segments come from Strategy A' wrappers (signed on first use, cached by content
// hash in cfg->cache); lxk maps the PT_LOADs itself at 16K granularity, then builds the Linux initial stack.
#include "lxk.h"
#include "macho.h"
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <sys/clonefile.h>

#define PG 0x4000ull

typedef struct { unsigned char e_ident[16]; uint16_t e_type, e_machine; uint32_t e_version; uint64_t e_entry, e_phoff, e_shoff;
                 uint32_t e_flags; uint16_t e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx; } Elf64_Ehdr;
typedef struct { uint32_t p_type, p_flags; uint64_t p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align; } Elf64_Phdr;
enum { PT_LOAD = 1, PT_INTERP = 3, PT_PHDR = 6, PF_X = 1, PF_W = 2, PF_R = 4 };

struct fs_sigs { off_t fs_file_start; void *fs_blob_start; size_t fs_blob_size; size_t fs_fsignatures_size;
                 char *fs_cdhash; int fs_hash_type; };
#ifndef F_ADDFILESIGS_RETURN
#define F_ADDFILESIGS_RETURN 97
#endif

static uint8_t *slurp_fd(int fd, size_t *n) {
	struct stat st;
	if (fstat(fd, &st)) return NULL;
	uint8_t *b = malloc((size_t)st.st_size + 1);
	size_t got = 0;
	while (b && got < (size_t)st.st_size) {
		ssize_t k = pread(fd, b + got, (size_t)st.st_size - got, (off_t)got);
		if (k <= 0) { free(b); return NULL; }
		got += (size_t)k;
	}
	*n = got;
	return b;
}

// Opens the wrapper `src` (any cache) from this process's exec cache, cloning or copying it there first.
static int exec_open(const char *src, char *own) {
	const char *dir = lxk_cfg->exec_cache ? lxk_cfg->exec_cache : lxk_cfg->cache;
	const char *base = strrchr(src, '/');
	base = base ? base + 1 : src;
	snprintf(own, 1200, "%s/%s", dir, base);
	int w = open(own, O_RDONLY | O_CLOEXEC);
	if (w >= 0 || !strcmp(own, src)) return w >= 0 ? w : -2;
	char tmp[1300];
	snprintf(tmp, sizeof tmp, "%s.%d.tmp", own, getpid());
	unlink(tmp);
	if (clonefile(src, tmp, 0)) {  // copy-on-write clone where the volume allows it, else a plain copy
		size_t n;
		int s = open(src, O_RDONLY | O_CLOEXEC);
		uint8_t *b = s >= 0 ? slurp_fd(s, &n) : NULL;
		if (s >= 0) close(s);
		int t = b ? open(tmp, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644) : -1;
		int ok = t >= 0 && write(t, b, n) == (ssize_t)n;
		if (t >= 0) close(t);
		free(b);
		if (!ok) { LOG("[lxk] exec cache copy %s failed", own); unlink(tmp); return -5; }
	}
	if (rename(tmp, own)) { unlink(tmp); return -5; }
	return open(own, O_RDONLY | O_CLOEXEC);
}

// Returns an fd of the signed wrapper of the ELF open at `fd` (registered with the kernel), or -errno.
// The wrapper is named by the ELF's sha256. Hashing a big library (libLLVM: 130 MB) costs ~0.3 s per process, so
// <cache>/idx/<dev>.<ino>.<mtime>.<size> (a symlink to the wrapper) remembers the hash of a file that did not change.
static int wrapper_make(int fd, char *path, size_t *np, const char *key);
static int wrapper_register(int w, const char *path, uint64_t sig_off);
static int wrapper_fd(int fd, char *path, uint64_t *sigoff) {
	struct stat st;
	char key[1300];
	int w = -1;
	if (!fstat(fd, &st)) {
		snprintf(key, sizeof key, "%s/idx/%llx.%llx.%lld.%09ld.%lld", lxk_cfg->cache, (unsigned long long)st.st_dev,
		         (unsigned long long)st.st_ino, (long long)st.st_mtimespec.tv_sec, st.st_mtimespec.tv_nsec,
		         (long long)st.st_size);
		ssize_t r = readlink(key, path, 1199);
		if (r > 0) { path[r] = 0; w = open(path, O_RDONLY | O_CLOEXEC); }
	} else key[0] = 0;
	size_t n = (size_t)st.st_size;
	if (w < 0) w = wrapper_make(fd, path, &n, key);
	if (w < 0) return w;
	*sigoff = (LXW_ELF_OFFSET + n + PG - 1) & ~(PG - 1);
	if (lxk_cfg->exec_cache) {
		close(w);
		char own[1200];
		if ((w = exec_open(path, own)) < 0) return w;
		snprintf(path, 1200, "%s", own);
	}
	return wrapper_register(w, path, *sigoff);
}

// Hashes the ELF, creates its wrapper if missing and records it in the index (key "" = none). Returns an open fd.
static int wrapper_make(int fd, char *path, size_t *np, const char *key) {
	size_t n;
	uint8_t *elf = slurp_fd(fd, &n), h[32];
	if (!elf) return -5;
	*np = n;
	lx_sha256(elf, n, h);
	char tmp[1300];
	int k = snprintf(path, 1200, "%s/", lxk_cfg->cache);
	for (int i = 0; i < 32; i++) k += snprintf(path + k, 1200 - (size_t)k, "%02x", h[i]);
	snprintf(path + k, 1200 - (size_t)k, ".lxw");
	int w = open(path, O_RDONLY | O_CLOEXEC);
	if (w < 0) {
		char err[256];
		size_t wn;
		uint8_t *img = lx_wrap_sign(elf, n, lxk_cfg->signer, &wn, err, sizeof err);
		if (!img) { LOG("[lxk] sign: %s", err); free(elf); return -8; }
		snprintf(tmp, sizeof tmp, "%s.%d.tmp", path, getpid());
		int t = open(tmp, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
		int ok = t >= 0 && write(t, img, wn) == (ssize_t)wn;
		if (t >= 0) close(t);
		free(img);
		if (!ok || rename(tmp, path)) { LOG("[lxk] cache write %s failed", path); unlink(tmp); free(elf); return -5; }
		w = open(path, O_RDONLY | O_CLOEXEC);
	}
	free(elf);
	if (w < 0) return -5;
	if (key[0]) {  // atomic: a racing process either sees no link or the complete one
		char ktmp[1320], dir[1300];
		snprintf(dir, sizeof dir, "%s/idx", lxk_cfg->cache);
		mkdir(dir, 0755);
		snprintf(ktmp, sizeof ktmp, "%s.%d.tmp", key, getpid());
		unlink(ktmp);
		if (symlink(path, ktmp) || rename(ktmp, key)) unlink(ktmp);
	}
	return w;
}

// Registers the signature of the wrapper open at w (in this process). Returns w, or -errno (w closed).
static int wrapper_register(int w, const char *path, uint64_t sig_off) {
	struct stat st;
	fstat(w, &st);
	struct fs_sigs sg = {0, (void *)(uintptr_t)sig_off, (size_t)st.st_size - sig_off, 0, 0, 0};
	if (fcntl(w, F_ADDFILESIGS_RETURN, &sg)) {
		LOG("[lxk] F_ADDFILESIGS_RETURN %s: %s", path, strerror(errno));
		close(w);
		return -8;
	}
	return w;
}

int lx_wrapper_open(const char *path, char *own, uint64_t sigoff) {
	int w = exec_open(path, own);
	return w < 0 ? w : wrapper_register(w, own, sigoff);
}

// ---- places (struct lx_place) ----
const struct lx_place *lx_places;

const struct lx_place *lx_place_find(const struct lx_place *k) {
	uint64_t h = (k->ino ^ k->mtime * 0x9e3779b97f4a7c15ull ^ k->size << 32) * 0xff51afd7ed558ccdull;
	for (unsigned i = 0; lx_places && i < 64; i++) {
		const struct lx_place *p = &lx_places[((h >> 40) + i) % LX_NPLACE];
		if (!atomic_load_explicit(&p->addr, memory_order_acquire)) return p;
		if (p->ino == k->ino && p->mtime == k->mtime && p->size == k->size && p->dev == k->dev && (!k->len || p->len == k->len)) return p;
	}
	return NULL;
}

// The code of an ELF file: its wrapper (w: -1 until it is needed), and where the file goes (0: anywhere)
struct code { int w; char path[1200]; uint64_t sigoff, at; };

static int place_key(int fd, uint64_t len, struct lx_place *k) {
	struct stat st;
	if (fstat(fd, &st)) return -1;
	*k = (struct lx_place){(uint64_t)st.st_dev, (uint64_t)st.st_ino, (uint64_t)st.st_size,
	                       (uint64_t)st.st_mtimespec.tv_sec * 1000000000u + (uint64_t)st.st_mtimespec.tv_nsec, len, {0}, 0};
	return 0;
}

// len: the address space the file takes, 0 if it has its place already. -> 0, or -errno
static int code_find(int fd, uint64_t len, struct code *c) {
	struct lx_place k;
	c->w = -1, c->at = 0;
	const struct lx_place *p = place_key(fd, (len + PG - 1) & ~(PG - 1), &k) ? NULL : lx_place_find(&k);
	if (p && p->addr) {
		int n = snprintf(c->path, sizeof c->path - 80, "%s/", lxk_cfg->exec_cache ? lxk_cfg->exec_cache : lxk_cfg->cache);
		for (int i = 0; i < 32; i++) n += snprintf(c->path + n, 3, "%02x", p->sha[i]);
		strcpy(c->path + n, ".lxw");
		c->sigoff = (LXW_ELF_OFFSET + k.size + PG - 1) & ~(PG - 1);
		c->at = lx_jit_on ? 0 : p->addr;  // (a JIT asks for memory near its program: beside the window, at the arena's top)
		return 0;
	}
	// ENOEXEC: musl's ld.so then says "Error loading shared library X: Exec format error"
	// shortcut: only the "failed" mark is checked here; an unconverted file whose converted copy could not be written
	// (read-only file) still maps raw. Check the ELF itself if that shows up.
	if (lx_conv_failed_fd(fd)) return -8;
	if ((c->w = wrapper_fd(fd, c->path, &c->sigoff)) < 0) return c->w;
	const char *name = strrchr(c->path, '/') + 1;
	for (int i = 0; i < 32; i++) sscanf(name + 2 * i, "%2hhx", &k.sha[i]);
	if (p && len && !lx_jit_on) c->at = lk_place(&k);
	return 0;
}

static long map_code(struct code *c, uint64_t addr, size_t len, uint64_t off) {
	long a = lx_vm_map(addr, len, PROT_READ | PROT_EXEC, 0, c->w, (int64_t)(off + LXW_ELF_OFFSET), 1, LX_VMA_EXEC, c->path);
	if (a == -11 && c->w < 0) {  // not there from an earlier guest
		char src[1300];  // the wrapper of the common cache, for the first time in this process's
		snprintf(src, sizeof src, "%s/%s", lxk_cfg->cache, strrchr(c->path, '/') + 1);
		if ((c->w = lx_wrapper_open(src, c->path, c->sigoff)) < 0) { long e = c->w; c->w = -1; return e; }
		a = lx_vm_map(addr, len, PROT_READ | PROT_EXEC, 0, c->w, (int64_t)(off + LXW_ELF_OFFSET), 1, LX_VMA_EXEC, c->path);
	}
	if (a > 0) {
		struct lx_vma *v = (struct lx_vma *)lx_vm_find((uint64_t)a);
		if (v) v->sigoff = c->sigoff;
	}
	return a;
}

static int read_phdrs(int fd, Elf64_Ehdr *eh, Elf64_Phdr ph[64]) {  // -> how many, or -1: no aarch64 ELF
	if (pread(fd, eh, sizeof *eh, 0) != sizeof *eh || memcmp(eh->e_ident, "\x7f" "ELF", 4) || eh->e_machine != 183 || eh->e_phnum > 64) return -1;
	return pread(fd, ph, eh->e_phnum * sizeof *ph, (off_t)eh->e_phoff) == (ssize_t)(eh->e_phnum * sizeof *ph) ? eh->e_phnum : -1;
}

long lx_map_exec(int fd, uint64_t addr, size_t len, uint64_t off, int fixed) {
	struct code c;
	int e = code_find(fd, fixed || addr || off ? 0 : len, &c);
	if (e) return e;
	long a = -1;
	if (fixed) a = map_code(&c, addr, len, off);
	else {
		// musl's ld.so maps a whole library at once with the first LOAD's protection (r-x for GNU ld output), then
		// MAP_FIXEDs the other segments over that span. Signed code cannot be replaced on iOS, so only the executable
		// segment's pages become code; the rest of the span is reserved for those MAP_FIXEDs.
		uint64_t code = len;
		Elf64_Ehdr eh;
		Elf64_Phdr ph[64];
		for (int i = 0, n = read_phdrs(fd, &eh, ph); i < n; i++) {
			uint64_t lo = ph[i].p_offset & ~(uint64_t)(PG - 1), hi = ph[i].p_offset + ph[i].p_filesz;
			if (ph[i].p_type != 1 || !(ph[i].p_flags & 1) || off < lo || off >= hi) continue;
			hi = (hi + PG - 1) & ~(uint64_t)(PG - 1);
			if (hi - off < code) code = hi - off;
			break;
		}
		if (c.at && !addr && !off) a = lx_vm_map_at(c.at, len, PROT_NONE, -1, c.path);
		if (a < 0) a = lx_vm_map(addr, len, PROT_NONE, 0, -1, 0, 0, LX_VMA_ANON, NULL);
		long r = a < 0 ? a : map_code(&c, (uint64_t)a, code, off);
		if (a > 0 && r < 0) lx_vm_unmap((uint64_t)a, len);
		a = r;
	}
	if (c.w >= 0) close(c.w);
	return a;
}

// The first mapping of a library that begins with read-only data (ld.lld): all of its address space, which its other
// segments then go over. Known by its length: what ld.so asks for, not a program that reads the file.
long lx_map_head(int fd, uint64_t len, int prot) {
	struct lx_place k;
	struct code c;
	if (!lx_places || lx_jit_on || place_key(fd, (len + PG - 1) & ~(PG - 1), &k)) return -1;
	const struct lx_place *p = lx_place_find(&k);
	if (!p) return -1;
	if (!p->addr) {
		Elf64_Ehdr eh;
		Elf64_Phdr ph[64];
		uint64_t lo = ~0ull, hi = 0, al = PG;
		int code = 0, n = read_phdrs(fd, &eh, ph);
		for (int i = 0; i < n; i++) {
			if (ph[i].p_type != PT_LOAD) continue;
			if (ph[i].p_vaddr < lo) lo = ph[i].p_vaddr;
			if (ph[i].p_vaddr + ph[i].p_memsz > hi) hi = ph[i].p_vaddr + ph[i].p_memsz;
			if (ph[i].p_align > al) al = ph[i].p_align;
			code |= ph[i].p_flags & PF_X;
		}
		hi = ((hi + PG - 1) & ~(PG - 1)) - (lo & ~(PG - 1));
		if (n < 0 || !code || eh.e_type != 3 || (k.len != hi && k.len != ((hi + al + PG - 1) & ~(PG - 1)))) return -1;  // glibc: room to align it
	}
	if (code_find(fd, len, &c)) return -1;
	if (c.w >= 0) close(c.w);
	return c.at ? lx_vm_map_at(c.at, len, prot, fd, c.path) : -1;
}

struct image { uint64_t base, entry, phdr; uint16_t phnum, rebased; char interp[256]; };

// Adds base to the 8-byte word at va, which must lie in a non-executable PT_LOAD (mapped writable so far).
static int relocate(const Elf64_Phdr *ph, int phnum, uint64_t base, uint64_t va) {
	for (int i = 0; i < phnum; i++)
		if (ph[i].p_type == PT_LOAD && !(ph[i].p_flags & PF_X) && va >= ph[i].p_vaddr && va + 8 <= ph[i].p_vaddr + ph[i].p_memsz) {
			*(uint64_t *)(base + va) += base;
			return 0;
		}
	return -1;
}

// PT_LX_RELR of a rebased ET_EXEC (lx_abi.h): the absolute pointers in its data get the load base.
static int apply_relr(int fd, const Elf64_Phdr *r, const Elf64_Phdr *ph, int phnum, uint64_t base) {
	if (r->p_filesz % 8 || r->p_filesz > (64u << 20)) return -1;
	uint64_t *t = malloc(r->p_filesz + 8), where = 0;
	int bad = !t || pread(fd, t, r->p_filesz, (off_t)r->p_offset) != (ssize_t)r->p_filesz;
	for (size_t i = 0; !bad && i < r->p_filesz / 8; i++) {
		uint64_t e = t[i];
		if (!(e & 1)) { bad = relocate(ph, phnum, base, e); where = e + 8; continue; }
		for (int b = 0; e >>= 1; b++) if (e & 1) bad |= relocate(ph, phnum, base, where + 8 * (uint64_t)b);
		where += 63 * 8;
	}
	free(t);
	return bad ? -1 : 0;
}

// execve's format checks, before the old image goes: what map_image would refuse, for the ELF and its interpreter.
static int elf_check(const char *hp, char *interp, size_t cap) {
	int fd = open(hp, O_RDONLY | O_CLOEXEC);
	if (fd < 0) return (int)lx_err(errno);
	Elf64_Ehdr eh;
	Elf64_Phdr ph[64];
	int ok = pread(fd, &eh, sizeof eh, 0) == sizeof eh && !memcmp(eh.e_ident, "\x7f" "ELF\2\1", 6) && eh.e_machine == 183 &&
	         eh.e_type == 3 && eh.e_phnum <= 64 &&
	         pread(fd, ph, eh.e_phnum * sizeof *ph, (off_t)eh.e_phoff) == (ssize_t)(eh.e_phnum * sizeof *ph);
	for (int i = 0; ok && i < eh.e_phnum; i++) {
		if (ph[i].p_type == PT_LOAD && (ph[i].p_vaddr - ph[i].p_offset) % PG) ok = 0;
		if (ph[i].p_type != PT_INTERP || !cap) continue;
		ok = ph[i].p_filesz < cap && pread(fd, interp, ph[i].p_filesz, (off_t)ph[i].p_offset) == (ssize_t)ph[i].p_filesz;
		if (ok) interp[ph[i].p_filesz] = 0;
	}
	close(fd);
	return ok ? 0 : -8;
}

int lx_elf_check(const char *hp) {
	char interp[256] = "", ihp[1200];
	int e = elf_check(hp, interp, sizeof interp);
	if (e || !*interp) return e;
	if ((e = lx_path(-100, interp, ihp, sizeof ihp)) || (e = lx_exec_stat(ihp))) return e;
	if ((e = lx_conv_maybe(ihp)) || elf_check(ihp, NULL, 0)) return -80;  // ELIBBAD
	return 0;
}

// Maps the ELF at host path `hp`. Only ET_DYN (PIE / shared objects): iOS reserves the low 4 GiB
// (__PAGEZERO) where non-PIE executables want to live; lxconv rebases those to ET_DYN (PT_LX_RELR).
static int map_image(const char *hp, struct image *im) {
	int e = lx_conv_maybe(hp);
	if (e) return e;
	int fd = open(hp, O_RDONLY | O_CLOEXEC);
	if (fd < 0) return (int)lx_err(errno);
	Elf64_Ehdr eh;
	Elf64_Phdr ph[64];
	if (read_phdrs(fd, &eh, ph) < 0) { close(fd); return -8; }  // ENOEXEC
	if (eh.e_type != 3) { LOG("[lxk] %s: not PIE (e_type %d)", hp, eh.e_type); close(fd); return -8; }
	uint64_t lo = ~0ull, hi = 0;
	int code = 0;
	im->interp[0] = 0;
	im->phdr = 0;
	for (int i = 0; i < eh.e_phnum; i++) {
		if (ph[i].p_type == PT_INTERP && ph[i].p_filesz < sizeof im->interp) {
			pread(fd, im->interp, ph[i].p_filesz, (off_t)ph[i].p_offset);
			im->interp[ph[i].p_filesz] = 0;
		}
		if (ph[i].p_type != PT_LOAD) continue;
		if ((ph[i].p_vaddr - ph[i].p_offset) % PG) { LOG("[lxk] %s: PT_LOAD not 16K-congruent", hp); close(fd); return -8; }
		if (ph[i].p_vaddr < lo) lo = ph[i].p_vaddr;
		if (ph[i].p_vaddr + ph[i].p_memsz > hi) hi = ph[i].p_vaddr + ph[i].p_memsz;
		code |= ph[i].p_flags & PF_X;
	}
	lo &= ~(PG - 1);
	hi = (hi + PG - 1) & ~(PG - 1);
	struct code c = {.w = -1};
	if (code && code_find(fd, hi - lo, &c)) { close(fd); return -8; }
	long res = c.at ? lx_vm_map_at(c.at, hi - lo, PROT_NONE, -1, c.path) : -1;
	if (res < 0) res = lx_vm_map(0, hi - lo, PROT_NONE, 0, -1, 0, 0, LX_VMA_ANON, NULL);
	if (res < 0) { if (c.w >= 0) close(c.w); close(fd); return -12; }
	uint64_t base = (uint64_t)res - lo;
	for (int i = 0; i < eh.e_phnum; i++) {
		const Elf64_Phdr *p = &ph[i];
		if (p->p_type == PT_PHDR) im->phdr = base + p->p_vaddr;
		if (p->p_type != PT_LOAD) continue;
		if (!im->phdr && eh.e_phoff >= p->p_offset && eh.e_phoff < p->p_offset + p->p_filesz)
			im->phdr = base + p->p_vaddr + (eh.e_phoff - p->p_offset);
		uint64_t start = p->p_vaddr & ~(PG - 1), fend = p->p_vaddr + p->p_filesz;
		uint64_t mend = (p->p_vaddr + p->p_memsz + PG - 1) & ~(PG - 1);
		uint64_t foff = p->p_offset & ~(PG - 1);
		int prot = (p->p_flags & PF_R ? PROT_READ : 0) | (p->p_flags & PF_W ? PROT_WRITE : 0);
		long m = 0;
		if (p->p_flags & PF_X) {
			if (p->p_flags & PF_W) { LOG("[lxk] %s: W+X segment", hp); goto fail; }
			m = map_code(&c, base + start, fend - start, foff);
		} else if (p->p_filesz) {
			m = lx_vm_map(base + start, fend - start, prot | PROT_WRITE, 0, fd, (int64_t)foff, 1, LX_VMA_ANON, NULL);
		}
		if (m < 0) { LOG("[lxk] %s: mmap segment %d: %ld", hp, i, m); goto fail; }
		if (!(p->p_flags & PF_X)) {
			uint64_t fpage = (fend + PG - 1) & ~(PG - 1);
			if (p->p_filesz) memset((void *)(base + fend), 0, fpage - fend);  // bss start inside the last file page
			if (mend > fpage && lx_vm_map(base + fpage, mend - fpage, prot | PROT_WRITE, 0, -1, 0, 1, LX_VMA_ANON, NULL) < 0)
				goto fail;
		}
	}
	im->rebased = 0;
	for (int i = 0; i < eh.e_phnum; i++)
		if (ph[i].p_type == PT_LX_RELR && (im->rebased = 1) && apply_relr(fd, &ph[i], ph, eh.e_phnum, base)) {
			LOG("[lxk] %s: bad PT_LX_RELR", hp);
			goto fail;
		}
	for (int i = 0; i < eh.e_phnum; i++) {  // read-only data: after the relocations
		const Elf64_Phdr *p = &ph[i];
		if (p->p_type == PT_LOAD && !(p->p_flags & (PF_X | PF_W)))
			lx_vm_protect(base + (p->p_vaddr & ~(PG - 1)), ((p->p_vaddr + p->p_memsz + PG - 1) & ~(PG - 1)) - (p->p_vaddr & ~(PG - 1)),
			              p->p_flags & PF_R ? PROT_READ : 0);
	}
	if (c.w >= 0) close(c.w);
	close(fd);
	im->base = base;
	im->entry = base + eh.e_entry;
	im->phnum = eh.e_phnum;
	return 0;
fail:
	if (c.w >= 0) close(c.w);
	close(fd);
	lx_vm_unmap((uint64_t)res, hi - lo);
	return -8;
}

// Guest vDSO (AT_SYSINFO_EHDR): what musl's __vdsosym, ld.so and Go's runtime read (Ehdr, PT_LOAD then PT_DYNAMIC,
// DT_HASH, DT_SYMTAB, DT_STRTAB, and Linux's symbol versions: Go dereferences DT_VERDEF without a check), exporting
// __kernel_clock_gettime@LINUX_2.6.39 as Linux's arm64 vDSO does.
// Its code is a trampoline into lxk through the thread's lx_thread (pad[2]), not an lxk address: a forked child
// has lxk elsewhere (ASLR) but inherits the guest's memory, musl's cached vDSO pointer included. The image is
// written to the cache and mapped like any guest code (signed wrapper), so fork and exec carry it as an EXEC vma.
static const uint32_t vdso_code[] = {
	0xD53BD070u,                                    // mrs x16, tpidrro_el0
	0xF9400210u | (LX_IOS_TSD_SLOT << 10),          // ldr x16, [x16, #LX_IOS_TSD_SLOT*8]  (lx_thread)
	0xF9400210u | (LX_THREAD_VDSO / 8 << 10),       // ldr x16, [x16, #LX_THREAD_VDSO]
	0xD61F0200u,                                    // br x16
	// __kernel_rt_sigreturn (CODE + 16): the return address of a handler installed without SA_RESTORER, as Linux
	// arm64 sets it (Go's runtime relies on it). A svc stub with the 128-byte push; rt_sigreturn never returns here.
	0xD2801168u,                                    // mov x8, #139
	0xA9B87BF0u,                                    // stp x16, x30, [sp, #-128]!
	0xD53BD070u,                                    // mrs x16, tpidrro_el0
	0xF9400210u | (LX_IOS_TSD_SLOT << 10),          // ldr x16, [x16, #LX_IOS_TSD_SLOT*8]  (lx_thread)
	0xF940001Eu | (LX_THREAD_SYSCALL / 8 << 10) | (16 << 5),  // ldr x30, [x16, #LX_THREAD_SYSCALL]
	0xD63F03C0u,                                    // blr x30
	0xA8C87BF0u,                                    // ldp x16, x30, [sp], #128  (lxk_entry reads the push size here)
	0xD65F03C0u,                                    // ret
};
enum { VDSO_CODE = 576, VDSO_SIGRETURN = VDSO_CODE + 16 };
static uint64_t vdso_at;  // this process's mapping; 0 in a fork child until looked up (lx_vdso_sigreturn)

// Where a handler without SA_RESTORER returns to: the vDSO's sigreturn stub, found by content in a fork child
// (it inherits the guest's vDSO mapping but not lxk's variables).
void lx_vdso_forget(void) { vdso_at = 0; }  // a new guest process
uint64_t lx_vdso_sigreturn(void) {
	if (!vdso_at)
		for (int i = 0; i < lx_nvma && !vdso_at; i++) {
			const struct lx_vma *v = &lx_vmas[i];
			if ((v->prot & PROT_EXEC) && v->end - v->start >= VDSO_CODE + sizeof vdso_code &&
			    !memcmp((const void *)(v->start + VDSO_CODE), vdso_code, sizeof vdso_code))
				vdso_at = v->start;
		}
	return vdso_at ? vdso_at + VDSO_SIGRETURN : 0;
}
static uint32_t elf_hash(const char *n) {
	uint32_t h = 0, g;
	for (; *n; n++) { h = (h << 4) + (uint8_t)*n; if ((g = h & 0xf0000000u)) h ^= g >> 24; h &= ~g; }
	return h;
}
static uint64_t map_vdso(void) {
	enum { PH = 64, NDYN = 9, DYN = PH + 2 * 56, HASH = DYN + NDYN * 16, SYM = HASH + 24, STR = SYM + 2 * 24,
	       VERSYM = 448, VERDEF = 456, CODE = VDSO_CODE };
	static uint8_t img[CODE + sizeof vdso_code];
	static const char strs[] = "\0__kernel_clock_gettime\0linux-vdso.so.1\0LINUX_2.6.39";
	enum { S_FN = 1, S_BASE = 24, S_VER = 40 };
	memset(img, 0, sizeof img);
	Elf64_Ehdr *eh = (Elf64_Ehdr *)img;
	memcpy(eh->e_ident, "\x7f" "ELF\2\1\1", 7);
	eh->e_type = 3; eh->e_machine = 183; eh->e_version = 1; eh->e_phoff = PH;
	eh->e_ehsize = sizeof *eh; eh->e_phentsize = sizeof(Elf64_Phdr); eh->e_phnum = 2;
	Elf64_Phdr *ph = (Elf64_Phdr *)(img + PH);
	ph[0] = (Elf64_Phdr){PT_LOAD, PF_R | PF_X, 0, 0, 0, sizeof img, sizeof img, PG};
	ph[1] = (Elf64_Phdr){2 /* PT_DYNAMIC */, PF_R, DYN, DYN, DYN, NDYN * 16, NDYN * 16, 8};
	uint64_t *dyn = (uint64_t *)(img + DYN);
	// HASH STRTAB SYMTAB STRSZ SYMENT VERSYM VERDEF VERDEFNUM
	const uint64_t dv[NDYN * 2] = {4, HASH, 5, STR, 6, SYM, 10, sizeof strs, 11, 24,
	                               0x6ffffff0, VERSYM, 0x6ffffffc, VERDEF, 0x6ffffffd, 2, 0, 0};
	memcpy(dyn, dv, sizeof dv);
	const uint32_t hash[] = {1, 2, 1, 0, 0};  // nbucket 1, nchain 2, bucket[0] = sym 1, chain[0..1] = end
	memcpy(img + HASH, hash, sizeof hash);
	uint8_t *sym = img + SYM + 24;  // sym 0 is null
	*(uint32_t *)sym = S_FN;                    // st_name
	sym[4] = 0x12;                              // STB_GLOBAL, STT_FUNC
	*(uint16_t *)(sym + 6) = 1;                 // st_shndx: defined
	*(uint64_t *)(sym + 8) = CODE;              // st_value
	*(uint64_t *)(sym + 16) = sizeof vdso_code;
	memcpy(img + STR, strs, sizeof strs);
	((uint16_t *)(img + VERSYM))[1] = 2;        // sym 1 -> version index 2 (LINUX_2.6.39); sym 0 local
	struct vd { uint16_t version, flags, ndx, cnt; uint32_t hash, aux, next; uint32_t name, auxnext; };
	_Static_assert(sizeof(struct vd) == 28, "Elf64_Verdef + Elf64_Verdaux");
	struct vd *v = (struct vd *)(img + VERDEF);
	v[0] = (struct vd){1, 1 /* VER_FLG_BASE */, 1, 1, elf_hash("linux-vdso.so.1"), 20, 28, S_BASE, 0};
	v[1] = (struct vd){1, 0, 2, 1, elf_hash("LINUX_2.6.39"), 20, 0, S_VER, 0};
	memcpy(img + CODE, vdso_code, sizeof vdso_code);
	_Static_assert(STR + sizeof strs <= VERSYM && VERSYM + 4 <= VERDEF && VERDEF + 2 * 28 <= CODE, "vdso layout");

	static struct code c;  // once a process: what every guest process in it gets
	if (c.at) {
		long a = lx_vm_map_at(c.at, sizeof img, PROT_NONE, -1, c.path);
		if (a > 0 && (c.w = -1, a = map_code(&c, (uint64_t)a, sizeof img, 0)) > 0) {
			if (c.w >= 0) close(c.w);
			return vdso_at = (uint64_t)a;
		}
	}
	char path[1200], tmp[1300];
	snprintf(path, sizeof path, "%s/vdso.so", lxk_cfg->cache);
	uint8_t have[sizeof img + 1];
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0 || pread(fd, have, sizeof have, 0) != (ssize_t)sizeof img || memcmp(have, img, sizeof img)) {
		if (fd >= 0) close(fd);
		snprintf(tmp, sizeof tmp, "%s.%d.tmp", path, getpid());
		int t = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
		int ok = t >= 0 && write(t, img, sizeof img) == (ssize_t)sizeof img;
		if (t >= 0) ok = !close(t) && ok;
		if (!ok || rename(tmp, path)) { unlink(tmp); return 0; }
		fd = open(path, O_RDONLY | O_CLOEXEC);
	}
	if (fd < 0) return 0;
	int e = code_find(fd, sizeof img, &c);
	close(fd);
	if (e) { c.at = 0; return 0; }
	long a = c.at ? lx_vm_map_at(c.at, sizeof img, PROT_NONE, -1, c.path) : -1;
	if (a < 0) a = lx_vm_map(0, sizeof img, PROT_NONE, 0, -1, 0, 0, LX_VMA_ANON, NULL);
	if (a > 0) a = map_code(&c, (uint64_t)a, sizeof img, 0);
	if (c.w >= 0) close(c.w);
	return vdso_at = a > 0 ? (uint64_t)a : 0;
}

enum { AT_NULL = 0, AT_PHDR = 3, AT_PHENT = 4, AT_PHNUM = 5, AT_PAGESZ = 6, AT_BASE = 7, AT_FLAGS = 8, AT_ENTRY = 9,
       AT_UID = 11, AT_EUID = 12, AT_GID = 13, AT_EGID = 14, AT_HWCAP = 16, AT_CLKTCK = 17, AT_SECURE = 23,
       AT_RANDOM = 25, AT_HWCAP2 = 26, AT_EXECFN = 31,
       AT_SYSINFO_EHDR = 33 };

int lx_load(const char *guest_path, const char *execfn_, char *const argv[], char *const envp[], uint64_t *entry,
            uint64_t *spp) {
	char hp[1200], ihp[1200];
	struct image main, interp;
	uint64_t t0 = lx_now();
	int e = lx_path(-100, guest_path, hp, sizeof hp);
	if (e || (e = map_image(hp, &main))) return e;
	for (int i = 0; envp && envp[i]; i++) {  // debugging aids: LXK_STRACE=1 or 2 traces like strace(1), LXK_TIMING=1
		if (!strncmp(envp[i], "LXK_STRACE=", 11)) lx_strace = atoi(envp[i] + 11);
		if (!strcmp(envp[i], "LXK_TIMING=1")) lx_timing = 1;
	}
	uint64_t t1 = lx_now();  // main mapped
	uint64_t at_base = 0;
	*entry = main.entry;
	if (main.interp[0]) {
		if ((e = lx_path(-100, main.interp, ihp, sizeof ihp)) || (e = map_image(ihp, &interp))) {
			LOG("[lxk] interpreter %s: %d", main.interp, e);
			return e ? e : -2;
		}
		at_base = interp.base;
		*entry = interp.entry;
	}
	uint64_t t2 = lx_now();
	lx_cred_exec(hp);  // only once nothing can fail for the guest: its ids change with the image

	uint64_t vdso = map_vdso();  // 0: none (guests fall back to the syscall)
	if (!vdso) LOG("[lxk] vdso not mapped");
	uint64_t t3 = lx_now();

	// Stack: 8 MiB + guard. Strings at the top, then the auxv/envp/argv vectors.
	size_t ssz = 8 << 20;
	long sa = lx_vm_map(0, ssz + PG, PROT_READ | PROT_WRITE, 0, -1, 0, 0, LX_VMA_ANON, NULL);
	if (sa < 0) return -12;
	uint8_t *stk = (uint8_t *)sa;
	lx_vm_protect((uint64_t)stk, PG, PROT_NONE);
	char *top = (char *)stk + PG + ssz;
	int argc = 0, envc = 0;
	while (argv[argc]) argc++;
	while (envp[envc]) envc++;
	uint64_t *ptrs = malloc(sizeof *ptrs * (size_t)(argc + envc + 1));
	// As Linux, ascending: argv strings, envp strings, execfn, 8 zero bytes. libuv's process title takes the argv
	// strings as one contiguous run from argv[0] up (pushed downward, node's memset ran off the stack's top).
	size_t tot = strlen(execfn_) + 1 + 8;
	for (int i = 0; i < argc + envc; i++) tot += strlen(i < argc ? argv[i] : envp[i - argc]) + 1;
	char *s = top - tot, *w = s;
	for (int i = 0; i < argc + envc; i++) {
		const char *a = i < argc ? argv[i] : envp[i - argc];
		ptrs[i] = (uint64_t)w;
		w = stpcpy(w, a) + 1;
	}
	uint64_t execfn = (uint64_t)w;
	w = stpcpy(w, execfn_) + 1;
	memset(w, 0, 8);
	uint64_t at_phdr = main.phdr;
	if (main.rebased && !main.interp[0]) {
		// Static rebased ET_EXEC: its libc takes the load base from PT_DYNAMIC (none) or PT_PHDR (musl versions
		// differ), so it gets ET_EXEC-style program headers: a copy with absolute addresses, PT_PHDR naming the
		// copy (base 0 either way). Else static musl's TLS image (PT_TLS) is read from an unrelocated address.
		size_t n = main.phnum * sizeof(Elf64_Phdr);
		s = (char *)(((uint64_t)s - n) & ~7ull);
		Elf64_Phdr *c = (Elf64_Phdr *)s;
		memcpy(c, (void *)main.phdr, n);
		for (int i = 0; i < main.phnum; i++) {
			uint64_t to = c[i].p_type == PT_PHDR ? (uint64_t)c : c[i].p_memsz ? main.base + c[i].p_vaddr : c[i].p_vaddr;
			c[i].p_vaddr = c[i].p_paddr = to;
		}
		at_phdr = (uint64_t)c;
	}
	s -= 16;
	arc4random_buf(s, 16);
	uint64_t rnd = (uint64_t)s;
	size_t words = 1 + (size_t)argc + 1 + (size_t)envc + 1 + 2 * 20;
	uint64_t *sp = (uint64_t *)(((uint64_t)s - words * 8) & ~15ull), *q = sp;
	*q++ = (uint64_t)argc;
	for (int i = 0; i < argc; i++) *q++ = ptrs[i];
	*q++ = 0;
	for (int i = 0; i < envc; i++) *q++ = ptrs[argc + i];
	*q++ = 0;
	free(ptrs);
#define AUX(k, v) (*q++ = (k), *q++ = (uint64_t)(v))
	AUX(AT_PHDR, at_phdr); AUX(AT_PHENT, sizeof(Elf64_Phdr)); AUX(AT_PHNUM, main.phnum); AUX(AT_PAGESZ, PG);
	AUX(AT_BASE, at_base); AUX(AT_FLAGS, 0); AUX(AT_ENTRY, main.entry); AUX(AT_UID, lx_cred.u[0]); AUX(AT_EUID, lx_cred.u[1]);
	AUX(AT_GID, lx_cred.g[0]); AUX(AT_EGID, lx_cred.g[1]);
	AUX(AT_SECURE, lx_cred.u[0] != lx_cred.u[1] || lx_cred.g[0] != lx_cred.g[1]); AUX(AT_CLKTCK, 100); AUX(AT_RANDOM, rnd);
	uint64_t hw, hw2;
	lx_hwcaps(&hw, &hw2);
	AUX(AT_HWCAP, hw); AUX(AT_HWCAP2, hw2); AUX(AT_EXECFN, execfn);
	if (vdso) AUX(AT_SYSINFO_EHDR, vdso);
	AUX(AT_NULL, 0);
#undef AUX
	*spp = (uint64_t)sp;
	uint64_t t4 = lx_now();
	lx_proc_exec(guest_path, execfn_, argv, envp);
	if (lx_timing)  // the main image's time is missing from the first exec that turns timing on
		LOG("[lxk t] load %s: main %u us, interpreter %u us, vdso %u us, stack %u us, /proc %u us", guest_path,
		    t0 ? lx_us(t0, t1) : 0, lx_us(t1, t2), lx_us(t2, t3), lx_us(t3, t4), lx_us(t4, lx_now()));
	return 0;
}

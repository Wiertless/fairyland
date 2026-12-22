// Linux-arm64 passthrough harness (ARCHITECTURE §9.2/9.3). Runs an lxconv-converted program (target linux):
// loads it (and its PT_INTERP), owns the real TPIDR_EL0 (= the guest's lx_thread), forwards syscalls to the real
// kernel. --stomp garbles the real x18 from a timer signal whenever guest code runs: any x18 use the converter
// missed then breaks. Freestanding: no libc, no TLS; built with -ffixed-x18.
//
// usage: lxharness [--stomp[=USEC]] PROGRAM [ARGS...]
#include "../include/lx_abi.h"
#include <elf.h>
#include <stddef.h>
#include <stdint.h>

#define SYS_openat 56
#define SYS_close 57
#define SYS_pread64 67
#define SYS_write 64
#define SYS_exit_group 94
#define SYS_timer_create 107
#define SYS_timer_settime 110
#define SYS_rt_sigaction 134
#define SYS_munmap 215
#define SYS_mmap 222
#define SYS_getpid 172
#define AT_FDCWD -100
#define PROT_READ 1
#define PROT_WRITE 2
#define PROT_EXEC 4
#define MAP_PRIVATE 2
#define MAP_FIXED 0x10
#define MAP_ANON 0x20
#define HOST_PAGE 4096ull
#define GUEST_PAGE 16384ull  // AT_PAGESZ we report; musl reclaims segment tails up to this boundary
#define STOMP_SIG 40  // a realtime signal qemu-user maps through [VERIFY on real arm64 Linux]

static long sys6(long n, long a, long b, long c, long d, long e, long f) {
	register long x8 __asm__("x8") = n, x0 __asm__("x0") = a, x1 __asm__("x1") = b, x2 __asm__("x2") = c,
	                    x3 __asm__("x3") = d, x4 __asm__("x4") = e, x5 __asm__("x5") = f;
	__asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5) : "memory");
	return x0;
}
#define sys(n, a, b, c) sys6(n, (long)(a), (long)(b), (long)(c), 0, 0, 0)

void *memset(void *d, int v, size_t n) { unsigned char *p = d; while (n--) *p++ = (unsigned char)v; return d; }
void *memcpy(void *d, const void *s, size_t n) { unsigned char *p = d; const unsigned char *q = s; while (n--) *p++ = *q++; return d; }
static size_t slen(const char *s) { size_t n = 0; while (s[n]) n++; return n; }
static int sprefix(const char *s, const char *p) { while (*p) if (*s++ != *p++) return 0; return 1; }
static void put(const char *s) { sys(SYS_write, 2, s, slen(s)); }
static void putdec(uint64_t v) { char b[24]; int i = 23; b[i] = 0; do { b[--i] = (char)('0' + v % 10); v /= 10; } while (v); put(b + i); }
static __attribute__((noreturn)) void die(const char *m) { put("lxharness: "); put(m); put("\n"); sys(SYS_exit_group, 127, 0, 0); __builtin_unreachable(); }

struct ksigaction { void *handler; unsigned long flags; void *restorer; uint64_t mask; };

// ---- per-thread contexts (lx_abi.h layout) ---------------------------------------------------------------
struct lx_thread { uint64_t x18, tp, syscall, pad[5]; };
_Static_assert(sizeof(struct lx_thread) == LX_THREAD_SIZE, "lx_thread size");
_Static_assert(offsetof(struct lx_thread, syscall) == LX_THREAD_SYSCALL, "syscall offset");
#define POOL 512
struct lx_thread lx_pool[POOL] __attribute__((aligned(64)));
uint64_t lx_pool_next = LX_THREAD_SIZE;  // byte offset of the next free entry; entry 0 = main thread
uint64_t lx_stomps, lx_stomp_on, lx_harness_lo, lx_harness_hi;
extern char __executable_start[], _end[];

void lx_syscall_entry(void);
void lx_stomp_handler(int, void *, void *);
void lx_crash_handler(int, void *, uint8_t *);
void lx_sigreturn(void);
void lx_enter(uint64_t sp, uint64_t pc);

static void puthex(uint64_t v) {
	char b[19] = "0x"; for (int i = 0; i < 16; i++) b[2 + i] = "0123456789abcdef"[(v >> (60 - 4 * i)) & 15];
	b[18] = 0; put(b);
}

// Fatal-signal reporter (installed with --stomp; a guest handler for the same signal replaces it).
void lx_crash_handler(int sig, void *info, uint8_t *uc) {
	uint64_t *regs = (uint64_t *)(uc + 184);  // uc_mcontext.regs; fault_address at 176
	put("lxharness: signal "); putdec((uint64_t)sig); put(" pc="); puthex(regs[32]); put(" fault="); puthex(*(uint64_t *)(uc + 176));
	put(" lr="); puthex(regs[30]); put(" x18="); puthex(regs[18]); put(" sp="); puthex(regs[31]); put("\n");
	(void)info;
	long fd = sys6(SYS_openat, AT_FDCWD, (long)"/proc/self/maps", 0, 0, 0, 0);
	char buf[4096]; long k;
	while (fd >= 0 && (k = sys(63 /* read */, fd, buf, sizeof buf)) > 0) sys(SYS_write, 2, buf, k);
	sys(SYS_exit_group, 128 + sig, 0, 0);
}

// mmap without an address hint: the guest believes pages are 16 KiB (musl's ldso rounds with it), so the result
// must be 16K-aligned on a 4K host. Over-allocate and trim.
static long lx_mmap16(long addr, long len, long prot, long flags, long fd, long off) {
	if (addr || (flags & MAP_FIXED)) return sys6(SYS_mmap, addr, len, prot, flags, fd, off);
	long r = sys6(SYS_mmap, 0, len + (long)GUEST_PAGE, prot, flags, fd, off);
	if (r < 0 && r > -4096) return r;
	uint64_t a = ((uint64_t)r + GUEST_PAGE - 1) & ~(GUEST_PAGE - 1);
	if (a == (uint64_t)r) { sys(SYS_munmap, r + len, GUEST_PAGE, 0); return r; }
	// File mappings must keep offset/address pairing: remap at the aligned address instead of trimming.
	if (!(flags & MAP_ANON)) {
		sys(SYS_munmap, r, len + (long)GUEST_PAGE, 0);
		return sys6(SYS_mmap, (long)a, len, prot, flags | MAP_FIXED, fd, off);
	}
	sys(SYS_munmap, r, (long)(a - (uint64_t)r), 0);
	uint64_t end = (uint64_t)r + (uint64_t)len + GUEST_PAGE, aend = a + (((uint64_t)len + HOST_PAGE - 1) & ~(HOST_PAGE - 1));
	if (end > aend) sys(SYS_munmap, aend, end - aend, 0);
	return (long)a;
}

static char lx_exe[4096];  // absolute path of the guest program, for /proc/self/exe
static long lx_exe_len;

// Syscalls the harness emulates instead of passing through (called from lx_syscall_entry, guest stack).
long lx_sys_c(long a0, long a1, long a2, long a3, long a4, long a5, long nr) {
	switch (nr) {
	case SYS_mmap:
		return lx_mmap16(a0, a1, a2, a3, a4, a5);
	case 78: {  // readlinkat: /proc/self/exe is the harness, the guest expects itself
		const char *p = (const char *)a1, *e = "/proc/self/exe";
		int i = 0; while (p[i] && p[i] == e[i]) i++;
		if (p[i] || e[i] || !lx_exe_len) break;
		long n = lx_exe_len < a3 ? lx_exe_len : a3;
		memcpy((void *)a2, lx_exe, (size_t)n);
		return n;
	}
	case SYS_rt_sigaction:  // the stomp signal is ours: hide it from the guest
		if (a0 == STOMP_SIG && lx_stomp_on) {
			if (a2) memset((void *)a2, 0, sizeof(struct ksigaction));
			return 0;
		}
		break;
	}
	return sys6(nr, a0, a1, a2, a3, a4, a5);
}

// Called from lx_syscall_entry on exit/exit_group (guest stack, no TLS).
void lx_exit_report(void) {
	if (lx_stomp_on) { put("lxharness: x18 stomps while in guest code: "); putdec(lx_stomps); put("\n"); }
}

#define STR_(x) #x
#define STR(x) STR_(x)
__asm__(
	".text\n"
	".globl lx_syscall_entry\n"
	// x16 = lx_thread*, x30 = stub return (its ldp), [sp] = guest x16, [sp+8] = guest x30, guest sp = sp+LX_STUB_SP
	"lx_syscall_entry:\n"
	"  cmp x8, #139\n  b.eq 1f\n"          // rt_sigreturn
	"  cmp x8, #220\n  b.eq 2f\n"          // clone
	"  cmp x8, #435\n  b.eq 4f\n"          // clone3: not supported (musl does not use it)
	"  cmp x8, #222\n  b.eq 6f\n"
	"  cmp x8, #78\n  b.eq 6f\n"
	"  cmp x8, #134\n  b.eq 6f\n"
	"  cmp x8, #94\n  b.eq 5f\n"
	"  cmp x8, #93\n  b.eq 5f\n"
	"  svc #0\n  ret\n"
	"1: ldp x16, x30, [sp], #" STR(LX_STUB_SP) "\n  svc #0\n"  // sigreturn: frame is at the guest sp
	"2: stp x9, x10, [sp, #-16]!\n"
	"  tst x0, #0x80000\n  b.eq 3f\n"         // CLONE_SETTLS: give the child its own lx_thread
	"  adrp x9, lx_pool_next\n  add x9, x9, :lo12:lx_pool_next\n"
	"  mov x10, #64\n  ldadd x10, x10, [x9]\n"
	"  adrp x9, lx_pool\n  add x9, x9, :lo12:lx_pool\n  add x9, x9, x10\n"
	"  str x3, [x9, #8]\n"                     // child's virtual TP = the requested TLS
	"  ldr x10, [x16, #16]\n  str x10, [x9, #16]\n"
	"  ldr x10, [x16, #0]\n  str x10, [x9, #0]\n"
	"  mov x3, x9\n"                            // real TPIDR_EL0 of the child = its lx_thread
	"3: ldp x9, x10, [sp], #16\n"
	"  add x16, x30, #4\n"                      // resume at the stub's `b site+4` (x16 is clobbered)
	"  ldr x30, [sp, #8]\n  add sp, sp, #" STR(LX_STUB_SP) "\n"
	"  svc #0\n  br x16\n"
	"4: mov x0, #-38\n  ret\n"                  // -ENOSYS
	"6: stp x1, x2, [sp, #-160]!\n  stp x3, x4, [sp, #16]\n  stp x5, x6, [sp, #32]\n  stp x7, x8, [sp, #48]\n"
	"  stp x9, x10, [sp, #64]\n  stp x11, x12, [sp, #80]\n  stp x13, x14, [sp, #96]\n  stp x15, x16, [sp, #112]\n"
	"  stp x17, x30, [sp, #128]\n  mov x6, x8\n  bl lx_sys_c\n"
	"  ldp x3, x4, [sp, #16]\n  ldp x5, x6, [sp, #32]\n  ldp x7, x8, [sp, #48]\n  ldp x9, x10, [sp, #64]\n"
	"  ldp x11, x12, [sp, #80]\n  ldp x13, x14, [sp, #96]\n  ldp x15, x16, [sp, #112]\n  ldp x17, x30, [sp, #128]\n"
	"  ldp x1, x2, [sp], #160\n  ret\n"
	"5: mov x19, x0\n  mov x20, x8\n  bl lx_exit_report\n  mov x0, x19\n  mov x8, x20\n  svc #0\n"

	".globl lx_stomp_handler\n"
	// x2 = ucontext: regs[18] at +328, pc at +440 (aarch64 Linux sigcontext)
	"lx_stomp_handler:\n"
	"  ldr x9, [x2, #440]\n"
	"  adrp x10, lx_harness_lo\n  ldr x10, [x10, :lo12:lx_harness_lo]\n"
	"  adrp x11, lx_harness_hi\n  ldr x11, [x11, :lo12:lx_harness_hi]\n"
	"  cmp x9, x10\n  b.lo 1f\n  cmp x9, x11\n  b.lo 2f\n"
	"1: adrp x10, lx_stomps\n  add x10, x10, :lo12:lx_stomps\n  mov x11, #1\n  ldadd x11, x11, [x10]\n"
	"  mov x9, #0xdead000000000000\n  orr x9, x9, x11\n  str x9, [x2, #328]\n"
	"2: ret\n"
	".globl lx_sigreturn\n"
	"lx_sigreturn:\n  mov x8, #139\n  svc #0\n"
	".globl lx_enter\n"
	"lx_enter:\n  mov sp, x0\n  mov x16, x1\n"
	"  mov x0, #0\n mov x1, #0\n mov x2, #0\n mov x3, #0\n mov x4, #0\n mov x5, #0\n mov x6, #0\n mov x7, #0\n"
	"  mov x29, #0\n  mov x30, #0\n  br x16\n");

// ---- ELF loading -------------------------------------------------------------------------------------------
struct image { uint64_t bias, entry, phdr, phnum, rebased; char interp[256]; };

static void load(const char *path, struct image *im) {
	long fd = sys6(SYS_openat, AT_FDCWD, (long)path, 0, 0, 0, 0);
	if (fd < 0) { put(path); die(": cannot open"); }
	// Strategy A' wrapper (tools/lxconv/macho.h): the ELF sits unchanged at file offset 16K.
	// shortcut: only the main program and its interpreter; libraries mmapped by ld.so must be plain ELF.
	uint32_t magic = 0;
	sys6(SYS_pread64, fd, (long)&magic, 4, 0, 0, 0);
	long fb = magic == 0xfeedfacfu ? 0x4000 : 0;
	Elf64_Ehdr eh;
	if (sys6(SYS_pread64, fd, (long)&eh, sizeof eh, fb, 0, 0) != sizeof eh || eh.e_machine != EM_AARCH64) die("not an aarch64 ELF");
	Elf64_Phdr ph[64];
	if (eh.e_phnum > 64 || sys6(SYS_pread64, fd, (long)ph, eh.e_phnum * sizeof(Elf64_Phdr), (long)eh.e_phoff + fb, 0, 0) <= 0) die("bad phdrs");
	uint64_t lo = ~0ull, hi = 0;
	im->interp[0] = 0;
	for (int i = 0; i < eh.e_phnum; i++) {
		if (ph[i].p_type == PT_INTERP && ph[i].p_filesz < sizeof im->interp) {
			sys6(SYS_pread64, fd, (long)im->interp, (long)ph[i].p_filesz, (long)ph[i].p_offset + fb, 0, 0);
			im->interp[ph[i].p_filesz] = 0;
		}
		if (ph[i].p_type != PT_LOAD) continue;
		if (ph[i].p_vaddr < lo) lo = ph[i].p_vaddr;
		if (ph[i].p_vaddr + ph[i].p_memsz > hi) hi = ph[i].p_vaddr + ph[i].p_memsz;
	}
	lo &= ~(GUEST_PAGE - 1);
	hi = (hi + GUEST_PAGE - 1) & ~(GUEST_PAGE - 1);
	im->bias = 0;
	if (eh.e_type == ET_DYN) {
		long r = sys6(SYS_mmap, 0, (long)(hi - lo + GUEST_PAGE), 0, MAP_PRIVATE | MAP_ANON, -1, 0);
		if (r < 0 && r > -4096) die("reserve failed");
		im->bias = (((uint64_t)r + GUEST_PAGE - 1) & ~(GUEST_PAGE - 1)) - lo;
	}
	im->phdr = 0; im->rebased = 0;
	for (int i = 0; i < eh.e_phnum; i++) {
		if (ph[i].p_type == PT_PHDR) im->phdr = im->bias + ph[i].p_vaddr;
		if (ph[i].p_type != PT_LOAD) continue;
		if (!im->phdr && eh.e_phoff >= ph[i].p_offset && eh.e_phoff < ph[i].p_offset + ph[i].p_filesz)
			im->phdr = im->bias + ph[i].p_vaddr + (eh.e_phoff - ph[i].p_offset);
		int prot = (ph[i].p_flags & PF_R ? PROT_READ : 0) | (ph[i].p_flags & PF_W ? PROT_WRITE : 0) | (ph[i].p_flags & PF_X ? PROT_EXEC : 0);
		uint64_t start = (im->bias + ph[i].p_vaddr) & ~(GUEST_PAGE - 1);
		uint64_t fend = im->bias + ph[i].p_vaddr + ph[i].p_filesz, mend = im->bias + ph[i].p_vaddr + ph[i].p_memsz;
		uint64_t off = ph[i].p_offset - ((im->bias + ph[i].p_vaddr) - start);
		if ((ph[i].p_offset - ph[i].p_vaddr) % GUEST_PAGE) die("PT_LOAD offset/vaddr not congruent mod 16 KiB");
		uint64_t gend = (mend + GUEST_PAGE - 1) & ~(GUEST_PAGE - 1);
		if (ph[i].p_filesz) {
			long r = sys6(SYS_mmap, (long)start, (long)(fend - start), prot | PROT_WRITE, MAP_PRIVATE | MAP_FIXED, fd, (long)off + fb);
			if (r < 0 && r > -4096) die("segment mmap failed");
		}
		uint64_t fpage = (fend + HOST_PAGE - 1) & ~(HOST_PAGE - 1);
		if (ph[i].p_filesz) memset((void *)fend, 0, fpage - fend);  // tail of the last file page
		if (gend > fpage) {
			long r = sys6(SYS_mmap, (long)fpage, (long)(gend - fpage), prot, MAP_PRIVATE | MAP_FIXED | MAP_ANON, -1, 0);
			if (r < 0 && r > -4096) die("bss mmap failed");
		}
	}
	// PT_LX_RELR (rebased ET_EXEC, lx_abi.h): add the load base to the listed pointers, then protect the segments.
	for (int i = 0; i < eh.e_phnum; i++) {
		if (ph[i].p_type != PT_LX_RELR) continue;
		im->rebased = 1;
		uint64_t buf[64], *where = 0;
		for (uint64_t o = 0; o < ph[i].p_filesz; o += sizeof buf) {
			long k = sys6(SYS_pread64, fd, (long)buf, (long)sizeof buf, (long)(ph[i].p_offset + o) + fb, 0, 0);
			if (k <= 0) die("PT_LX_RELR read failed");
			for (long j = 0; j < k / 8 && o + 8 * (uint64_t)j < ph[i].p_filesz; j++) {
				uint64_t e = buf[j];
				if (!(e & 1)) { where = (uint64_t *)(im->bias + e); *where++ += im->bias; continue; }
				for (int b = 0; e >>= 1; b++) if (e & 1) where[b] += im->bias;
				where += 63;
			}
		}
	}
	for (int i = 0; i < eh.e_phnum; i++) {
		if (ph[i].p_type != PT_LOAD) continue;
		int prot = (ph[i].p_flags & PF_R ? PROT_READ : 0) | (ph[i].p_flags & PF_W ? PROT_WRITE : 0) | (ph[i].p_flags & PF_X ? PROT_EXEC : 0);
		uint64_t start = (im->bias + ph[i].p_vaddr) & ~(GUEST_PAGE - 1);
		uint64_t gend = (im->bias + ph[i].p_vaddr + ph[i].p_memsz + GUEST_PAGE - 1) & ~(GUEST_PAGE - 1);
		sys(226 /* mprotect */, start, gend - start, prot);
	}
	im->entry = im->bias + eh.e_entry;
	im->phnum = eh.e_phnum;
	sys(SYS_close, fd, 0, 0);
}

// ---- main ------------------------------------------------------------------------------------------------
struct sigevent_k { uint64_t value; int signo, notify; int tid, pad[11]; };
struct itimerspec_k { long isec, insec, vsec, vnsec; };

void lx_main(uint64_t *sp0) {
	long argc = (long)sp0[0];
	char **argv = (char **)(sp0 + 1), **envp = argv + argc + 1, **e = envp;
	while (*e) e++;
	uint64_t *auxv = (uint64_t *)(e + 1);
	long stomp_us = 0;
	int a = 1;
	while (a < argc && sprefix(argv[a], "--stomp")) {
		stomp_us = 200;
		if (argv[a][7] == '=') { stomp_us = 0; for (const char *p = argv[a] + 8; *p; p++) stomp_us = stomp_us * 10 + (*p - '0'); }
		a++;
	}
	if (a >= argc) die("usage: lxharness [--stomp[=USEC]] PROGRAM [ARGS...]");

	{
		const char *pg = argv[a];
		long n = 0;
		while (pg[0] == '.' && pg[1] == '/') pg += 2;  // shortcut: only "./" is canonicalized, not "..", symlinks
		if (pg[0] != '/') {
			n = sys(17 /* getcwd */, lx_exe, sizeof lx_exe - 2, 0);
			n = n > 0 ? n - 1 : 0;  // getcwd returns length incl. NUL
			lx_exe[n++] = '/';
		}
		for (const char *q = pg; *q && n < (long)sizeof lx_exe - 1; q++) lx_exe[n++] = *q;
		lx_exe_len = n;
	}
	struct image main_im, interp_im = {0};
	load(argv[a], &main_im);
	uint64_t entry = main_im.entry, base = 0;
	if (main_im.interp[0]) { load(main_im.interp, &interp_im); entry = interp_im.entry; base = interp_im.bias; }

	// Guest stack: argv[a..], our envp, auxv (no AT_SYSINFO_EHDR: guests must not run the vdso).
	uint64_t ssz = 8ull << 20;
	long sm = sys6(SYS_mmap, 0, (long)ssz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
	if (sm < 0 && sm > -4096) die("stack mmap failed");
	char *top = (char *)(sm + (long)ssz);
	uint64_t rnd_src = 0, hwcap = 0, hwcap2 = 0, uid = 0, euid = 0, gid = 0, egid = 0;
	for (uint64_t *x = auxv; x[0]; x += 2) {
		if (x[0] == AT_RANDOM) rnd_src = x[1];
		if (x[0] == AT_HWCAP) hwcap = x[1];
		if (x[0] == AT_HWCAP2) hwcap2 = x[1];
		if (x[0] == AT_UID) uid = x[1];
		if (x[0] == AT_EUID) euid = x[1];
		if (x[0] == AT_GID) gid = x[1];
		if (x[0] == AT_EGID) egid = x[1];
	}
	uint64_t at_phdr = main_im.phdr;
	if (main_im.rebased && !main_im.interp[0]) {  // static rebased ET_EXEC: absolute phdrs (as lxk's lx_load)
		top = (char *)(((uint64_t)top - main_im.phnum * sizeof(Elf64_Phdr)) & ~7ull);
		Elf64_Phdr *c = (Elf64_Phdr *)top;
		memcpy(c, (void *)main_im.phdr, main_im.phnum * sizeof(Elf64_Phdr));
		for (uint64_t i = 0; i < main_im.phnum; i++) {
			uint64_t to = c[i].p_type == PT_PHDR ? (uint64_t)c : c[i].p_memsz ? main_im.bias + c[i].p_vaddr : c[i].p_vaddr;
			c[i].p_vaddr = c[i].p_paddr = to;
		}
		at_phdr = (uint64_t)c;
	}
	top -= 16; memcpy(top, (void *)rnd_src, 16);
	char *rnd = top;
	long gargc = argc - a;
	uint64_t nenv = (uint64_t)(e - envp);
	uint64_t words = 1 + (uint64_t)gargc + 1 + nenv + 1 + 2 * 16;
	uint64_t *sp = (uint64_t *)(((uint64_t)top - words * 8) & ~15ull);
	uint64_t *w = sp;
	*w++ = (uint64_t)gargc;
	for (long i = 0; i < gargc; i++) *w++ = (uint64_t)argv[a + i];
	*w++ = 0;
	for (uint64_t i = 0; i < nenv; i++) *w++ = (uint64_t)envp[i];
	*w++ = 0;
#define AUX(k, v) (*w++ = (k), *w++ = (uint64_t)(v))
	AUX(AT_PHDR, at_phdr); AUX(AT_PHENT, sizeof(Elf64_Phdr)); AUX(AT_PHNUM, main_im.phnum);
	AUX(AT_PAGESZ, 16384); AUX(AT_BASE, base); AUX(AT_FLAGS, 0); AUX(AT_ENTRY, main_im.entry);
	AUX(AT_UID, uid); AUX(AT_EUID, euid); AUX(AT_GID, gid); AUX(AT_EGID, egid);
	AUX(AT_HWCAP, hwcap); AUX(AT_HWCAP2, hwcap2); AUX(AT_CLKTCK, 100); AUX(AT_RANDOM, rnd); AUX(AT_SECURE, 0);
	AUX(AT_NULL, 0);

	struct lx_thread *t = &lx_pool[0];
	t->syscall = (uint64_t)lx_syscall_entry;
	__asm__ volatile("msr tpidr_el0, %0" ::"r"(t));

	if (stomp_us) {
		lx_harness_lo = (uint64_t)__executable_start;
		lx_harness_hi = (uint64_t)_end;
		lx_stomp_on = 1;
		struct ksigaction sa = {lx_stomp_handler, 0x4 /*SA_SIGINFO*/ | 0x04000000 /*SA_RESTORER*/ | 0x10000000 /*SA_RESTART*/ | 0x08000000 /*SA_ONSTACK: Go stacks have no room for a frame*/,
		                        lx_sigreturn, 0};
		if (sys6(SYS_rt_sigaction, STOMP_SIG, (long)&sa, 0, 8, 0, 0)) die("rt_sigaction failed");
		struct ksigaction cr = {lx_crash_handler, 0x4 | 0x04000000 | 0x08000000, lx_sigreturn, 0};
		sys6(SYS_rt_sigaction, 11, (long)&cr, 0, 8, 0, 0);
		sys6(SYS_rt_sigaction, 7, (long)&cr, 0, 8, 0, 0);
		sys6(SYS_rt_sigaction, 4, (long)&cr, 0, 8, 0, 0);
		struct sigevent_k sev = {.signo = STOMP_SIG, .notify = 0 /*SIGEV_SIGNAL*/};
		int tid = 0;
		if (sys(SYS_timer_create, 1 /*CLOCK_MONOTONIC*/, &sev, &tid)) die("timer_create failed");
		struct itimerspec_k its = {0, stomp_us * 1000, 0, stomp_us * 1000};
		if (sys6(SYS_timer_settime, tid, 0, (long)&its, 0, 0, 0)) die("timer_settime failed");
	}
	lx_enter((uint64_t)sp, entry);
}

__asm__(".text\n.globl _start\n_start:\n  mov x0, sp\n  bl lx_main\n  brk #0\n");

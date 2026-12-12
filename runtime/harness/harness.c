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
void lx_sigreturn(void);
void lx_enter(uint64_t sp, uint64_t pc);

// Called from lx_syscall_entry on exit/exit_group (guest stack, no TLS).
void lx_exit_report(void) {
	if (lx_stomp_on) { put("lxharness: x18 stomps while in guest code: "); putdec(lx_stomps); put("\n"); }
}

__asm__(
	".text\n"
	".globl lx_syscall_entry\n"
	// x16 = lx_thread*, x30 = stub return (its ldp), [sp] = guest x16, [sp+8] = guest x30, guest sp = sp+16
	"lx_syscall_entry:\n"
	"  cmp x8, #139\n  b.eq 1f\n"          // rt_sigreturn
	"  cmp x8, #220\n  b.eq 2f\n"          // clone
	"  cmp x8, #435\n  b.eq 4f\n"          // clone3: not supported (musl does not use it)
	"  cmp x8, #94\n  b.eq 5f\n"
	"  cmp x8, #93\n  b.eq 5f\n"
	"  svc #0\n  ret\n"
	"1: ldp x16, x30, [sp], #16\n  svc #0\n"  // sigreturn: frame is at the guest sp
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
	"  ldr x30, [sp, #8]\n  add sp, sp, #16\n"
	"  svc #0\n  br x16\n"
	"4: mov x0, #-38\n  ret\n"                  // -ENOSYS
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
struct image { uint64_t bias, entry, phdr, phnum; char interp[256]; };

static void load(const char *path, struct image *im) {
	long fd = sys6(SYS_openat, AT_FDCWD, (long)path, 0, 0, 0, 0);
	if (fd < 0) { put(path); die(": cannot open"); }
	Elf64_Ehdr eh;
	if (sys6(SYS_pread64, fd, (long)&eh, sizeof eh, 0, 0, 0) != sizeof eh || eh.e_machine != EM_AARCH64) die("not an aarch64 ELF");
	Elf64_Phdr ph[64];
	if (eh.e_phnum > 64 || sys6(SYS_pread64, fd, (long)ph, eh.e_phnum * sizeof(Elf64_Phdr), (long)eh.e_phoff, 0, 0) <= 0) die("bad phdrs");
	uint64_t lo = ~0ull, hi = 0;
	im->interp[0] = 0;
	for (int i = 0; i < eh.e_phnum; i++) {
		if (ph[i].p_type == PT_INTERP && ph[i].p_filesz < sizeof im->interp) {
			sys6(SYS_pread64, fd, (long)im->interp, (long)ph[i].p_filesz, (long)ph[i].p_offset, 0, 0);
			im->interp[ph[i].p_filesz] = 0;
		}
		if (ph[i].p_type != PT_LOAD) continue;
		if (ph[i].p_vaddr < lo) lo = ph[i].p_vaddr;
		if (ph[i].p_vaddr + ph[i].p_memsz > hi) hi = ph[i].p_vaddr + ph[i].p_memsz;
	}
	lo &= ~(HOST_PAGE - 1);
	im->bias = 0;
	if (eh.e_type == ET_DYN) {
		long r = sys6(SYS_mmap, 0, (long)(hi - lo), 0, MAP_PRIVATE | MAP_ANON, -1, 0);
		if (r < 0 && r > -4096) die("reserve failed");
		im->bias = (uint64_t)r - lo;
	}
	im->phdr = 0;
	for (int i = 0; i < eh.e_phnum; i++) {
		if (ph[i].p_type == PT_PHDR) im->phdr = im->bias + ph[i].p_vaddr;
		if (ph[i].p_type != PT_LOAD) continue;
		if (!im->phdr && eh.e_phoff >= ph[i].p_offset && eh.e_phoff < ph[i].p_offset + ph[i].p_filesz)
			im->phdr = im->bias + ph[i].p_vaddr + (eh.e_phoff - ph[i].p_offset);
		int prot = (ph[i].p_flags & PF_R ? PROT_READ : 0) | (ph[i].p_flags & PF_W ? PROT_WRITE : 0) | (ph[i].p_flags & PF_X ? PROT_EXEC : 0);
		uint64_t start = (im->bias + ph[i].p_vaddr) & ~(HOST_PAGE - 1);
		uint64_t fend = im->bias + ph[i].p_vaddr + ph[i].p_filesz, mend = im->bias + ph[i].p_vaddr + ph[i].p_memsz;
		uint64_t off = ph[i].p_offset & ~(HOST_PAGE - 1);
		if (ph[i].p_filesz) {
			long r = sys6(SYS_mmap, (long)start, (long)(fend - start), prot | PROT_WRITE, MAP_PRIVATE | MAP_FIXED, fd, (long)off);
			if (r < 0 && r > -4096) die("segment mmap failed");
		}
		uint64_t fpage = (fend + HOST_PAGE - 1) & ~(HOST_PAGE - 1);
		if (mend > fend && ph[i].p_filesz) memset((void *)fend, 0, fpage - fend);  // bss part of the last file page
		if (mend > fpage) {
			long r = sys6(SYS_mmap, (long)fpage, (long)(mend - fpage), prot, MAP_PRIVATE | MAP_FIXED | MAP_ANON, -1, 0);
			if (r < 0 && r > -4096) die("bss mmap failed");
		}
		sys(226 /* mprotect */, start, ((mend > fend ? mend : fend) + HOST_PAGE - 1 - start) & ~(HOST_PAGE - 1), prot);
	}
	im->entry = im->bias + eh.e_entry;
	im->phnum = eh.e_phnum;
	sys(SYS_close, fd, 0, 0);
}

// ---- main ------------------------------------------------------------------------------------------------
struct ksigaction { void *handler; unsigned long flags; void *restorer; uint64_t mask; };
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
	AUX(AT_PHDR, main_im.phdr); AUX(AT_PHENT, sizeof(Elf64_Phdr)); AUX(AT_PHNUM, main_im.phnum);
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
		struct ksigaction sa = {lx_stomp_handler, 0x4 /*SA_SIGINFO*/ | 0x04000000 /*SA_RESTORER*/ | 0x10000000 /*SA_RESTART*/,
		                        lx_sigreturn, 0};
		if (sys6(SYS_rt_sigaction, STOMP_SIG, (long)&sa, 0, 8, 0, 0)) die("rt_sigaction failed");
		struct sigevent_k sev = {.signo = STOMP_SIG, .notify = 0 /*SIGEV_SIGNAL*/};
		int tid = 0;
		if (sys(SYS_timer_create, 1 /*CLOCK_MONOTONIC*/, &sev, &tid)) die("timer_create failed");
		struct itimerspec_k its = {0, stomp_us * 1000, 0, stomp_us * 1000};
		if (sys6(SYS_timer_settime, tid, 0, (long)&its, 0, 0, 0)) die("timer_settime failed");
	}
	lx_enter((uint64_t)sp, entry);
}

__asm__(".text\n.globl _start\n_start:\n  mov x0, sp\n  bl lx_main\n  brk #0\n");

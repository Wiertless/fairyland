// A syscall must not write below the guest's sp (Linux never does). Go's runtime·clone relies on it: it stores
// m/g/fn at -8..-32 of the child's new stack, the child does `svc gettid` and loads them back.
// No libc: also built -nostdlib for the lxconv passthrough harness (tools/lxconv/test/run.sh), entry = main.
// Prints "redzone ok".
#include <stdint.h>

static long sys3(long nr, long a, long b, long c) {
	register long x0 __asm__("x0") = a, x1 __asm__("x1") = b, x2 __asm__("x2") = c, x8 __asm__("x8") = nr;
	__asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x8) : "memory");
	return x0;
}
static void out(const char *s) { long n = 0; while (s[n]) n++; sys3(64, 1, (long)s, n); }
static __attribute__((noreturn)) void quit(int code) { for (;;) sys3(94, code, 0, 0); }

// 14 markers at sp-8..sp-112, then getpid and gettid; returns how many markers changed.
static long markers(void) {
	long bad;
	__asm__ volatile(
		"  mov x9, sp\n  mov x10, #1\n"
		"1: lsl x11, x10, #3\n  sub x11, x9, x11\n  add x12, x10, #0x5a0\n  str x12, [x11]\n"
		"  add x10, x10, #1\n  cmp x10, #14\n  b.ls 1b\n"
		"  mov x8, #172\n  svc #0\n  mov x8, #178\n  svc #0\n"
		"  mov %0, #0\n  mov x10, #1\n"
		"2: lsl x11, x10, #3\n  sub x11, x9, x11\n  ldr x12, [x11]\n  add x11, x10, #0x5a0\n"
		"  cmp x11, x12\n  cinc %0, %0, ne\n  add x10, x10, #1\n  cmp x10, #14\n  b.ls 2b\n"
		: "=&r"(bad) : : "x0", "x8", "x9", "x10", "x11", "x12", "memory", "cc");
	return bad;
}

static uint8_t stk[65536] __attribute__((aligned(16)));
static volatile long flag;  // child: 1 = values intact, 2 = clobbered

// Go's pattern: m/g/fn-like values at newsp-8..-32, raw clone, child svc gettid, reload and check.
static void go_clone(void) {
	long flags = 0x100 | 0x200 | 0x400 | 0x800 | 0x10000 | 0x40000;  // VM FS FILES SIGHAND THREAD SYSVSEM
	register long x0 __asm__("x0") = flags;
	register long x1 __asm__("x1") = (long)(stk + sizeof stk);
	register long x12 __asm__("x12") = (long)&flag;
	__asm__ volatile(
		"  mov x2, #0\n  mov x3, #0\n  mov x4, #0\n"
		"  mov x9, #0x611\n  stur x9, [x1, #-8]\n  mov x9, #0x612\n  stur x9, [x1, #-16]\n"
		"  mov x9, #0x613\n  stur x9, [x1, #-24]\n  mov x9, #0x614\n  stur x9, [x1, #-32]\n"
		"  mov x8, #220\n  svc #0\n  cbnz x0, 9f\n"
		// child, on the new stack
		"  mov x8, #178\n  svc #0\n  mov x10, #1\n"
		"  ldur x9, [sp, #-8]\n  cmp x9, #0x611\n  b.ne 8f\n  ldur x9, [sp, #-16]\n  cmp x9, #0x612\n  b.ne 8f\n"
		"  ldur x9, [sp, #-24]\n  cmp x9, #0x613\n  b.ne 8f\n  ldur x9, [sp, #-32]\n  cmp x9, #0x614\n  b.ne 8f\n"
		"  b 7f\n8: mov x10, #2\n7: str x10, [x12]\n"
		"  mov x0, #0\n  mov x8, #93\n  svc #0\n"  // exit (this thread)
		"9:\n"
		: "+r"(x0), "+r"(x1) : "r"(x12) : "x2", "x3", "x4", "x8", "x9", "x10", "memory", "cc");
	if (x0 < 0) { out("redzone FAIL clone\n"); quit(1); }
	for (long i = 0; i < 20000000 && !flag; i++) sys3(124, 0, 0, 0);  // sched_yield, bounded
	if (flag != 1) { out(flag ? "redzone FAIL clone child stack clobbered\n" : "redzone FAIL clone child timeout\n"); quit(1); }
}

int main(void) {
	if (markers()) { out("redzone FAIL markers below sp clobbered\n"); quit(1); }
	go_clone();
	out("redzone ok\n");
	quit(0);
}

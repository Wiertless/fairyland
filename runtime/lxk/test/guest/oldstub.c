// Binaries converted before lxconv format v6 push 16 bytes in their svc stubs (LX_STUB_SP is 128 now) and stay
// converted on disk (on-device conversion leaves converted files alone): lxk reads the push size from the stub's
// ldp. This program carries hand-written v5 iOS svc stubs (nothing for lxconv to rewrite) and checks a syscall's
// return and sp, a signal handler's rt_sigreturn and a new thread's sp through them. lxk only (iOS stub locate).
// Prints "oldstub ok".
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

// stp x16, x30, [sp, #-16]!; mrs x16, tpidrro_el0; ldr x16, [x16, #LX_IOS_TSD_SLOT*8]; ldr x30, [x16, #16];
// blr x30; ldp x16, x30, [sp], #16
#define V5_SVC "stp x16, x30, [sp, #-16]!\n mrs x16, tpidrro_el0\n ldr x16, [x16, #2400]\n ldr x30, [x16, #16]\n" \
               " blr x30\n ldp x16, x30, [sp], #16\n"

static long osys(long nr, long a, long b, long c, long d) {
	register long x0 __asm__("x0") = a, x1 __asm__("x1") = b, x2 __asm__("x2") = c, x3 __asm__("x3") = d;
	register long x8 __asm__("x8") = nr;
	long spd;
	__asm__ volatile("mov x9, sp\n" V5_SVC "mov x10, sp\n sub %1, x10, x9\n"
	                 : "+r"(x0), "=r"(spd) : "r"(x1), "r"(x2), "r"(x3), "r"(x8) : "x9", "x10", "x16", "x30", "memory");
	if (spd) { printf("oldstub FAIL sp moved by %ld\n", spd); _exit(1); }
	return x0;
}

void oldstub_restorer(void);
__asm__(".text\n.p2align 2\n.globl oldstub_restorer\n.hidden oldstub_restorer\noldstub_restorer:\n mov x8, #139\n" V5_SVC " brk #1\n");

static volatile int got;
static void handler(int sig) { got = sig; }

static uint8_t stk[65536] __attribute__((aligned(16)));
static volatile long flag;  // thread: 1 = started with sp == newsp, 2 = not

int main(void) {
	if (osys(172, 0, 0, 0, 0) != getpid()) { puts("oldstub FAIL getpid"); return 1; }
	struct { void *handler; unsigned long flags; void *restorer; uint64_t mask; } sa = {
		(void *)handler, 0x04000000 /* SA_RESTORER */, (void *)oldstub_restorer, 0};
	if (osys(134, 10, (long)&sa, 0, 8)) { puts("oldstub FAIL rt_sigaction"); return 1; }
	long k = osys(129, getpid(), 10, 0, 0);  // kill(self, SIGUSR1): handler at syscall return, sigreturn via a v5 stub
	if (k || got != 10) { printf("oldstub FAIL signal (kill %ld, got %d)\n", k, got); return 1; }

	register long x0 __asm__("x0") = 0x100 | 0x200 | 0x400 | 0x800 | 0x10000 | 0x40000;  // VM FS FILES SIGHAND THREAD SYSVSEM
	register long x1 __asm__("x1") = (long)(stk + sizeof stk);
	register long x12 __asm__("x12") = (long)&flag;
	__asm__ volatile(
		" mov x2, #0\n mov x3, #0\n mov x4, #0\n mov x13, x1\n mov x8, #220\n" V5_SVC " cbnz x0, 9f\n"
		" mov x9, sp\n mov x10, #1\n cmp x9, x13\n b.eq 7f\n mov x10, #2\n7: str x10, [x12]\n"
		" mov x0, #0\n mov x8, #93\n" V5_SVC " brk #1\n"
		"9:\n"
		: "+r"(x0), "+r"(x1) : "r"(x12) : "x2", "x3", "x4", "x8", "x9", "x10", "x13", "x16", "x30", "memory", "cc");
	if (x0 < 0) { printf("oldstub FAIL clone %ld\n", (long)x0); return 1; }
	for (int i = 0; i < 2000 && !flag; i++) usleep(1000);
	if (flag != 1) { puts(flag ? "oldstub FAIL thread sp" : "oldstub FAIL thread timeout"); return 1; }
	puts("oldstub ok");
	return 0;
}

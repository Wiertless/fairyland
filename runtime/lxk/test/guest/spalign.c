// x18 stub with sp unaligned (pixman's NEON asm does `sub sp, sp, #0xe8`): lxconv's stub pushes through sp,
// Darwin faults on the unaligned sp, lxk emulates the access. No .type/.size: without function bounds lxconv
// stubs every x18 site (a renamed x18 would not carry the value from sp_call into sp_fn: not AAPCS).
#include <stdio.h>
long sp_call(long a);
__asm__(".text\n.globl sp_fn\n"
        "sp_fn:\n"
        "  sub sp, sp, #8\n"
        "  add x0, x0, x18\n"
        "  add x18, x18, #1\n"
        "  add x0, x0, x18\n"
        "  add sp, sp, #8\n"
        "  ret\n"
        ".globl sp_call\n"
        "sp_call:\n"
        "  stp x29, x30, [sp, #-16]!\n"
        "  mov x18, #5\n"
        "  bl sp_fn\n"
        "  ldp x29, x30, [sp], #16\n"
        "  ret\n");

int main(void) {
	long r = 0;
	for (int i = 0; i < 1000; i++) r = sp_call(i);
	if (r != 999 + 5 + 6) { printf("spalign FAIL: %ld\n", r); return 1; }
	printf("spalign ok\n");
	return 0;
}

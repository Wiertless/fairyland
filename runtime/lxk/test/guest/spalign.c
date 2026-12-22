// x18 stub with sp unaligned (pixman's NEON asm does `sub sp, sp, #0xe8`): lxconv's stub pushes through sp,
// which Darwin faults on. x18 is live into sp_fn/sp_fn2 (stubs, not renames: no .type/.size, so lxconv has no
// function bounds and does not rename x18, which would not carry the value from sp_call: not AAPCS).
// sp_fn: lxconv tracks sp % 16 = 8 (guessed function) and its stubs realign. sp_fn2: sp moves through a register,
// so lxconv can't know; lxk emulates the access.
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
        ".globl sp_fn2\n"
        "sp_fn2:\n"
        "  mov x9, sp\n"
        "  sub x10, x9, #8\n"
        "  mov sp, x10\n"
        "  add x0, x0, x18\n"
        "  mov sp, x9\n"
        "  ret\n"
        ".globl sp_call\n"
        "sp_call:\n"
        "  stp x29, x30, [sp, #-16]!\n"
        "  mov x18, #5\n"
        "  bl sp_fn\n"
        "  bl sp_fn2\n"
        "  ldp x29, x30, [sp], #16\n"
        "  ret\n");

int main(void) {
	long r = 0;
	for (int i = 0; i < 1000; i++) r = sp_call(i);
	if (r != 999 + 5 + 6 + 6) { printf("spalign FAIL: %ld\n", r); return 1; }
	printf("spalign ok\n");
	return 0;
}

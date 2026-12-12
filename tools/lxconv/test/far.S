// Sites more than 128 MiB from the stub segment: they must go through nop-padding islands.
// Layout: code at 0, 120 MiB of "ret; nop" (island slots), 64 MiB bss, then the stubs.
	.text
	.globl _start
_start:
	mov x18, #5
	add x18, x18, #2
	mrs x0, tpidr_el0
	cmp x18, #7
	cset w0, ne
	mov x8, #94
	svc #0
	.p2align 3  // island slots = nops that end on an 8-byte boundary; layout must not depend on the linker
	.rept 15000000
	ret
	nop
	.endr
	.bss
	.space 64 << 20

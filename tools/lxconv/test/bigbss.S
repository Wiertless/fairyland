// libscudo (Alpine rust's malloc) shape: small code, then a 512 MiB bss. Stubs after the bss would be out of
// branch range with no island slots, so lxconv must put them in the gap after the code segment.
	.text
	.globl _start
_start:
	mov x18, #5
	add x18, x18, #2
	mrs x0, tpidr_el0
	adrp x1, big
	str x18, [x1, :lo12:big]
	ldr x2, [x1, :lo12:big]
	cmp x2, #7
	cset w0, ne
	mov x8, #94
	svc #0
	.data
	.quad 1
	.bss
	.p2align 3
big:
	.space 512 << 20

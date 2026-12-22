// Freestanding aarch64 test program hitting every site kind lxconv rewrites. Exit 0 and prints "sites ok"
// on success; exit code = number of the failing check otherwise.
	.text
	.globl _start
_start:
	// tpidr_el0 round trip (virtual TP)
	adrp x0, tlsblk
	add x0, x0, :lo12:tlsblk
	msr tpidr_el0, x0
	mrs x1, tpidr_el0
	mov w10, #1
	cmp x0, x1
	b.ne fail
	// tp into/out of x18
	mrs x18, tpidr_el0
	mov w10, #2
	cmp x18, x0
	b.ne fail
	// x18 arithmetic, a long loop so the stomp timer hits it
	mov x18, #0
	mov x2, #0
	movz x3, #0x20, lsl #16
1:	add x18, x18, #3
	add x2, x2, #3
	subs x3, x3, #1
	b.ne 1b
	mov w10, #3
	cmp x18, x2
	b.ne fail
	// load/store through x18, w18 forms
	adrp x18, data
	add x18, x18, :lo12:data
	ldr x4, [x18]
	str x4, [x18, #8]
	ldr x5, [x18, #8]
	mov w10, #4
	cmp x4, x5
	b.ne fail
	ldr w18, [x18]
	mov w10, #5
	cmp w18, w4
	b.ne fail
	// pc-relative into x18
	ldr x18, lit
	ldr x6, lit
	mov w10, #6
	cmp x18, x6
	b.ne fail
	adr x18, lit
	adr x6, lit
	mov w10, #7
	cmp x18, x6
	b.ne fail
	// branches on x18
	mov x18, #0
	mov w10, #8
	cbnz x18, fail
	cbz x18, 2f
	b fail
2:	mov x18, #4
	tbz x18, #2, fail
	tbnz x18, #3, fail
	adr x18, callee
	mov x7, #0
	blr x18
	mov w10, #9
	cmp x7, #42
	b.ne fail
	// sp-based forms: push/pop with writeback, spill/reload
	mov x17, #7
	mov x18, #9
	mov x9, sp
	stp x17, x18, [sp, #-16]!
	mov x18, #0
	str x18, [sp, #-8]
	ldr x6, [sp, #8]
	mov w10, #11
	cmp x6, #9
	b.ne fail
	ldp x17, x18, [sp], #16
	mov w10, #12
	cmp x18, #9
	b.ne fail
	cmp sp, x9
	b.ne fail
	sub sp, sp, #32
	stp xzr, x18, [sp, #8]
	ldr x6, [sp, #16]
	mov w10, #14
	cmp x6, #9
	b.ne fail
	str x18, [sp, #24]
	mov x18, #0
	ldr x18, [sp, #24]
	add sp, sp, #32
	mov w10, #13
	cmp x18, #9
	b.ne fail
	// sp set from x18 (variable-size stack allocation): x16/x17 survive the stub
	mov x9, sp
	mov x16, #16
	mov x17, #17
	sub x18, x9, #512
	mov sp, x18
	mov x6, sp
	mov w10, #15
	cmp x6, x18
	b.ne fail
	add x18, x9, #0
	mov sp, x18
	mov x6, sp
	mov w10, #16
	cmp x6, x9
	b.ne fail
	cmp x16, #16
	b.ne fail
	cmp x17, #17
	b.ne fail
	// x18 survives a syscall
	mov x18, #0x123
	mov x0, #1
	adr x1, msg
	mov x2, #9
	mov x8, #64
	svc #0
	mov w10, #10
	cmp x18, #0x123
	b.ne fail
	mov x0, #0
	mov x8, #94
	svc #0
fail:
	mov w0, w10
	mov x8, #94
	svc #0
callee:
	mov x7, #42
	ret
	.p2align 3
lit:	.quad 0x1122334455667788
msg:	.ascii "sites ok\n"

	.data
	.p2align 4
data:	.quad 0xcafef00d, 0
tlsblk:	.space 64

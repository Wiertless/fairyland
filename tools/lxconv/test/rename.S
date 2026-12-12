// x18 renaming fixture (freestanding). run.sh checks lxconv -v per function: ren_* renamed to a free register,
// spill_* renamed with a spilled register, stub_* / xedge_src left to stubs. _start checks every result under the
// harness (--stomp too); exit 0 and "rename ok" on success, exit code = failing check otherwise.
	.text
	.globl _start
	.type _start, @function
_start:
	mov x19, #0x1919
	movz x0, #0x10, lsl #16          // long loops so the stomp timer lands inside them
	bl ren_leaf
	movz x1, #0x10, lsl #16
	sub x2, x1, #1
	mul x1, x1, x2
	lsr x1, x1, #1
	mov w10, #1
	cmp x0, x1
	b.ne fail

	bl ren_tp
	mrs x1, tpidr_el0
	mov w10, #2
	cmp x0, x1
	b.ne fail

	mov x0, #0
	bl ren_branch
	mov w10, #3
	cmp x0, #7
	b.ne fail
	mov x0, #5
	bl ren_branch
	mov w10, #4
	cmp x0, #9
	b.ne fail

	movz x0, #0x10, lsl #16
	bl spill_loop
	movz x1, #0x10, lsl #16
	sub x2, x1, #1
	mul x1, x1, x2
	lsr x1, x1, #1
	add x1, x1, #145                 // 1+..+17 without 8
	mov w10, #5
	cmp x0, x1
	b.ne fail
	mov w10, #6
	mov x1, #0x1919
	cmp x19, x1                      // callee-saved survives the spill
	b.ne fail

	mov x0, #1000
	bl spill_mixed
	movz x1, #0xa3aa                 // 1000*999/2 + 145 + 1000 + 5 = 0x7a3aa
	movk x1, #0x7, lsl #16
	mov w10, #14
	cmp x0, x1
	b.ne fail

	mov x0, #0
	bl spill_tgt
	mov w10, #7
	cmp x0, #144
	b.ne fail
	mov x0, #3
	bl spill_tgt
	mov w10, #8
	cmp x0, #(103 + 144)
	b.ne fail
	mov x0, #4
	bl spill_tgt
	mov w10, #9
	cmp x0, #144
	b.ne fail

	mov x0, #40
	bl stub_call
	mov w10, #10
	cmp x0, #45
	b.ne fail

	mov x0, #3
	bl stub_br
	mov w10, #11
	cmp x0, #3
	b.ne fail

	bl xedge_src
	mov w10, #13
	cmp x0, #42
	b.ne fail

	mov x0, #3
	bl spill_bexit
	mov w10, #15
	cmp x0, #144
	b.ne fail
	mov x0, #5
	bl spill_bexit
	mov w10, #16
	cmp x0, #(105 + 144)
	b.ne fail

	mov x0, #1
	adr x1, msg
	mov x2, #10
	mov x8, #64
	svc #0
	mov x0, #0
	mov x8, #94
	svc #0
fail:
	mov w0, w10
	mov x8, #94
	svc #0
	.size _start, .-_start

// sum 0..n-1 in x18; x9 is written (clobbered for callers) and free in the loop
	.type ren_leaf, @function
ren_leaf:
	mov x9, #0
	mov x18, #0
	mov x1, #0
1:	add x18, x18, x1
	add x1, x1, #1
	cmp x1, x0
	b.ne 1b
	mov x0, x18
	ret
	.size ren_leaf, .-ren_leaf

	.type ren_tp, @function
ren_tp:
	mov x9, #0
	mrs x18, tpidr_el0
	add x0, x18, #0
	ret
	.size ren_tp, .-ren_tp

// x0 == 0 ? 7 : 9, through cbz x18 and adrp/ldr via x18
	.type ren_branch, @function
ren_branch:
	mov x9, #0
	mov x18, x0
	cbz x18, 1f
	mov x0, #9
	ret
1:	adrp x18, seven
	ldr x0, [x18, :lo12:seven]
	ret
	.size ren_branch, .-ren_branch

// sum 0..n-1 in x18 plus 1..17 (without x8); every other register is live across the loop, so x18 gets a
// register the web does not name (x9) whose value is parked in lx_thread meanwhile. Exit target has one pred.
	.type spill_loop, @function
spill_loop:
	mov x1, #1
	mov x2, #2
	mov x3, #3
	mov x4, #4
	mov x5, #5
	mov x6, #6
	mov x7, #7
	mov x9, #9
	mov x10, #10
	mov x11, #11
	mov x12, #12
	mov x13, #13
	mov x14, #14
	mov x15, #15
	mov x16, #16
	mov x17, #17
	mov x18, #0
	mov x8, #0
1:	add x18, x18, x8
	add x8, x8, #1
	cmp x8, x0
	b.ne 1b
	mov x0, x18
	add x0, x0, x1
	add x0, x0, x2
	add x0, x0, x3
	add x0, x0, x4
	add x0, x0, x5
	add x0, x0, x6
	add x0, x0, x7
	add x0, x0, x9
	add x0, x0, x10
	add x0, x0, x11
	add x0, x0, x12
	add x0, x0, x13
	add x0, x0, x14
	add x0, x0, x15
	add x0, x0, x16
	add x0, x0, x17
	ret
	.size spill_loop, .-spill_loop

// A stubbed web (x18 live into a call) before a spilled one: deciding at the first x18 site emits the spill
// stubs before that site's own stub. Returns n + 5 + spill_loop(n).
	.type spill_mixed, @function
spill_mixed:
	stp x29, x30, [sp, #-32]!
	mov x18, x0
	bl helper
	add x1, x0, x18
	str x1, [sp, #16]
	mov x0, x18
	mov x1, #1
	mov x2, #2
	mov x3, #3
	mov x4, #4
	mov x5, #5
	mov x6, #6
	mov x7, #7
	mov x9, #9
	mov x10, #10
	mov x11, #11
	mov x12, #12
	mov x13, #13
	mov x14, #14
	mov x15, #15
	mov x16, #16
	mov x17, #17
	mov x18, #0
	mov x8, #0
1:	add x18, x18, x8
	add x8, x8, #1
	cmp x8, x0
	b.ne 1b
	mov x0, x18
	add x0, x0, x1
	add x0, x0, x2
	add x0, x0, x3
	add x0, x0, x4
	add x0, x0, x5
	add x0, x0, x6
	add x0, x0, x7
	add x0, x0, x9
	add x0, x0, x10
	add x0, x0, x11
	add x0, x0, x12
	add x0, x0, x13
	add x0, x0, x14
	add x0, x0, x15
	add x0, x0, x16
	add x0, x0, x17
	ldr x1, [sp, #16]
	add x0, x0, x1
	ldp x29, x30, [sp], #32
	ret
	.size spill_mixed, .-spill_mixed

// n odd ? n+100 : 0, plus 2+..+17 without 8 (= 144). The join at 3: has a predecessor outside the web, so
// both web exits (tbz taken, fall after the last use) restore on the edge.
	.type spill_tgt, @function
spill_tgt:
	mov x1, #0
	mov x2, #2
	mov x3, #3
	mov x4, #4
	mov x5, #5
	mov x6, #6
	mov x7, #7
	mov x9, #9
	mov x10, #10
	mov x11, #11
	mov x12, #12
	mov x13, #13
	mov x14, #14
	mov x15, #15
	mov x16, #16
	mov x17, #17
	mov x8, #0
	cbz x0, 3f
	mov x18, x0
	tbz x18, #0, 3f
	add x8, x18, #100
3:	add x0, x8, x1
	add x0, x0, x2
	add x0, x0, x3
	add x0, x0, x4
	add x0, x0, x5
	add x0, x0, x6
	add x0, x0, x7
	add x0, x0, x9
	add x0, x0, x10
	add x0, x0, x11
	add x0, x0, x12
	add x0, x0, x13
	add x0, x0, x14
	add x0, x0, x15
	add x0, x0, x16
	add x0, x0, x17
	ret
	.size spill_tgt, .-spill_tgt

// n == 3 ? 0 : n+100 (n > 0), plus 144 as spill_tgt. The web leaves by a b.eq that does not name x18, into a
// join with a predecessor outside the web: that branch's own stub restores the spilled register.
	.type spill_bexit, @function
spill_bexit:
	mov x1, #0
	mov x2, #2
	mov x3, #3
	mov x4, #4
	mov x5, #5
	mov x6, #6
	mov x7, #7
	mov x9, #9
	mov x10, #10
	mov x11, #11
	mov x12, #12
	mov x13, #13
	mov x14, #14
	mov x15, #15
	mov x16, #16
	mov x17, #17
	mov x8, #0
	cbz x0, 3f
	mov x18, x0
	cmp x0, #3
	b.eq 3f
	add x8, x18, #100
3:	add x0, x8, x1
	add x0, x0, x2
	add x0, x0, x3
	add x0, x0, x4
	add x0, x0, x5
	add x0, x0, x6
	add x0, x0, x7
	add x0, x0, x9
	add x0, x0, x10
	add x0, x0, x11
	add x0, x0, x12
	add x0, x0, x13
	add x0, x0, x14
	add x0, x0, x15
	add x0, x0, x16
	add x0, x0, x17
	ret
	.size spill_bexit, .-spill_bexit

// x18 live across a call: no caller-saved register survives it, no callee-saved one is free, and a web with a
// call cannot spill -> stubs
	.type stub_call, @function
stub_call:
	stp x29, x30, [sp, #-16]!
	mov x18, x0
	bl helper
	add x0, x0, x18
	ldp x29, x30, [sp], #16
	ret
	.size stub_call, .-stub_call

	.type helper, @function
helper:
	mov x0, #5
	ret
	.size helper, .-helper

// indirect branch -> stubs
	.type stub_br, @function
stub_br:
	mov x9, #0
	mov x18, x0
	adr x1, 1f
	br x1
1:	mov x0, x18
	ret
	.size stub_br, .-stub_br

// reads x18 at entry (not AAPCS; conversion check only, never called: its caller would not pass x18) -> stubs
	.type stub_entry, @function
stub_entry:
	mov x9, #0
	add x0, x0, x18
	ret
	.size stub_entry, .-stub_entry

// entered in the middle from xedge_src with x18 live (like a .cold part jumping back) -> stubs, in both
	.type stub_xedge, @function
stub_xedge:
	mov x9, #0
	mov x18, #1
.Lmid:
	add x0, x18, #1
	ret
	.size stub_xedge, .-stub_xedge

	.type xedge_src, @function
xedge_src:
	mov x9, #0
	mov x18, #41
	b .Lmid
	.size xedge_src, .-xedge_src

	.data
	.p2align 3
seven:	.quad 7
msg:	.ascii "rename ok\n"

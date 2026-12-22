// sp-alignment fixture (freestanding). x18 is live into every function (set by _start), so its sites get stubs.
// Darwin faults sp-based accesses while sp % 16 != 0; lxconv's stubs push through sp, so where sp % 16 is known
// they must realign first. run.sh checks per symbol: realign_N_* sites go to a stub that opens with
// `sub sp, sp, #N` (and lxconv -v logs it), keep_* sites (sp unknown there) to a stub that does not. qemu-user
// doesn't check sp alignment, so the run under the harness only checks results.
	.text
	.globl _start
	.type _start, @function
_start:
	mov x18, #5
	mov x0, #0
	bl sp8
	mov w10, #1
	cmp x0, #11
	b.ne fail
	bl spe8
	mov w10, #2
	cmp x0, #24
	b.ne fail
	bl spmerge
	mov w10, #3
	cmp x0, #30
	b.ne fail
	bl guess
	mov w10, #4
	cmp x0, #36
	b.ne fail
	mov x0, #1
	adr x1, msg
	mov x2, #11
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

// like runtime/lxk/test/guest/spalign.c: x0 += x18; x18++; x0 += x18
	.type sp8, @function
sp8:
	sub sp, sp, #8
realign_8_sp8_a:
	add x0, x0, x18
realign_8_sp8_b:
	add x18, x18, #1
realign_8_sp8_c:
	add x0, x0, x18
	add sp, sp, #8
	ret
	.size sp8, .-sp8

// pixman's NEON prologue shape; generic, branch, tpidr and svc stubs inside it, then `mov sp, x29` (unknown)
	.type spe8, @function
spe8:
	stp x29, x30, [sp, #-16]!
	mov x29, sp
	sub sp, sp, #0xe8
	mov x2, x0
	mov x8, #172                     // getpid
realign_8_svc:
	svc #0
	mov x0, x2
realign_8_e8_add:
	add x0, x0, x18
realign_8_e8_cbz:
	cbz x18, 1f
realign_8_e8_mrs:
	mrs x1, tpidr_el0
	add x0, x0, #1
1:	mov sp, x29
keep_e8_after_mov:
	add x0, x0, x18
	ldp x29, x30, [sp], #16
	ret
	.size spe8, .-spe8

// paths that disagree on sp % 16 merge: unknown
	.type spmerge, @function
spmerge:
	mov x9, sp
	cbz x0, 1f
	sub sp, sp, #8
1:
keep_merge:
	add x0, x0, x18
	mov sp, x9
	ret
	.size spmerge, .-spmerge

// no symbol type, size or CFI (like pixman's NEON asm): lxconv guesses the function from the rets around it;
// x18 stubs realign, svc stubs don't trust the guess
	ret
guess:
	stp x29, x30, [sp, #-16]!
	mov x29, sp
	sub sp, sp, #0xe8
realign_8_guess:
	add x0, x0, x18
	mov x2, x0
	mov x8, #172                     // getpid
keep_guess_svc:
	svc #0
	mov x0, x2
	add sp, sp, #0xe8
	ldp x29, x30, [sp], #16
	ret

	.section .rodata
msg:	.ascii "spalign ok\n"

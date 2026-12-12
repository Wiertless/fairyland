// SVE form with an sp base (Rn at bits 16-20). Harness only: the M1 iPad has no SVE.
	.text
	.globl _start
_start:
	.arch_extension sve
	addvl x18, sp, #2
	addvl x6, sp, #2
	cmp x18, x6
	cset w0, ne
	mov x8, #94
	svc #0

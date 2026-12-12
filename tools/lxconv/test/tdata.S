// Regression: a $d mapping symbol in .tdata (value 0) must not hide the code (lxconv used to skip everything).
	.section .tdata,"awT",%progbits
	.p2align 3
tv:	.quad 0x1234
	.text
	.globl _start
_start:
	mov x0, #0
	mov x8, #93
	svc #0

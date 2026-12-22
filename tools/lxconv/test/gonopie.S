// Regression: a non-PIE Go executable (go build's default, internal linker: no relocations) must be refused, not
// rebased by the scan (it then died on unrelocated string/moduledata pointers). .go.buildinfo marks Go.
	.section .go.buildinfo,"aw"
	.p2align 4
	.quad _start
	.text
	.globl _start
_start:
	mov x0, #0
	mov x8, #93
	svc #0

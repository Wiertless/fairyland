// Shipped unconverted (gzipped; build.sh): lxk must convert it on first use (conv.c). Uses x18 and a raw svc,
// both fatal on iOS unless rewritten.
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>
int main(void) {
	uint64_t v;
	__asm__ volatile("mov x18, %1\n add x18, x18, #1\n mov %0, x18" : "=r"(v) : "r"((uint64_t)41) : "x18");
	register long x8 __asm__("x8") = 172, x0 __asm__("x0");  // getpid
	__asm__ volatile("svc #0" : "=r"(x0) : "r"(x8) : "memory");
	printf("x18 %llu svc %s\n", (unsigned long long)v, x0 == getpid() ? "ok" : "bad");
	return 0;
}

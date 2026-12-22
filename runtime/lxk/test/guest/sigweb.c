// x18 spill webs under signals. GTK's flip_buffer (gtkcairoblur.c, word for word from Alpine's libgtk-3) keeps a
// loop counter in x18 while x16, x17 and x30 are taken, so lxconv renames x18 to x19 and parks x19's own value in
// lx_thread meanwhile. phosh's shadow blur overran its buffer in it on the iPad while glycin's children exited.
// Here the main thread runs it and checks every result while another thread sends SIGUSR1 (whose handler runs
// the same function on its own buffers) and forked children exit (SIGCHLD). Prints "sigweb ok".
#define _GNU_SOURCE
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

void flip(unsigned char *dst, const unsigned char *src, int width, int height);
__asm__(".text\n .globl flip\n .type flip, @function\n .p2align 4\nflip:\n"
        " .inst 0x7100005f, 0x540006ed, 0x7100007f, 0x540006cd, 0x93407c49, 0xa9bf7bfd, 0xd2800010, 0x52800011\n"
        " .inst 0x5280020e, 0x52800012, 0x910003fd, 0x6b0e005f, 0x8b10003e, 0x1a8ed04e, 0xd280000d, 0x5280000f\n"
        " .inst 0x6b1001df, 0x5400034d, 0x110041a7, 0x8b2fc3cc, 0x6b0300ff, 0x2a1103eb, 0x1a83d0e7, 0x2a1203ea\n"
        " .inst 0x6b0d00ff, 0x540001ad, 0xaa0c03e5, 0xaa0d03e4, 0x8b2bc008, 0xd503201f, 0xd503201f, 0xd503201f\n"
        " .inst 0x394000a6, 0x8b0900a5, 0x38246906, 0x91000484, 0x6b0400ff, 0x54ffff6c, 0x1100054a, 0x9100058c\n"
        " .inst 0x0b03016b, 0x6b0e015f, 0x54fffdc1, 0x910041ad, 0x0b0211ef, 0x6b0d007f, 0x54fffc4c, 0x91004210\n"
        " .inst 0x6b10005f, 0x540000ad, 0x0b031231, 0x2a1003f2, 0x1100420e, 0x17ffffd6, 0xa8c17bfd, 0xd65f03c0\n"
        " .inst 0xd65f03c0\n"
        " .size flip, .-flip\n");

// The same loop with x19 (saved on the stack) where GTK has x18: no x18, so lxconv leaves it alone. Mode "nox18".
void flip19(unsigned char *dst, const unsigned char *src, int width, int height);
__asm__(".text\n .globl flip19\n .type flip19, @function\n .p2align 4\nflip19:\n"
        " cmp w2, #0\n b.le 9f\n cmp w3, #0\n b.le 9f\n"
        " sxtw x9, w2\n stp x29, x30, [sp, #-32]!\n str x19, [sp, #16]\n mov x16, #0\n mov w17, #0\n mov w14, #16\n"
        " mov w19, #0\n mov x29, sp\n"
        "1: cmp w2, w14\n add x30, x1, x16\n csel w14, w2, w14, le\n mov x13, #0\n mov w15, #0\n"
        "2: cmp w14, w16\n b.le 5f\n add w7, w13, #16\n add x12, x30, w15, sxtw\n cmp w7, w3\n mov w11, w17\n"
        " csel w7, w7, w3, le\n mov w10, w19\n"
        "3: cmp w7, w13\n b.le 4f\n mov x5, x12\n mov x4, x13\n add x8, x0, w11, sxtw\n"
        "6: ldrb w6, [x5]\n add x5, x5, x9\n strb w6, [x8, x4]\n add x4, x4, #1\n cmp w7, w4\n b.gt 6b\n"
        "4: add w10, w10, #1\n add x12, x12, #1\n add w11, w11, w3\n cmp w10, w14\n b.ne 3b\n"
        "5: add x13, x13, #16\n add w15, w15, w2, lsl #4\n cmp w3, w13\n b.gt 2b\n"
        " add x16, x16, #16\n cmp w2, w16\n b.le 8f\n add w17, w17, w3, lsl #4\n mov w19, w16\n add w14, w16, #16\n b 1b\n"
        "8: ldr x19, [sp, #16]\n ldp x29, x30, [sp], #32\n9: ret\n"
        " .size flip19, .-flip19\n");

// regcheck(seed, n): fills x0-x17, x19-x30 (not x18, sp) with seed-derived patterns, spins n rounds, then
// returns 0 if all still hold, else 100 + the first register that changed. Mode "regs".
long regcheck(long seed, long n);
__asm__(".text\n .globl regcheck\n .type regcheck, @function\n .p2align 4\nregcheck:\n"
        " stp x29, x30, [sp, #-112]!\n stp x19, x20, [sp, #16]\n stp x21, x22, [sp, #32]\n stp x23, x24, [sp, #48]\n"
        " stp x25, x26, [sp, #64]\n stp x27, x28, [sp, #80]\n str x0, [sp, #96]\n str x1, [sp, #104]\n"
        " mov x9, x0\n"
#define R(n) " add x" #n ", x9, #" #n "\n"
        R(0) R(1) R(2) R(3) R(4) R(5) R(6) R(7) R(8) R(10) R(11) R(12) R(13) R(14) R(15) R(16) R(17)
        R(19) R(20) R(21) R(22) R(23) R(24) R(25) R(26) R(27) R(28) R(29) R(30)
        " ldr x9, [sp, #104]\n"
        "1: subs x9, x9, #1\n b.ne 1b\n"
        " ldr x9, [sp, #96]\n"
#define C(n) " add x9, x9, #" #n "\n cmp x" #n ", x9\n b.ne 8f\n sub x9, x9, #" #n "\n mov x8, #(100 + " #n ")\n"
        " mov x8, #100\n"
        C(0) C(1) C(2) C(3) C(4) C(5) C(6) C(7) C(10) C(11) C(12) C(13) C(14) C(15) C(16) C(17)
        C(19) C(20) C(21) C(22) C(23) C(24) C(25) C(26) C(27) C(28) C(29) C(30)
        " mov x0, #0\n b 9f\n"
        "8: mov x0, x8\n"
        "9: ldp x19, x20, [sp, #16]\n ldp x21, x22, [sp, #32]\n ldp x23, x24, [sp, #48]\n"
        " ldp x25, x26, [sp, #64]\n ldp x27, x28, [sp, #80]\n ldp x29, x30, [sp], #112\n ret\n"
        " .size regcheck, .-regcheck\n");
#undef R
#undef C

enum { W = 200, H = 131 };
static unsigned char src[W * H], dst[W * H], hsrc[W * H], hdst[W * H];
static volatile int usr1, chld, bad_handler, stop, handler_flips = 1, regs_mode;
static void (*hfl)(unsigned char *, const unsigned char *, int, int);

static int check(const unsigned char *d, const unsigned char *s) {
	for (int i = 0; i < W; i++)
		for (int j = 0; j < H; j++)
			if (d[i * H + j] != s[j * W + i]) return 0;
	return 1;
}

static pid_t parent;
static volatile int wrong_thread;
static void on_usr1(int sig) {
	(void)sig;
	if (gettid() != parent) {  // pthread_kill(main thread): Linux runs the handler there, never elsewhere
		char m[96];
		int n = snprintf(m, sizeof m, "sigweb: SIGUSR1 for thread %d ran on thread %d\n", (int)parent, (int)gettid());
		write(1, m, (size_t)n);
		_exit(5);
	}
	if (getpid() != parent) { static const char m[] = "sigweb: SIGUSR1 sent to the parent reached a child\n"; write(2, m, sizeof m - 1); _exit(4); }
	if (regs_mode) {
		long r = regcheck(0x5100000 + usr1 * 0x1000, 20000);
		if (r) { char m[64]; int n = snprintf(m, sizeof m, "sigweb: handler x%ld changed\n", r - 100); write(1, m, (size_t)n); _exit(6); }
	} else if (handler_flips) {
		memset(hdst, 0, sizeof hdst);
		hfl(hdst, hsrc, W, H);
		if (!check(hdst, hsrc)) bad_handler = 1;
	}
	usr1++;
}
static void on_chld(int sig) { (void)sig; chld++; }
static volatile int nested;  // mode "nested": SIGUSR2 (trivial handler) as well, no children
static void on_usr2(int sig) { (void)sig; }

static void *pester(void *main_thread) {
	while (!stop) {
		pthread_kill(*(pthread_t *)main_thread, SIGUSR1);
		usleep(200);
		if (nested) pthread_kill(*(pthread_t *)main_thread, SIGUSR2), usleep(37);
	}
	return NULL;
}

// argv[1] (debugging): "plain" = the handler does not flip, "nosig" = no SIGUSR1, "nofork" = no children
int main(int argc, char **argv) {
	const char *mode = argc > 1 ? argv[1] : "";
	parent = getpid();
	if (!strcmp(mode, "plain")) handler_flips = 0;
	int quiet = !strcmp(mode, "quiet");  // neither signals nor children
	if (quiet) mode = "nosig";
	void (*fl)(unsigned char *, const unsigned char *, int, int) = flip;
	if (!strcmp(mode, "nox18")) fl = flip19;
	hfl = flip;
	if (!strcmp(mode, "nested")) nested = 1, mode = "nofork";
	if (!strcmp(mode, "regs")) {
		regs_mode = nested = 1;
		pthread_t self = pthread_self(), th;
		struct sigaction sa = {.sa_handler = on_usr1, .sa_flags = SA_RESTART};
		sigaction(SIGUSR1, &sa, NULL);
		sa.sa_handler = on_usr2;
		sigaction(SIGUSR2, &sa, NULL);
		pthread_create(&th, NULL, pester, &self);
		for (int it = 0; it < 4000; it++) {
			long r = regcheck(0x7700000 + it * 0x1000, 50000);
			if (r) { printf("sigweb: x%ld changed (%d SIGUSR1)\n", r - 100, usr1); return 1; }
		}
		stop = 1;
		pthread_join(th, NULL);
		printf("sigweb regs ok (%d SIGUSR1)\n", usr1);
		return 0;
	}
	if (!strcmp(mode, "nested19")) nested = 1, mode = "nofork", fl = hfl = flip19;
	for (int k = 0; k < W * H; k++) src[k] = (unsigned char)(k * 7), hsrc[k] = (unsigned char)(k * 13 + 5);
	struct sigaction sa = {.sa_handler = on_usr1, .sa_flags = SA_RESTART};
	sigaction(SIGUSR1, &sa, NULL);
	sa.sa_handler = on_chld;
	sigaction(SIGCHLD, &sa, NULL);
	sa.sa_handler = on_usr2;
	sigaction(SIGUSR2, &sa, NULL);
	pthread_t self = pthread_self(), th;
	if (strcmp(mode, "nosig")) pthread_create(&th, NULL, pester, &self);
	int children = 0;
	for (int it = 0; it < 3000; it++) {
		memset(dst, 0, sizeof dst);
		fl(dst, src, W, H);
		if (wrong_thread) { printf("sigweb: SIGUSR1 for the main thread %d ran on thread %d\n", parent, wrong_thread); return 1; }
		if (!check(dst, src)) { printf("sigweb: wrong result at iteration %d (%d SIGUSR1, %d SIGCHLD)\n", it, usr1, chld); return 1; }
		if (it % 100 == 0 && strcmp(mode, "nofork") && !quiet) {
			pid_t p = fork();
			if (p == 0) _exit(0);
			if (p > 0) children++;
		}
		int st;
		pid_t w;
		while ((w = waitpid(-1, &st, WNOHANG)) > 0)
			if (!WIFEXITED(st) || WEXITSTATUS(st)) { printf("sigweb: child %d ended with status %#x\n", w, st); return 1; }
	}
	stop = 1;
	if (strcmp(mode, "nosig")) pthread_join(th, NULL);
	int st, bad_child = 0;
	while (waitpid(-1, &st, 0) > 0) if (!WIFEXITED(st) || WEXITSTATUS(st)) bad_child = st;
	if (bad_child) { printf("sigweb: a child ended with status %#x\n", bad_child); return 1; }
	if (wrong_thread) { printf("sigweb: SIGUSR1 for the main thread ran on thread %d\n", wrong_thread); return 1; }
	if (bad_handler) { printf("sigweb: wrong result in the handler\n"); return 1; }
	if (!*mode && (usr1 < 10 || chld < 1)) { printf("sigweb: too few signals (%d SIGUSR1, %d SIGCHLD, %d children)\n", usr1, chld, children); return 1; }
	printf("sigweb ok\n");
	return 0;
}

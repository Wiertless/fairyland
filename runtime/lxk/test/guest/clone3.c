// lxk guest test: clone3 (fork, vfork and thread forms), CLONE_PIDFD, CLONE_PARENT, CLONE_CLEAR_SIGHAND, clone with
// a child stack, the errors.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s (errno %d)\n", __LINE__, #c, errno); exit(1); } } while (0)
#define PIDFD 0x1000ull
#define CLEAR_SIGHAND 0x100000000ull

struct args { uint64_t flags, pidfd, child_tid, parent_tid, exit_signal, stack, stack_size, tls, set_tid, set_tid_size, cgroup; };

// clone3 with a new stack: the child runs fn(arg) on it and exits
static long clone3_fn(struct args *a, int (*fn)(void *), void *arg) {
#ifdef __aarch64__
	register long x0 __asm__("x0") = (long)a;
	register long x1 __asm__("x1") = sizeof *a;
	register long x2 __asm__("x2") = (long)fn;
	register long x3 __asm__("x3") = (long)arg;
	register long x8 __asm__("x8") = 435;
	__asm__ volatile("svc #0\n cbnz x0, 1f\n mov x0, x3\n blr x2\n mov x8, #93\n svc #0\n 1:\n"
	                 : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3), "r"(x8) : "memory", "cc", "x30");
	return x0;
#else  // the native oracle
	long r;
	register int (*f)(void *) __asm__("r12") = fn;
	register void *g __asm__("r13") = arg;
	__asm__ volatile("syscall\n test %%rax, %%rax\n jnz 1f\n mov %%r13, %%rdi\n call *%%r12\n mov %%eax, %%edi\n"
	                 " mov $60, %%eax\n syscall\n 1:\n"
	                 : "=a"(r) : "a"(435L), "D"(a), "S"(sizeof *a), "r"(f), "r"(g) : "rcx", "r11", "memory", "cc");
	return r;
#endif
}

static volatile int shared;
static int vf(void *p) { shared = *(int *)p; return 7; }
static volatile int tdone;
static int thr(void *p) { __atomic_store_n(&tdone, *(int *)p, __ATOMIC_SEQ_CST); return 0; }
static void h(int s) { (void)s; }
static int cfn(void *p) { _exit(*(int *)p); }

static int exit_of(int pid, int opts) {
	int st;
	CHECK(waitpid(pid, &st, opts) == pid);
	return WIFEXITED(st) ? WEXITSTATUS(st) : -WTERMSIG(st);
}

int main(void) {
	alarm(30);
	static char stack[65536] __attribute__((aligned(16)));
	// fork form
	struct args a = {.exit_signal = SIGCHLD};
	long pid = syscall(435, &a, sizeof a);
	if (!pid) _exit(3);
	CHECK(pid > 0 && exit_of(pid, 0) == 3);
	pid = syscall(435, &a, 64);  // the first version's size
	if (!pid) _exit(2);
	CHECK(pid > 0 && exit_of(pid, 0) == 2);
	// errors
	CHECK(syscall(435, &a, 32) == -1 && errno == EINVAL);
	struct { struct args a; uint64_t more; } big = {a, 1};
	CHECK(syscall(435, &big, sizeof big) == -1 && errno == E2BIG);
	a.flags = SIGCHLD;
	CHECK(syscall(435, &a, sizeof a) == -1 && errno == EINVAL);  // the signal goes in exit_signal
	a.flags = 1ull << 60;
	CHECK(syscall(435, &a, sizeof a) == -1 && errno == EINVAL);  // unknown flag
	a.flags = 0, a.exit_signal = 100;
	CHECK(syscall(435, &a, sizeof a) == -1 && errno == EINVAL);
	a.exit_signal = SIGCHLD, a.stack = (uint64_t)stack;
	CHECK(syscall(435, &a, sizeof a) == -1 && errno == EINVAL);  // a stack needs its size
	a.stack = 0, a.flags = CLEAR_SIGHAND | 0x800 | 0x100;
	CHECK(syscall(435, &a, sizeof a) == -1 && errno == EINVAL);  // CLEAR_SIGHAND with SIGHAND
	a.flags = 0x10000;
	CHECK(syscall(435, &a, sizeof a) == -1 && errno == EINVAL);  // THREAD without SIGHAND and VM

	// CLONE_PIDFD: readable once the child is gone, close-on-exec
	int fd = -1, go[2];
	CHECK(pipe(go) == 0);
	a = (struct args){.flags = PIDFD, .pidfd = (uint64_t)&fd, .exit_signal = SIGCHLD};
	pid = syscall(435, &a, sizeof a);
	if (!pid) { char c; close(go[1]); CHECK(fcntl(fd, F_GETFD) == -1); read(go[0], &c, 1); _exit(4); }
	CHECK(pid > 0 && fd >= 0 && (fcntl(fd, F_GETFD) & FD_CLOEXEC));
	struct pollfd pf = {fd, POLLIN, 0};
	CHECK(poll(&pf, 1, 0) == 0);
	CHECK(write(go[1], "x", 1) == 1);
	CHECK(poll(&pf, 1, 5000) == 1 && (pf.revents & POLLIN));
	CHECK(exit_of(pid, 0) == 4);
	close(fd);
	// ... through clone(): the pidfd comes where the parent tid would
	int code = 5;
	fd = -1;
	pid = clone(cfn, stack + sizeof stack, PIDFD | SIGCHLD, &code, &fd);
	CHECK(pid > 0 && fd >= 0);
	CHECK(exit_of(pid, 0) == 5);
	close(fd);
	// clone() with a stack and its own memory
	code = 6;
	pid = clone(cfn, stack + sizeof stack, SIGCHLD, &code);
	CHECK(pid > 0 && exit_of(pid, 0) == 6);

	// vfork form, as posix_spawn does it: CLONE_VM | CLONE_VFORK | CLONE_CLEAR_SIGHAND
	signal(SIGUSR1, h);
	signal(SIGUSR2, SIG_IGN);
	int v = 42;
	fd = -1;
	a = (struct args){.flags = CLONE_VM | CLONE_VFORK | CLEAR_SIGHAND | PIDFD, .pidfd = (uint64_t)&fd,
	                  .exit_signal = SIGCHLD, .stack = (uint64_t)stack, .stack_size = sizeof stack};
	pid = clone3_fn(&a, vf, &v);
	CHECK(pid > 0 && shared == 42 && fd >= 0 && exit_of(pid, 0) == 7);
	close(fd);
	struct sigaction old;
	CHECK(sigaction(SIGUSR1, NULL, &old) == 0 && old.sa_handler == h);
	// CLEAR_SIGHAND in a fork child: handlers gone, ignored stays ignored
	a = (struct args){.flags = CLEAR_SIGHAND, .exit_signal = SIGCHLD};
	pid = syscall(435, &a, sizeof a);
	if (!pid) {
		CHECK(sigaction(SIGUSR1, NULL, &old) == 0 && old.sa_handler == SIG_DFL);
		CHECK(sigaction(SIGUSR2, NULL, &old) == 0 && old.sa_handler == SIG_IGN);
		_exit(0);
	}
	CHECK(pid > 0 && exit_of(pid, 0) == 0);

	// CLONE_PARENT: the new process is the caller's sibling
	int p[2];
	CHECK(pipe(p) == 0);
	int child = fork();
	if (!child) {
		a = (struct args){.flags = CLONE_PARENT};
		long s = syscall(435, &a, sizeof a);
		if (!s) { int pp = getppid(); write(p[1], &pp, sizeof pp); _exit(9); }
		int n = (int)s;
		write(p[1], &n, sizeof n);
		int st;
		_exit(waitpid(n, &st, 0) == -1 && errno == ECHILD ? 0 : 1);
	}
	close(p[1]);
	int x[2];
	CHECK(read(p[0], &x[0], sizeof(int)) == sizeof(int) && read(p[0], &x[1], sizeof(int)) == sizeof(int));
	int sib = x[0] == getpid() ? x[1] : x[0], ppid = x[0] == getpid() ? x[0] : x[1];
	CHECK(ppid == getpid() && sib != child);
	CHECK(exit_of(sib, 0) == 9);
	CHECK(exit_of(child, 0) == 0);

	// thread form
	v = 11;
	int tid = 0, ctid = 1;
	static char tls[4096] __attribute__((aligned(16)));
	a = (struct args){.flags = CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD | CLONE_SYSVSEM |
	                           CLONE_SETTLS | CLONE_PARENT_SETTID | CLONE_CHILD_CLEARTID,
	                  .parent_tid = (uint64_t)&tid, .child_tid = (uint64_t)&ctid, .stack = (uint64_t)stack,
	                  .stack_size = sizeof stack, .tls = (uint64_t)(tls + 2048)};
	pid = clone3_fn(&a, thr, &v);
	CHECK(pid > 0 && tid == pid);
	for (int i = 0; i < 1000 && __atomic_load_n(&ctid, __ATOMIC_SEQ_CST); i++) usleep(1000);
	CHECK(tdone == 11 && ctid == 0);
	puts("clone3 ok");
	return 0;
}

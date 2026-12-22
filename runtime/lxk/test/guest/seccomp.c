// seccomp filters and strict mode as sshd, Chromium's sandbox library and libseccomp use them. Prints "seccomp ok".
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { printf("seccomp FAIL line %d: %s (errno %d)\n", __LINE__, #c, errno); fflush(stdout); _exit(1); } } while (0)

struct insn { uint16_t code; uint8_t jt, jf; uint32_t k; };
struct prog { unsigned short len; struct insn *f; };
struct data { int nr; uint32_t arch; uint64_t ip, args[6]; };
#if defined __aarch64__
#define ARCH 0xc00000b7u
#else
#define ARCH 0xc000003eu
#endif
enum { LD = 0x20, RET = 0x06, RETA = 0x16, JEQ = 0x15, JGE = 0x35, JSET = 0x45, JA = 0x05, AND = 0x54, ST = 0x02, LDM = 0x60, LDI = 0x00, DIVX = 0x3c, TAX = 0x07 };
#define NR LD, 0, 0, offsetof(struct data, nr)
#define ARG(n) LD, 0, 0, offsetof(struct data, args[n])  // the low half
#define ALLOW 0x7fff0000u
#define ERRNO(e) (0x00050000u | (e))
#define TRAP(d) (0x00030000u | (d))
#define KILL 0u
#define KILL_PROCESS 0x80000000u
#define P(...) ((struct prog){sizeof((struct insn[]){__VA_ARGS__}) / sizeof(struct insn), (struct insn[]){__VA_ARGS__}})

static long install(unsigned flags, struct prog p) { return syscall(SYS_seccomp, 1, flags, &p); }
static struct prog deny(int nr, uint32_t with) {  // everything but nr is allowed
	static struct insn f[4];
	memcpy(f, (struct insn[]){{NR}, {JEQ, 0, 1, (uint32_t)nr}, {RET, 0, 0, with}, {RET, 0, 0, ALLOW}}, sizeof f);
	return (struct prog){4, f};
}

// runs f in a child -> its wait status
static int in_child(void (*f)(void)) {
	fflush(stdout);
	pid_t p = fork();
	CHECK(p >= 0);
	if (!p) { alarm(20); f(); _exit(0); }
	int ws;
	CHECK(waitpid(p, &ws, 0) == p);
	return ws;
}
static int seccomp_line(const char *name) {
	FILE *f = fopen("/proc/self/status", "r");
	char l[200];
	int v = -1;
	size_t n = strlen(name);
	while (f && fgets(l, sizeof l, f)) if (!strncmp(l, name, n) && l[n] == ':') v = atoi(l + n + 1);
	if (f) fclose(f);
	return v;
}

static void errnos(void) {
	CHECK(prctl(PR_GET_SECCOMP) == 0 && seccomp_line("Seccomp") == 0);
	CHECK(!prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0));
	// arch first, then the call, then an argument (64 bits of it), as real filters do
	struct prog p = P({LD, 0, 0, offsetof(struct data, arch)}, {JEQ, 1, 0, ARCH}, {RET, 0, 0, KILL_PROCESS}, {NR},
	                  {JEQ, 0, 3, SYS_getpriority}, {ARG(1)}, {JEQ, 0, 1, 77}, {RET, 0, 0, ERRNO(ENETDOWN)}, {RET, 0, 0, ALLOW});
	CHECK(!prctl(PR_SET_SECCOMP, 2, &p));
	CHECK(prctl(PR_GET_SECCOMP) == 2 && seccomp_line("Seccomp") == 2 && seccomp_line("NoNewPrivs") == 1);
	CHECK(syscall(SYS_getpriority, 0, 77) == -1 && errno == ENETDOWN);
	CHECK(syscall(SYS_getpriority, 0, 0) >= 0);
	// a second one on top: the stricter answer wins, whichever filter gives it
	CHECK(!install(0, deny(SYS_getppid, ERRNO(5000))));  // capped
	errno = 0;
	CHECK(syscall(SYS_getppid) == -1 && errno == 4095);
	CHECK(syscall(SYS_getpriority, 0, 77) == -1 && errno == ENETDOWN);
	CHECK(!install(0, deny(SYS_getppid, ERRNO(EXDEV))));  // the newest with the same action
	CHECK(syscall(SYS_getppid) == -1 && errno == EXDEV);
	CHECK(!install(0, deny(SYS_getppid, 0x7ffc0000)));     // LOG allows, the older ones do not
	CHECK(syscall(SYS_getppid) == -1);
	CHECK(!install(0, deny(SYS_getsid, 0x7ff00000)) && syscall(SYS_getsid, 0) == -1 && errno == ENOSYS);  // TRACE, no tracer
	// scratch memory, a jump over, a division by zero (which is the action KILL_THREAD) not reached
	p = P({NR}, {ST, 0, 0, 3}, {LDI, 0, 0, 1}, {JA, 0, 0, 1}, {RET, 0, 0, KILL_PROCESS}, {LDM, 0, 0, 3}, {JEQ, 0, 1, SYS_getpgid},
	      {RET, 0, 0, ERRNO(EDOM)}, {RET, 0, 0, ALLOW});
	CHECK(!install(0, p) && syscall(SYS_getpgid, 0) == -1 && errno == EDOM);
	// children and new programs keep them
	pid_t c = fork();
	if (!c) _exit(syscall(SYS_getpriority, 0, 77) == -1 && errno == ENETDOWN ? 7 : 8);
	int ws;
	CHECK(waitpid(c, &ws, 0) == c && WEXITSTATUS(ws) == 7);
	c = fork();
	if (!c) { execl("/proc/self/exe", "seccomp", "after-exec", (char *)0); _exit(9); }
	CHECK(waitpid(c, &ws, 0) == c && WEXITSTATUS(ws) == 21);
	c = vfork();
	if (!c) { execl("/proc/self/exe", "seccomp", "after-exec", (char *)0); _exit(9); }
	CHECK(waitpid(c, &ws, 0) == c && WEXITSTATUS(ws) == 21);
}

static volatile sig_atomic_t trapped, bad;
static void on_sys(int s, siginfo_t *i, void *uc_) {
	ucontext_t *uc = uc_;
	struct { int signo, err, code, pad; void *addr; int nr; unsigned arch; } *k = (void *)i;
	trapped++;
	bad |= s != SIGSYS || k->code != 1 || k->err != 0x123 || k->arch != ARCH || !k->addr;
#if defined __aarch64__
	if (k->nr == SYS_getpriority) uc->uc_mcontext.regs[0] = uc->uc_mcontext.regs[0] + uc->uc_mcontext.regs[1];
#else
	if (k->nr == SYS_getpriority) uc->uc_mcontext.gregs[REG_RAX] = uc->uc_mcontext.gregs[REG_RDI] + uc->uc_mcontext.gregs[REG_RSI];
#endif
	else bad |= 2;
}
static void trap(void) {
	struct sigaction sa = {.sa_sigaction = on_sys, .sa_flags = SA_SIGINFO | SA_NODEFER};
	CHECK(!sigaction(SIGSYS, &sa, NULL));
	CHECK(!prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) && !install(0, deny(SYS_getpriority, TRAP(0x123))));
	for (int n = 1; n <= 200; n++) CHECK(syscall(SYS_getpriority, 1000, n) == 1000 + n && trapped == n && !bad);  // the handler answers
	kill(getpid(), SIGCHLD);
}
static void trap_blocked(void) {
	sigset_t s;
	sigemptyset(&s), sigaddset(&s, SIGSYS);
	signal(SIGSYS, SIG_IGN);
	sigprocmask(SIG_BLOCK, &s, NULL);
	prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0), install(0, deny(SYS_getpriority, TRAP(1)));
	syscall(SYS_getpriority, 0, 0);
}
static void killed(void) {
	signal(SIGSYS, SIG_IGN);
	prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0), install(0, deny(SYS_getpriority, KILL));
	syscall(SYS_getpriority, 0, 0);
}
static void killed_process(void) {
	prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0), install(0, deny(SYS_getpriority, KILL_PROCESS));
	syscall(SYS_getpriority, 0, 0);
}
static void strict_ok(void) {
	CHECK(!prctl(PR_SET_SECCOMP, 1));
	(void)!write(2, "", 0);
	syscall(SYS_exit, 3);
}
static void strict_bad(void) { prctl(PR_SET_SECCOMP, 1); syscall(SYS_getpid); }

static pthread_barrier_t bar;
static long seen[2];
static void *looks(void *a) {
	pthread_barrier_wait(&bar);
	pthread_barrier_wait(&bar);
	seen[(long)a] = syscall(SYS_getpriority, 0, 0) == -1 ? errno : 0;
	return NULL;
}
static void *own_way(void *a) {
	pthread_barrier_wait(&bar);
	*(long *)a = install(0, deny(SYS_getsid, ERRNO(1)));
	pthread_barrier_wait(&bar);
	pthread_barrier_wait(&bar);
	return NULL;
}
static void *dies(void *a) { (void)a; syscall(SYS_getpriority, 0, 0); return (void *)1; }
static void threads(void) {
	pthread_t t[2];
	CHECK(!prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0));
	pthread_barrier_init(&bar, NULL, 2);
	// a filter is the thread's own, unless it is synchronised
	for (int sync = 0; sync < 2; sync++) {
		CHECK(!pthread_create(&t[0], NULL, looks, (void *)(long)sync));
		pthread_barrier_wait(&bar);
		CHECK(!install((unsigned)sync, deny(SYS_getpriority, ERRNO(EDOM))));
		pthread_barrier_wait(&bar);
		CHECK(!pthread_join(t[0], NULL) && seen[sync] == (sync ? EDOM : 0));
	}
	// one that went its own way cannot be: its id comes back
	long mine = -1, tid;
	CHECK(!pthread_create(&t[0], NULL, own_way, &mine));
	pthread_barrier_wait(&bar);
	pthread_barrier_wait(&bar);
	tid = install(1, deny(SYS_getsid, ERRNO(2)));
	CHECK(mine == 0 && tid > 0 && tid != getpid());
	CHECK(install(1 | 16, deny(SYS_getsid, ERRNO(2))) == -1 && errno == ESRCH);
	pthread_barrier_wait(&bar);
	CHECK(!pthread_join(t[0], NULL));
}
static void thread_killed(void) {  // KILL_THREAD ends the thread, not the process
	pthread_t t;
	prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0), install(0, deny(SYS_getpriority, KILL));
	pthread_create(&t, NULL, dies, NULL);
	usleep(300000);
	_exit(5);
}
static void unprivileged(void) {
	if (!getuid() && setuid(1000)) _exit(1);
	CHECK(install(0, deny(SYS_getsid, ERRNO(1))) == -1 && errno == EACCES);
	CHECK(!prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) && !install(0, deny(SYS_getsid, ERRNO(1))));
}

#define IS(f, c) do { ws = in_child(f); if (!(c)) { printf("seccomp FAIL: %s ended with %#x\n", #f, ws); return 1; } } while (0)
int main(int argc, char **argv) {
	(void)argv;
	if (argc > 1) return syscall(SYS_getpriority, 0, 77) == -1 && errno == ENETDOWN && prctl(PR_GET_SECCOMP) == 2 ? 21 : 22;
	alarm(60);
	int ws;
	IS(unprivileged, ws == 0);  // first: PR_SET_NO_NEW_PRIVS is for ever
	// what libseccomp and sandboxes ask to find out what there is
	CHECK(prctl(PR_SET_SECCOMP, 2, NULL) == -1 && errno == EFAULT);
	CHECK(syscall(SYS_seccomp, 1, 1, NULL) == -1 && errno == EFAULT);
	CHECK(syscall(SYS_seccomp, 1, 0x8000, NULL) == -1 && errno == EINVAL);
	for (int i = 0; i < 5; i++) CHECK(!syscall(SYS_seccomp, 2, 0, &(uint32_t){(uint32_t[]){KILL_PROCESS, KILL, TRAP(0), ERRNO(0), ALLOW}[i]}));
	CHECK(syscall(SYS_seccomp, 2, 0, &(uint32_t){0x12340000}) == -1 && errno == EOPNOTSUPP);
	CHECK(!prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0));
	static const struct { struct insn f[4]; int n; } wrong[] = {
		{{{NR}}, 1},                                                // does not end in a return
		{{{LD, 0, 0, 2}, {RET, 0, 0, ALLOW}}, 2},                   // unaligned
		{{{LD, 0, 0, 64}, {RET, 0, 0, ALLOW}}, 2},                  // outside
		{{{NR}, {JEQ, 5, 0, 1}, {RET, 0, 0, ALLOW}}, 3},            // jumps out
		{{{JA, 0, 0, 0xffffffff}, {RET, 0, 0, ALLOW}}, 2},
		{{{LDM, 0, 0, 1}, {RET, 0, 0, ALLOW}}, 2},                  // reads what nothing wrote
		{{{ST, 0, 0, 16}, {RET, 0, 0, ALLOW}}, 2},
		{{{0x34, 0, 0, 0}, {RET, 0, 0, ALLOW}}, 2},                 // divides by 0
		{{{0x30, 0, 0, 0}, {RET, 0, 0, ALLOW}}, 2},                 // loads a byte
	};
	for (size_t i = 0; i < sizeof wrong / sizeof *wrong; i++) {
		struct prog p = {(unsigned short)wrong[i].n, (struct insn *)wrong[i].f};
		if (syscall(SYS_seccomp, 1, 0, &p) != -1 || errno != EINVAL) { printf("seccomp FAIL: program %zu, errno %d\n", i, errno); return 1; }
	}
	CHECK(install(0, (struct prog){0, NULL}) == -1 && errno == EINVAL);
	CHECK(prctl(PR_GET_SECCOMP) == 0);

	IS(errnos, ws == 0);
	IS(trap, ws == 0);
	IS(trap_blocked, WIFSIGNALED(ws) && WTERMSIG(ws) == SIGSYS);
	IS(killed, WIFSIGNALED(ws) && WTERMSIG(ws) == SIGSYS);
	IS(killed_process, WIFSIGNALED(ws) && WTERMSIG(ws) == SIGSYS);
	IS(strict_ok, WIFEXITED(ws) && WEXITSTATUS(ws) == 3);
	IS(strict_bad, WIFSIGNALED(ws) && WTERMSIG(ws) == SIGKILL);
	IS(threads, ws == 0);
	IS(thread_killed, WIFEXITED(ws) && WEXITSTATUS(ws) == 5);
	puts("seccomp ok");
	return 0;
}

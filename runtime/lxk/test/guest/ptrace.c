// ptrace as strace -f uses it (and no more: no breakpoints or single steps): TRACEME, SEIZE, ATTACH, syscall
// stops, registers, memory, signal-delivery and group stops, following fork / vfork / clone / exec / exit.
// Prints "ptrace ok".
#define _GNU_SOURCE
#include <elf.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/ptrace.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <unistd.h>

static volatile int at;
#define CHECK(c) do { at = __LINE__; if (!(c)) { printf("ptrace FAIL line %d: %s (errno %d, status %#x)\n", __LINE__, #c, errno, st); exit(1); } } while (0)
static int st;

struct info {  // struct ptrace_syscall_info (PTRACE_GET_SYSCALL_INFO 0x420e)
	uint8_t op, pad[3];
	uint32_t arch;
	uint64_t ip, sp;
	union { struct { uint64_t nr, args[6]; } entry; struct { int64_t rval; uint8_t is_error; } exit; };
};
#define GET_INFO(p, i) ptrace(0x420e, p, (void *)sizeof(i), &(i))

static long regs_io(int req, pid_t p, struct user_regs_struct *r) {
	struct iovec v = {r, sizeof *r};
	return ptrace(req, p, (void *)NT_PRSTATUS, &v);
}
#ifdef __aarch64__
#define SYSNO(r) ((r).regs[8])
#define ARG0(r) ((r).regs[0])
#define RET(r) ((r).regs[0])
static void set_nr(pid_t p, struct user_regs_struct *r, int nr) {
	struct iovec v = {&nr, sizeof nr};
	CHECK(!ptrace(PTRACE_SETREGSET, p, (void *)0x404 /* NT_ARM_SYSTEM_CALL */, &v));
}
#else
#define SYSNO(r) ((r).orig_rax)
#define ARG0(r) ((r).rdi)
#define RET(r) ((r).rax)
static void set_nr(pid_t p, struct user_regs_struct *r, int nr) {
	r->orig_rax = nr;
	CHECK(!regs_io(PTRACE_SETREGSET, p, r));
}
#endif

#define expect_stop(p, status) do { CHECK(waitpid(p, &st, __WALL) == (p)); CHECK(st == (status)); } while (0)
#define STOP(sig) (((sig) << 8) | 0x7f)
#define EVENT(sig, ev) (STOP(sig) | (ev) << 16)

static volatile int got_usr1;
static void on_usr1(int s) { got_usr1++; }

static const char secret[] = "a string in the tracee";
static void traceme(void) {
	pid_t k = fork();
	CHECK(k >= 0);
	if (!k) {
		if (ptrace(PTRACE_TRACEME, 0, 0, 0)) _exit(1);
		raise(SIGSTOP);
		signal(SIGUSR1, on_usr1);
		if (syscall(SYS_write, -5, secret, sizeof secret) != 1234) _exit(2);  // the tracer's answer
		if (syscall(SYS_getppid) != -1 || errno != ENOSYS) _exit(3);       // skipped by the tracer
		raise(SIGUSR1);  // suppressed
		if (got_usr1) _exit(4);
		raise(SIGUSR2);  // turned into SIGUSR1
		if (got_usr1 != 1) _exit(5);
		_exit(7);
	}
	expect_stop(k, STOP(SIGSTOP));
	CHECK(!ptrace(PTRACE_SETOPTIONS, k, 0, (void *)(long)(PTRACE_O_TRACESYSGOOD | PTRACE_O_EXITKILL)));
	int wrote = 0, skipped = 0;
	while (!skipped) {
		CHECK(!ptrace(PTRACE_SYSCALL, k, 0, 0));
		expect_stop(k, STOP(SIGTRAP | 0x80));
		struct info in;
		memset(&in, 0, sizeof in);
		CHECK(GET_INFO(k, in) > 0 && in.op == 1 && in.ip && in.sp);
		struct user_regs_struct r;
		CHECK(!regs_io(PTRACE_GETREGSET, k, &r) && (long)SYSNO(r) == (long)in.entry.nr);
		if (in.entry.nr == SYS_write && (int)in.entry.args[0] == -5) {
			CHECK(in.entry.args[2] == sizeof secret);
			char b[sizeof secret] = {0};
			struct iovec l = {b, sizeof b}, rem = {(void *)in.entry.args[1], sizeof b};
			CHECK(process_vm_readv(k, &l, 1, &rem, 1, 0) == sizeof b && !strcmp(b, secret));
			errno = 0;
			long w = ptrace(PTRACE_PEEKDATA, k, (void *)in.entry.args[1], 0);
			CHECK(!errno && !memcmp(&w, secret, sizeof w));
			CHECK(!ptrace(PTRACE_POKEDATA, k, (void *)in.entry.args[1], (void *)w));
			CHECK(ptrace(PTRACE_PEEKDATA, k, (void *)8, 0) == -1 && errno == EIO);
			wrote = 1;
		}
		int skip = in.entry.nr == SYS_getppid && wrote;
		if (skip) set_nr(k, &r, -1);
		CHECK(!ptrace(PTRACE_SYSCALL, k, 0, 0));
		expect_stop(k, STOP(SIGTRAP | 0x80));
		CHECK(GET_INFO(k, in) > 0 && in.op == 2);
		if (wrote == 1) {
			CHECK(in.exit.rval == -EBADF && in.exit.is_error);
			CHECK(!regs_io(PTRACE_GETREGSET, k, &r));
			RET(r) = 1234;
			CHECK(!regs_io(PTRACE_SETREGSET, k, &r));
			wrote = 2;
		}
		if (skip) { CHECK(in.exit.rval == -ENOSYS); skipped = 1; }
	}
	CHECK(!ptrace(PTRACE_CONT, k, 0, 0));
	expect_stop(k, STOP(SIGUSR1));
	siginfo_t si;
	CHECK(!ptrace(PTRACE_GETSIGINFO, k, 0, &si) && si.si_signo == SIGUSR1 && si.si_pid == k);
	CHECK(!ptrace(PTRACE_CONT, k, 0, 0));
	expect_stop(k, STOP(SIGUSR2));
	CHECK(!ptrace(PTRACE_CONT, k, 0, (void *)(long)SIGUSR1));
	CHECK(waitpid(k, &st, 0) == k && WIFEXITED(st) && WEXITSTATUS(st) == 7);
}

static void *thread_fn(void *x) { syscall(SYS_getpid); return NULL; }

// strace -f: seize, then follow everything until no tracee is left
static void follow(const char *self) {
	int go[2];
	CHECK(!pipe(go));
	pid_t k = fork();
	CHECK(k >= 0);
	if (!k) {
		char c;
		close(go[1]);
		if (read(go[0], &c, 1) != 1) _exit(1);
		signal(SIGUSR1, on_usr1), raise(SIGUSR1);  // sigreturn is entered and left as any other call
		pid_t f = fork();
		if (!f) _exit(11);
		int s;
		if (waitpid(f, &s, 0) != f || WEXITSTATUS(s) != 11) _exit(2);
		pid_t v = vfork();
		if (!v) { execl(self, self, "exit12", (char *)NULL); _exit(3); }
		if (waitpid(v, &s, 0) != v || WEXITSTATUS(s) != 12) _exit(4);
		pthread_t th;
		if (pthread_create(&th, NULL, thread_fn, NULL) || pthread_join(th, NULL)) _exit(5);
		_exit(13);
	}
	close(go[0]);
	long opts = PTRACE_O_TRACESYSGOOD | PTRACE_O_TRACEFORK | PTRACE_O_TRACEVFORK | PTRACE_O_TRACECLONE | PTRACE_O_TRACEEXEC | PTRACE_O_TRACEEXIT;
	CHECK(!ptrace(PTRACE_SEIZE, k, 0, (void *)opts));
	CHECK(write(go[1], "g", 1) == 1);
	close(go[1]);
	int forks = 0, vforks = 0, clones = 0, execs = 0, exits = 0, ev_exits = 0, entries = 0, news = 0, statuses = 0;
	for (;;) {
		pid_t p = waitpid(-1, &st, __WALL);
		if (p < 0) { CHECK(errno == ECHILD); break; }
		if (WIFEXITED(st)) { exits++; statuses += WEXITSTATUS(st); continue; }
		CHECK(WIFSTOPPED(st));
		int sig = WSTOPSIG(st), ev = st >> 16, deliver = 0;
		unsigned long msg = 0;
		if (ev == PTRACE_EVENT_FORK) forks++;
		if (ev == PTRACE_EVENT_VFORK) vforks++;
		if (ev == PTRACE_EVENT_CLONE) clones++;
		if (ev == PTRACE_EVENT_FORK || ev == PTRACE_EVENT_VFORK || ev == PTRACE_EVENT_CLONE)
			CHECK(!ptrace(PTRACE_GETEVENTMSG, p, 0, &msg) && msg > 0);
		if (ev == PTRACE_EVENT_EXEC) execs++;
		if (ev == PTRACE_EVENT_EXIT) { CHECK(!ptrace(PTRACE_GETEVENTMSG, p, 0, &msg) && !(msg & 0xff)); ev_exits++; }
		if (ev == PTRACE_EVENT_STOP) { CHECK(sig == SIGTRAP); news++; }
		if (!ev && sig == (SIGTRAP | 0x80)) {
			static unsigned char last[4096];  // by pid: entry and exit take turns
			struct info in;
			memset(&in, 0, sizeof in);
			CHECK(GET_INFO(p, in) > 0 && (in.op == 1 || in.op == 2) && in.op != last[p % 4096]);
			last[p % 4096] = in.op;
			entries++;
		} else if (!ev) { CHECK(sig == SIGCHLD || sig == SIGUSR1); deliver = sig; }
		CHECK(!ptrace(PTRACE_SYSCALL, p, 0, (void *)(long)deliver));
	}
	CHECK(forks == 1 && vforks == 1 && clones == 1 && execs == 1 && news == 3);
	CHECK(exits == 4 && ev_exits == 4 && statuses == 11 + 12 + 13 && entries > 10);
}

// attached to, looked at and let go again and again while it runs: it loses nothing and is always there to attach to
static void again(void) {
	pid_t k = fork();
	CHECK(k >= 0);
	if (!k) {
		volatile uint64_t n = 0;
		for (int i = 0; i < 4000; i++) { usleep(100); n += (uint64_t)syscall(SYS_getppid) == (uint64_t)getppid(); }
		_exit(n == 4000 ? 9 : 10);
	}
	for (int i = 0; i < 60; i++) {
		struct user_regs_struct r;
		if (i & 1) {
			CHECK(!ptrace(PTRACE_ATTACH, k, 0, 0));
			expect_stop(k, STOP(SIGSTOP));
		} else {
			CHECK(!ptrace(PTRACE_SEIZE, k, 0, 0) && !ptrace(PTRACE_INTERRUPT, k, 0, 0));
			expect_stop(k, EVENT(SIGTRAP, PTRACE_EVENT_STOP));
		}
		CHECK(!regs_io(PTRACE_GETREGSET, k, &r));
		CHECK(!ptrace(PTRACE_DETACH, k, 0, 0));
	}
	CHECK(waitpid(k, &st, 0) == k && WIFEXITED(st) && WEXITSTATUS(st) == 9);
}

// PTRACE_POKEDATA writes private memory the tracee may only read, not shared memory (process_vm_writev: neither)
static void poke(void) {
	long pg = sysconf(_SC_PAGESIZE);
	char *priv = mmap(NULL, (size_t)pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	char *shared = mmap(NULL, (size_t)pg, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	CHECK(priv != MAP_FAILED && shared != MAP_FAILED);
	strcpy(priv, "private"), strcpy(shared, "shared!");
	CHECK(!mprotect(priv, (size_t)pg, PROT_READ) && !mprotect(shared, (size_t)pg, PROT_READ));
	pid_t k = fork();
	CHECK(k >= 0);
	if (!k) {
		if (ptrace(PTRACE_TRACEME, 0, 0, 0)) _exit(1);
		raise(SIGSTOP);
		_exit(!strcmp(priv, "POKED.!") && !strcmp(shared, "shared!") ? 6 : 2);
	}
	expect_stop(k, STOP(SIGSTOP));
	long w;
	memcpy(&w, "POKED.!", 8);
	CHECK(!ptrace(PTRACE_POKEDATA, k, priv, (void *)w));
	CHECK(ptrace(PTRACE_POKEDATA, k, shared, (void *)w) == -1 && errno == EIO);
	struct iovec l = {&w, 8}, rem = {priv, 8};
	CHECK(process_vm_writev(k, &l, 1, &rem, 1, 0) == -1 && errno == EFAULT);
	CHECK(!strcmp(priv, "private"));
	CHECK(!ptrace(PTRACE_CONT, k, 0, 0) && waitpid(k, &st, 0) == k && WIFEXITED(st) && WEXITSTATUS(st) == 6);
}

static void attach(void) {
	int go[2];
	CHECK(!pipe(go));
	pid_t k = fork();
	CHECK(k >= 0);
	if (!k) {
		char c;
		close(go[1]);
		_exit(read(go[0], &c, 1) != 1);  // blocked here while attached to
	}
	close(go[0]);
	usleep(100000);
	CHECK(ptrace(PTRACE_PEEKDATA, k, &st, 0) == -1 && errno == ESRCH);
	CHECK(ptrace(PTRACE_ATTACH, getpid(), 0, 0) == -1 && errno == EPERM);
	CHECK(!ptrace(PTRACE_ATTACH, k, 0, 0));
	expect_stop(k, STOP(SIGSTOP));
	CHECK(ptrace(PTRACE_ATTACH, k, 0, 0) == -1 && errno == EPERM);
	CHECK(!ptrace(PTRACE_DETACH, k, 0, 0));
	// seized: interrupt, group stop, listen
	CHECK(!ptrace(PTRACE_SEIZE, k, 0, 0));
	CHECK(waitpid(k, &st, WNOHANG) == 0);
	CHECK(!ptrace(PTRACE_INTERRUPT, k, 0, 0));
	expect_stop(k, EVENT(SIGTRAP, PTRACE_EVENT_STOP));
	CHECK(!ptrace(PTRACE_CONT, k, 0, 0));
	kill(k, SIGSTOP);
	expect_stop(k, STOP(SIGSTOP));
	CHECK(!ptrace(PTRACE_CONT, k, 0, (void *)(long)SIGSTOP));
	expect_stop(k, EVENT(SIGSTOP, PTRACE_EVENT_STOP));
	CHECK(!ptrace(0x4208 /* PTRACE_LISTEN */, k, 0, 0));
	usleep(50000);
	CHECK(waitpid(k, &st, WNOHANG) == 0);
	kill(k, SIGCONT);
	expect_stop(k, EVENT(SIGTRAP, PTRACE_EVENT_STOP));
	CHECK(!ptrace(PTRACE_CONT, k, 0, 0));
	expect_stop(k, STOP(SIGCONT));
	CHECK(!ptrace(PTRACE_CONT, k, 0, 0));
	CHECK(write(go[1], "g", 1) == 1);
	CHECK(waitpid(k, &st, 0) == k && WIFEXITED(st) && !WEXITSTATUS(st));
	close(go[1]);
	// PTRACE_KILL, and SIGKILL through a stop
	k = fork();
	if (!k) for (;;) pause();
	CHECK(!ptrace(PTRACE_SEIZE, k, 0, 0) && !ptrace(PTRACE_INTERRUPT, k, 0, 0));
	expect_stop(k, EVENT(SIGTRAP, PTRACE_EVENT_STOP));
	kill(k, SIGKILL);
	CHECK(waitpid(k, &st, 0) == k && WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL);
	// a tracer that goes leaves its tracee running
	k = fork();
	if (!k) { usleep(400000); _exit(21); }
	pid_t tr = fork();
	if (!tr) {
		if (ptrace(PTRACE_ATTACH, k, 0, 0)) _exit(errno == EPERM ? 0 : 1);  // (Yama: not a descendant)
		int s;
		waitpid(k, &s, __WALL);
		_exit(0);
	}
	CHECK(waitpid(tr, &st, 0) == tr && !st);
	CHECK(waitpid(k, &st, 0) == k && WIFEXITED(st) && WEXITSTATUS(st) == 21);
}

static void late(int sig) {
	(void)sig;
	char b[60];
	int n = snprintf(b, sizeof b, "ptrace FAIL: hangs at line %d\n", at);
	(void)!write(1, b, (size_t)n);
	_exit(1);
}

int main(int argc, char **argv) {
	if (argc > 1) return 12;
	signal(SIGALRM, late), alarm(45);
	traceme();
	follow(argv[0]);
	attach();
	again();
	poke();
	printf("ptrace ok\n");
	return 0;
}

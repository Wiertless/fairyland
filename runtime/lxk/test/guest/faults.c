// Which signal and si_code a fault gives: a forbidden access (guard pages, write barriers of garbage collectors) is SIGSEGV
// with SEGV_ACCERR, SIGBUS is for what lies past the end of a mapped file. And a handler that has no stack to run on ends
// the process. Prints "faults ok".
#define _GNU_SOURCE
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

static sigjmp_buf fjb;
static volatile int fsig, fcode;
static void *volatile faddr;
static void h_fault(int s, siginfo_t *i, void *c) {
	(void)c;
	fsig = s, fcode = i->si_code, faddr = i->si_addr;
	siglongjmp(fjb, 1);
}
static int fault(char *p, int how, int sig, int code) {
	fsig = 0;
	if (!sigsetjmp(fjb, 1)) {
		if (how == 0) (void)*(volatile char *)p;
		else if (how == 1) *(volatile char *)p = 1;
		else ((void (*)(void))p)();
		printf("no fault, wanted signal %d code %d\n", sig, code);
		return 1;
	}
	if (fsig == sig && fcode == code && faddr == p) return 0;
	printf("how %d: signal %d code %d at %p, not %d %d at %p\n", how, fsig, fcode, faddr, sig, code, (void *)p);
	return 1;
}
static void none(int s) { (void)s; }
int main(void) {
	size_t pg = (size_t)sysconf(_SC_PAGESIZE);
	struct sigaction sa = {.sa_sigaction = h_fault, .sa_flags = SA_SIGINFO}, was[2];
	sigaction(SIGSEGV, &sa, &was[0]), sigaction(SIGBUS, &sa, &was[1]);
	char *m = mmap(NULL, 4 * pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0), n[] = "/tmp/faults.XXXXXX";
	m[0] = m[pg] = m[2 * pg] = 1;
	mprotect(m, pg, PROT_READ), mprotect(m + pg, pg, PROT_NONE);
	int f = mkstemp(n), bad = 0;
	unlink(n);
	if (write(f, n, 5) != 5) return 1;
	char *s = mmap(NULL, 2 * pg, PROT_READ | PROT_WRITE, MAP_SHARED, f, 0);
	munmap(m + 3 * pg, pg);
	bad |= fault(m + 5, 1, SIGSEGV, SEGV_ACCERR);  // read-only, touched and not
	bad |= fault(m + pg + 6, 0, SIGSEGV, SEGV_ACCERR) | fault(m + pg + 7, 1, SIGSEGV, SEGV_ACCERR);
	bad |= fault(m + 2 * pg, 2, SIGSEGV, SEGV_ACCERR);  // data is no code
	bad |= fault(m + 3 * pg + 8, 0, SIGSEGV, SEGV_MAPERR) | fault(m + 3 * pg + 8, 1, SIGSEGV, SEGV_MAPERR);
	bad |= s[4] != n[4] || s[5] || fault(s + pg + 9, 0, SIGBUS, BUS_ADRERR) | fault(s + pg + 9, 1, SIGBUS, BUS_ADRERR);  // past the file's end
	mprotect(m, pg, PROT_READ | PROT_WRITE);
	m[5] = 1;
	sigaction(SIGSEGV, &was[0], NULL), sigaction(SIGBUS, &was[1], NULL);
	// what it is without a handler, and a handler that has no stack to run on
	for (int how = 0; how < 2; how++) {
		int ws = 0;
		pid_t p = fork();
		if (!p) {
			signal(SIGSEGV, SIG_DFL), signal(SIGBUS, SIG_DFL);
			if (!how) { mprotect(m, pg, PROT_READ); *(volatile char *)m = 1; }
			stack_t ss = {.ss_sp = mmap(NULL, 1 << 16, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0), .ss_size = 1 << 16};
			struct sigaction on = {.sa_handler = none, .sa_flags = SA_ONSTACK};
			sigaltstack(&ss, NULL), sigaction(SIGUSR1, &on, NULL);
			raise(SIGUSR1);
			_exit(0);
		}
		waitpid(p, &ws, 0);
		if (!WIFSIGNALED(ws) || WTERMSIG(ws) != SIGSEGV) printf("child %d: status %#x\n", how, ws), bad = 1;
	}
	puts(bad ? "faults FAILED" : "faults ok");
	return bad;
}

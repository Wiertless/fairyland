// lxk vDSO: present, clocks sane through it, still working in a forked child (musl caches the vDSO pointer in
// guest memory, which the child inherits while lxk itself moves). Prints "vdso ok".
#include <errno.h>
#include <stdio.h>
#include <sys/auxv.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int check(const char *who) {
	struct timespec a, b, r;
	if (clock_gettime(CLOCK_MONOTONIC, &a) || clock_gettime(CLOCK_MONOTONIC, &b) ||
	    b.tv_sec * 1000000000LL + b.tv_nsec < a.tv_sec * 1000000000LL + a.tv_nsec) { printf("%s: monotonic\n", who); return 1; }
	if (clock_gettime(CLOCK_REALTIME, &r) || r.tv_sec < 1700000000) { printf("%s: realtime %lld\n", who, (long long)r.tv_sec); return 1; }
	if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &a) || clock_gettime(CLOCK_BOOTTIME, &a) ||
	    clock_gettime(CLOCK_MONOTONIC_COARSE, &a)) { printf("%s: other clocks\n", who); return 1; }
	if (clock_gettime(12345, &a) != -1 || errno != EINVAL) { printf("%s: bad clock not EINVAL\n", who); return 1; }
	return 0;
}

int main(void) {
	if (!getauxval(AT_SYSINFO_EHDR)) { puts("no AT_SYSINFO_EHDR"); return 1; }
	if (check("parent")) return 1;
	pid_t p = fork();
	if (p == 0) _exit(check("child"));
	int st;
	if (p < 0 || waitpid(p, &st, 0) != p || !WIFEXITED(st) || WEXITSTATUS(st)) { printf("child failed %#x\n", st); return 1; }
	puts("vdso ok");
	return 0;
}

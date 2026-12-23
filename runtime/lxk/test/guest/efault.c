// Bad addresses in syscalls: EFAULT, the process lives, and the call can be made again (nothing stays locked).
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static int fails;
#define EF(call) do { errno = 0; long r_ = (call); if (r_ != -1 || errno != EFAULT) { fails++; printf("%s: %ld errno %d\n", #call, r_, errno); } } while (0)
#define OK(call) do { long r_ = (call); if (r_ < 0) { fails++; printf("%s: %ld errno %d\n", #call, r_, errno); } } while (0)

int main(void) {
	long pg = sysconf(_SC_PAGESIZE);
	void *none = mmap(NULL, pg, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	char *ro = mmap(NULL, pg, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	void *bad[] = {none, (void *)-1, (void *)8};
	alarm(30);  // a lock left behind would hang
	for (int i = 0; i < 3; i++) {
		void *b = bad[i];
		struct stat st;
		struct sigaction sa = {.sa_handler = SIG_IGN};
		struct timespec ts = {0, 1000};
		uint64_t mask = 0;
		int p[2], ep = epoll_create1(0);
		OK(pipe(p));
		EF(syscall(SYS_openat, AT_FDCWD, b, O_RDONLY, 0));
		EF(syscall(SYS_newfstatat, AT_FDCWD, b, &st, 0));
		EF(syscall(SYS_newfstatat, AT_FDCWD, "/", b, 0));
		EF(syscall(SYS_faccessat, AT_FDCWD, b, R_OK));
		EF(syscall(SYS_pipe2, b, 0));
		EF(syscall(SYS_getcwd, b, 100));
		EF(syscall(SYS_uname, b));
		EF(syscall(SYS_nanosleep, b, NULL));
		EF(syscall(SYS_rt_sigaction, SIGUSR1, b, NULL, 8));
		EF(syscall(SYS_rt_sigprocmask, SIG_BLOCK, b, NULL, 8));
		EF(syscall(SYS_setitimer, ITIMER_REAL, b, NULL));
		EF(syscall(SYS_getitimer, ITIMER_REAL, b));
		EF(syscall(SYS_futex, b == (void *)-1 ? none : b, 0, 0, &ts, NULL, 0));
		EF(syscall(SYS_futex, b == (void *)-1 ? none : b, 128, 0, &ts, NULL, 0));
		EF(syscall(SYS_prlimit64, 0, RLIMIT_NOFILE, b, NULL));
		EF(syscall(SYS_execve, b, NULL, NULL));
		EF(syscall(SYS_socketpair, AF_UNIX, SOCK_STREAM, 0, b));
		EF(syscall(SYS_ppoll, b, 1, &ts, NULL, 0));
		OK(write(p[1], "x", 1));
		EF(read(p[0], b, 1));
		struct epoll_event ev = {.events = EPOLLIN};
		OK(epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &ev));
		sigset_t old, now;
		sigprocmask(SIG_SETMASK, NULL, &old);
		mask = 1ull << (SIGUSR2 - 1);
		EF(syscall(SYS_epoll_pwait, ep, b, 4, 0, &mask, 8));
		sigprocmask(SIG_SETMASK, NULL, &now);  // the temporary mask is gone again
		if (memcmp(&old, &now, 8)) fails++, printf("epoll_pwait left its mask\n");
		OK(epoll_wait(ep, &ev, 1, 0));
		OK(sigaction(SIGUSR1, &sa, NULL));
		OK(syscall(SYS_futex, &(int){1}, 129, 1, NULL, NULL, 0));
		OK(access("/", R_OK));
		close(p[0]), close(p[1]), close(ep);
	}
	EF(syscall(SYS_uname, ro));  // readable is not writable
	EF(syscall(SYS_clock_gettime, CLOCK_REALTIME, ro));
	puts(fails ? "efault FAILED" : "efault ok");
	return fails != 0;
}

// lxk guest test: smaller calls: faccessat2, preadv2/pwritev2 flags, getcpu, scheduler affinity and policies, ioprio,
// adjtimex reading, personality, process_vm_readv/writev on itself, unshare and setns, readahead, get_robust_list.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/timex.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <sys/resource.h>
#include <signal.h>
#include <sys/time.h>
#include <time.h>
#include <sys/timerfd.h>
#include <pthread.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s (errno %d)\n", __LINE__, #c, errno); exit(1); } } while (0)

struct attr { uint32_t size, policy; uint64_t flags; int32_t nice; uint32_t prio; uint64_t rt, dl, period; };

static void *sleeper(void *a) { *(pid_t *)a = (pid_t)syscall(SYS_gettid); pause(); return NULL; }
static void hup(int s) { (void)s; }
// Sleepers on a futex in shared memory: a wake says how many there were, and wakes each. Readers of a pipe all hear its end
static int sleepers(void) {
	enum { N = 5 };
	volatile uint32_t *m = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	for (int round = 0; round < 20; round++) {
		m[1] = 0;
		for (int i = 0; i < N; i++)
			if (!fork()) { __atomic_add_fetch(&m[1], 1, __ATOMIC_SEQ_CST); _exit(syscall(SYS_futex, &m[7], 0, 0, NULL, NULL, 0) != 0); }
		while (__atomic_load_n(&m[1], __ATOMIC_SEQ_CST) < N) usleep(100);
		long woken = 0;
		for (int t = 0; t < 2000 && woken < N; t++) woken += syscall(SYS_futex, &m[7], 1, INT32_MAX, NULL, NULL, 0), usleep(1000);
		if (woken != N) { printf("round %d: %ld woken\n", round, woken); return 1; }
		for (int ws, i = 0; i < N; i++) if (wait(&ws) < 0 || ws) return 1;
	}
	int p[2];
	if (pipe(p)) return 1;
	for (int i = 0; i < N; i++) if (!fork()) { char c; close(p[1]); _exit(read(p[0], &c, 1) != 0); }
	usleep(100000);
	close(p[0]), close(p[1]);
	for (int ws, i = 0; i < N; i++) if (wait(&ws) < 0 || ws) return 1;
	return 0;
}

int main(int argc, char **argv) {
	if (argc == 1 && argv[0] && !argv[0][0]) return 77;
	alarm(30);
	// faccessat2
	unlink("/tmp/sc"); unlink("/tmp/sc-ln");
	int fd = open("/tmp/sc", O_CREAT | O_RDWR, 0600);
	CHECK(fd >= 0 && symlink("/tmp/sc-none", "/tmp/sc-ln") == 0);
	CHECK(syscall(SYS_faccessat2, AT_FDCWD, "/tmp/sc-ln", F_OK, AT_SYMLINK_NOFOLLOW) == 0);
	CHECK(syscall(SYS_faccessat2, AT_FDCWD, "/tmp/sc-ln", F_OK, 0) == -1 && errno == ENOENT);
	CHECK(syscall(SYS_faccessat2, fd, "", R_OK, AT_EMPTY_PATH) == 0);
	CHECK(syscall(SYS_faccessat2, AT_FDCWD, "/tmp/sc", F_OK, AT_EACCESS) == 0);
	CHECK(syscall(SYS_faccessat2, AT_FDCWD, "/tmp/sc", F_OK, 0x4000) == -1 && errno == EINVAL);
	CHECK(syscall(SYS_faccessat2, AT_FDCWD, "/tmp/sc", 8, 0) == -1 && errno == EINVAL);
	// preadv2 / pwritev2
	char b[16] = {0};
	struct iovec iv = {"abc", 3}, ri = {b, sizeof b};
	CHECK(pwritev2(fd, &iv, 1, -1, 0) == 3 && lseek(fd, 0, SEEK_CUR) == 3);
	CHECK(pwritev2(fd, &iv, 1, 0, RWF_APPEND) == 3 && lseek(fd, 0, SEEK_CUR) == 3 && lseek(fd, 0, SEEK_END) == 6);
	CHECK(pwritev2(fd, &iv, 1, -1, RWF_APPEND) == 3 && lseek(fd, 0, SEEK_CUR) == 9);
	CHECK(!(fcntl(fd, F_GETFL) & O_APPEND));
	CHECK(pwritev2(fd, &iv, 1, 0, RWF_DSYNC | RWF_SYNC) == 3);
	long got9 = preadv2(fd, &ri, 1, 0, RWF_NOWAIT);
	if (got9 < 0 && errno == EOPNOTSUPP) got9 = preadv2(fd, &ri, 1, 0, 0);  // some filesystems lack NOWAIT
	CHECK(got9 == 9 && !memcmp(b, "abcabcabc", 9));
	CHECK(preadv2(fd, &ri, 1, 0, 0x8000) == -1 && errno == EOPNOTSUPP);
	int s[2];
	CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, s) == 0);
	CHECK(preadv2(s[0], &ri, 1, -1, RWF_NOWAIT) == -1 && errno == EAGAIN);
	CHECK(write(s[1], "z", 1) == 1 && preadv2(s[0], &ri, 1, -1, RWF_NOWAIT) == 1 && b[0] == 'z');
	CHECK(preadv2(s[0], &ri, 1, 0, 0) == -1 && errno == ESPIPE);
	// readahead
	CHECK(syscall(SYS_readahead, fd, 0, 4096) == 0);
	CHECK(syscall(SYS_readahead, s[0], 0, 4096) == -1 && errno == EINVAL);
	// epoll_pwait2
	int ep = epoll_create1(0);
	struct epoll_event e;
	struct timespec ts = {0, 1000000000}, z = {0, 1000000};
	CHECK(syscall(441, ep, &e, 1, &z, NULL, 8) == 0);
	CHECK(syscall(441, ep, &e, 1, &ts, NULL, 8) == -1 && errno == EINVAL);
	// statx
	struct statx sx;
	CHECK(syscall(SYS_statx, fd, "", AT_EMPTY_PATH, 0x7ff, &sx) == 0 && sx.stx_size == 9);
	CHECK(syscall(SYS_statx, AT_FDCWD, "/tmp/sc", 0x6000, 0x7ff, &sx) == -1 && errno == EINVAL);
	CHECK(syscall(SYS_statx, AT_FDCWD, "/tmp/sc", 0, 0x80000000u, &sx) == -1 && errno == EINVAL);
	// getcpu
	unsigned cpu = 999, node = 999;
	CHECK(syscall(SYS_getcpu, &cpu, &node, NULL) == 0 && cpu < 1024 && node == 0);
	// affinity: what is set is what is read, a child inherits it
	cpu_set_t all, one, got;
	CHECK(sched_getaffinity(0, sizeof all, &all) == 0 && CPU_COUNT(&all) >= 1);
	CPU_ZERO(&one);
	for (int c = 0; c < CPU_SETSIZE; c++) if (CPU_ISSET(c, &all)) { CPU_SET(c, &one); break; }
	CHECK(sched_setaffinity(0, sizeof one, &one) == 0);
	CHECK(sched_getaffinity(0, sizeof got, &got) == 0 && CPU_EQUAL(&one, &got));
	int pid = fork();
	if (!pid) _exit(sched_getaffinity(0, sizeof got, &got) || !CPU_EQUAL(&one, &got));
	int st;
	CHECK(waitpid(pid, &st, 0) == pid && st == 0);
	cpu_set_t none;
	CPU_ZERO(&none);
	CHECK(sched_setaffinity(0, sizeof none, &none) == -1 && errno == EINVAL);
	CHECK(sched_setaffinity(999999, sizeof all, &all) == -1 && errno == ESRCH);
	CHECK(sched_setaffinity(0, sizeof all, &all) == 0);
	// policies (raw: musl's wrappers answer ENOSYS)
	CHECK(syscall(SYS_sched_getscheduler, 0) == 0);
	CHECK(syscall(SYS_sched_get_priority_max, 1) == 99 && syscall(SYS_sched_get_priority_min, 1) == 1);
	CHECK(syscall(SYS_sched_get_priority_max, 0) == 0 && syscall(SYS_sched_get_priority_max, 77) == -1 && errno == EINVAL);
	int prio = 5;
	CHECK(syscall(SYS_sched_setscheduler, 0, 0, &prio) == -1 && errno == EINVAL);  // SCHED_OTHER has priority 0
	CHECK(syscall(SYS_sched_setscheduler, 0, 77, &prio) == -1 && errno == EINVAL);
	CHECK(syscall(SYS_sched_setparam, 0, &prio) == -1 && errno == EINVAL);
	prio = 0;
	CHECK(syscall(SYS_sched_setscheduler, 0, 3 /* SCHED_BATCH */, &prio) == 0 && syscall(SYS_sched_getscheduler, 0) == 3);
	struct attr a = {0};
	CHECK(syscall(SYS_sched_getattr, 0, &a, sizeof a, 0) == 0 && a.policy == 3 && a.size == 48);
	a = (struct attr){.size = 48, .policy = 0};
	CHECK(syscall(SYS_sched_setattr, 0, &a, 0) == 0 && syscall(SYS_sched_getscheduler, 0) == 0);
	CHECK(syscall(SYS_sched_getparam, 0, &prio) == 0 && prio == 0);
	CHECK(syscall(SYS_sched_getscheduler, 999999) == -1 && errno == ESRCH);
	// ioprio: best effort 4
	CHECK(syscall(SYS_ioprio_set, 1, 0, 2 << 13 | 4) == 0 && syscall(SYS_ioprio_get, 1, 0) == (2 << 13 | 4));
	CHECK(syscall(SYS_ioprio_set, 9, 0, 0) == -1 && errno == EINVAL);
	// adjtimex: reading
	struct timex tx = {0};
	int r = adjtimex(&tx);
	CHECK(r >= 0 && r <= 5 && tx.tick >= 9000 && tx.tick <= 11000 && tx.time.tv_sec > 1000000000);
	// personality
	long old = syscall(SYS_personality, 0xffffffffu);
	CHECK(old == 0);
	long set = syscall(SYS_personality, 0x40000);
	if (set != -1 || errno != ENOSYS) {  // containers filter it
		CHECK(set == 0 && syscall(SYS_personality, 0xffffffffu) == 0x40000);
		CHECK(syscall(SYS_personality, 0) == 0x40000);
	}
	// process_vm_readv / writev on itself
	char src[32] = "0123456789abcdef", dst[32] = {0};
	struct iovec l[2] = {{dst, 4}, {dst + 4, 12}}, rm = {src, 16};
	CHECK(process_vm_readv(getpid(), l, 2, &rm, 1, 0) == 16 && !memcmp(dst, src, 16));
	l[0] = (struct iovec){"XY", 2};
	CHECK(process_vm_writev(getpid(), l, 1, &rm, 1, 0) == 2 && src[0] == 'X' && src[2] == '2');
	rm.iov_base = (void *)8;
	l[0] = (struct iovec){dst, 4};
	CHECK(process_vm_readv(getpid(), l, 1, &rm, 1, 0) == -1 && errno == EFAULT);
	CHECK(process_vm_readv(999999, l, 1, &rm, 1, 0) == -1 && errno == ESRCH);
	CHECK(process_vm_readv(getpid(), l, 1, &rm, 1, 1) == -1 && errno == EINVAL);
	// unshare, setns
	CHECK(unshare(0) == 0 && unshare(CLONE_FILES | CLONE_FS) == 0);
	CHECK(unshare(0x1) == -1 && errno == EINVAL);
	CHECK(setns(999, 0) == -1 && errno == EBADF);
	CHECK(setns(fd, 0) == -1 && errno == EINVAL);
	// get_robust_list
	void *head = NULL;
	size_t len = 0;
	CHECK(syscall(SYS_get_robust_list, 0, &head, &len) == 0 && len == 24);
	// the nice value of another process (renice), seen in /proc
	pid_t kid = fork();
	if (!kid) { pause(); _exit(0); }
	char pst[64], line[512];
	int ni = 99, base = getpriority(PRIO_PROCESS, 0);
	CHECK(!setpriority(PRIO_PROCESS, (id_t)kid, 19) && getpriority(PRIO_PROCESS, (id_t)kid) == 19 && getpriority(PRIO_PROCESS, 0) == base);
	snprintf(pst, sizeof pst, "/proc/%d/stat", kid);
	FILE *f = fopen(pst, "r");
	CHECK(f && fgets(line, sizeof line, f) && sscanf(strrchr(line, ')'), ") %*c %*d %*d %*d %*d %*d %*d %*d %*d %*d %*d %*d %*d %*d %*d %*d %d", &ni) == 1 && ni == 19);
	fclose(f);
	struct rusage ru = {0};
	kill(kid, 9), wait4(kid, NULL, 0, &ru);
	CHECK(ru.ru_maxrss > 0 && !getrusage(RUSAGE_CHILDREN, &ru) && ru.ru_maxrss > 0);
	errno = 0;
	CHECK(getpriority(PRIO_PROCESS, (id_t)kid) == -1 && errno == ESRCH);
	CHECK(setpriority(PRIO_PROCESS, (id_t)kid, 3) == -1 && errno == ESRCH && setpriority(7, 0, 0) == -1 && errno == EINVAL);
	// mincore: only what was touched
	size_t pg = (size_t)sysconf(_SC_PAGESIZE);
	unsigned char in[4], *mem = mmap(NULL, 4 * pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	mem[pg] = 1;
	CHECK(!mincore(mem, 4 * pg, in) && !(in[0] & 1) && in[1] & 1 && !(in[2] & 1) && !(in[3] & 1));
	// memory a fork's child finds zeroed, and its child too
	memset(mem, 1, 4 * pg);
	CHECK(!madvise(mem + pg, pg, MADV_WIPEONFORK) && !madvise(mem + 2 * pg, 2 * pg, MADV_WIPEONFORK) && !madvise(mem + 3 * pg, pg, MADV_KEEPONFORK));
	int ws = 0;
	if (!(kid = fork())) {
		int bad = mem[0] != 1 || mem[pg] || mem[2 * pg] || mem[3 * pg] != 1;
		mem[pg] = 1;
		if (!fork()) _exit(mem[0] != 1 || mem[pg] || mem[3 * pg] != 1);
		wait(&ws);
		_exit(bad || ws);
	}
	waitpid(kid, &ws, 0);
	CHECK(!ws && mem[pg] == 1);
	char *shm = mmap(NULL, pg, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	CHECK(madvise(shm, pg, MADV_WIPEONFORK) == -1 && errno == EINVAL && madvise(shm, pg, MADV_FREE) == -1 && errno == EINVAL);
	shm[5] = 1;
	CHECK(!madvise(shm, pg, MADV_REMOVE) && !shm[5] && madvise(mem, pg, MADV_REMOVE) == -1 && errno == EINVAL);
	CHECK(mmap(NULL, pg, PROT_READ, MAP_SHARED_VALIDATE | MAP_ANONYMOUS | 1 << 10, -1, 0) == MAP_FAILED);
	// nothing is mapped at the end of the address space, and what is mapped then does not suffer
	char *last = mmap((void *)-pg, pg, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0), *next[3];
	CHECK(last == MAP_FAILED && (errno == ENOMEM || errno == EINVAL));
	for (int i = 0; i < 3; i++) {
		CHECK((next[i] = mmap(NULL, pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0)) != MAP_FAILED);
		memset(next[i], 1, pg);
	}
	struct iovec bad1 = {next, (size_t)-1}, good1 = {pst, 8};
	CHECK(syscall(SYS_process_vm_readv, getpid(), &good1, 1, &bad1, 1, 0) == -1 && errno == EINVAL);
	for (int i = 0; i < 3; i++) munmap(next[i], pg);
	// oom_score_adj keeps what is written, and children start with it
	const char *oom = "/proc/self/oom_score_adj";
	int adj = 0, was = 0, of = open(oom, O_WRONLY);
	CHECK((f = fopen(oom, "r")) && fscanf(f, "%d", &was) == 1 && !fclose(f));
	CHECK(of >= 0 && dprintf(of, "%d", was + 50) > 0 && write(of, "2000", 4) == -1 && errno == EINVAL && !close(of));
	if (!(kid = fork())) { f = fopen(oom, "r"); _exit(!(f && fscanf(f, "%d", &adj) == 1 && adj == was + 50)); }
	waitpid(kid, &ws, 0);
	CHECK(!ws && (f = fopen(oom, "w")) && fprintf(f, "%d", was + 20) > 0 && !fclose(f));
	CHECK((f = fopen(oom, "r")) && fscanf(f, "%d", &adj) == 1 && adj == was + 20 && !fclose(f));
	CHECK(!sleepers());
	// all 64 bits of tv_usec; no pieces to read or write; what a pipe's file system is
	int64_t tv[2] = {-1, -1};
	int pi[2];
	struct { long type; char rest[256]; } fs = {0};
	CHECK(!syscall(SYS_gettimeofday, tv, NULL) && tv[0] > 1700000000 && tv[1] >= 0 && tv[1] < 1000000);
	CHECK(!pipe(pi) && !readv(pi[0], NULL, 0) && !writev(pi[1], NULL, 0) && !syscall(SYS_fstatfs, pi[0], &fs) && fs.type == 0x50495045);
	CHECK(syscall(SYS_dup3, pi[0], 50, -1) == -1 && errno == EINVAL && timerfd_create(12345, 0) == -1 && errno == EINVAL);
	// splice looks at how both ends are open; a pidfd keeps O_NONBLOCK; O_TRUNC through /proc on a file without a name
	int sf = open("/proc/self/exe", O_RDONLY), pf = syscall(SYS_pidfd_open, getpid(), O_NONBLOCK), mf = memfd_create("t", 0);
	CHECK(splice(sf, NULL, pi[0], NULL, 1, 0) == -1 && errno == EBADF && splice(pi[1], NULL, sf, NULL, 1, 0) == -1 && errno == EBADF);
	CHECK(pf >= 0 && fcntl(pf, F_GETFL) & O_NONBLOCK);
	char mp[32];
	struct stat mst;
	snprintf(mp, sizeof mp, "/proc/self/fd/%d", mf);
	int mf2 = write(mf, "abc", 3) == 3 ? open(mp, O_RDWR | O_TRUNC) : -1;
	CHECK(mf2 >= 0 && !fstat(mf, &mst) && mst.st_size == 0);
	close(sf), close(pf), close(mf), close(mf2), close(pi[0]), close(pi[1]);
	// a signal for a thread's number is one for its process
	pthread_t th;
	volatile pid_t tid2 = 0;
	signal(SIGHUP, hup);
	CHECK(!pthread_create(&th, NULL, sleeper, (void *)&tid2));
	while (!tid2) usleep(100);
	CHECK(!kill(tid2, 0) && !kill(tid2, SIGHUP));
	siginfo_t si = {.si_code = SI_QUEUE, .si_signo = SIGHUP};
	CHECK(!syscall(SYS_rt_sigqueueinfo, tid2, SIGHUP, &si));
	pthread_cancel(th), pthread_join(th, NULL);
	// the name in a symlink's own descriptor
	unlink("/tmp/sc-ln");
	int sl = symlink("/tmp/sc-none", "/tmp/sc-ln") ? -1 : open("/tmp/sc-ln", O_PATH | O_NOFOLLOW);
	char nm[64] = "";
	CHECK(sl >= 0 && readlinkat(sl, "", nm, sizeof nm) == 12 && !strcmp(nm, "/tmp/sc-none") && !close(sl));
	// /dev/zero maps as zeros, shared and private; /dev/null does not
	int zf = open("/dev/zero", O_RDWR), nf = open("/dev/null", O_RDWR);
	for (int i = 0; i < 2; i++) {
		char *z = mmap(NULL, 2 * pg, PROT_READ | PROT_WRITE, i ? MAP_SHARED : MAP_PRIVATE, zf, 0);
		CHECK(z != MAP_FAILED && !z[0] && !z[pg]);
		if (!(kid = fork())) { z[pg] = 7; _exit(0); }
		waitpid(kid, &ws, 0);
		CHECK(z[pg] == (i ? 7 : 0) && !munmap(z, 2 * pg));
	}
	CHECK(mmap(NULL, pg, PROT_READ, MAP_PRIVATE, nf, 0) == MAP_FAILED && errno == ENODEV);
	int pp[2], rf = open("/", O_RDONLY);
	CHECK(!pipe(pp) && mmap(NULL, pg, PROT_READ, MAP_SHARED, pp[0], 0) == MAP_FAILED && (errno == ENODEV || errno == EACCES /* SELinux */));
	CHECK(mmap(NULL, pg, PROT_READ, MAP_SHARED, rf, 0) == MAP_FAILED && (errno == ENODEV || errno == EACCES));
	close(pp[0]), close(pp[1]), close(rf);
	// times that are none: EINVAL; those that never come do not wrap around
	struct itimerspec neg = {{0, 0}, {-1, 0}}, never = {{0, 0}, {INT64_MAX, 0}}, left;
	struct itimerval nv = {{0, 0}, {-1, 0}};
	timer_t tid;
	struct sigevent quiet = {.sigev_notify = SIGEV_NONE};
	CHECK(!timer_create(CLOCK_MONOTONIC, &quiet, &tid) && timer_settime(tid, 0, &neg, NULL) == -1 && errno == EINVAL);
	CHECK(!timer_settime(tid, 0, &never, NULL) && !timer_gettime(tid, &left) && left.it_value.tv_sec > 1000000000 && !timer_delete(tid));
	CHECK(syscall(SYS_setitimer, ITIMER_VIRTUAL, &nv, NULL) == -1 && errno == EINVAL);
	CHECK(syscall(SYS_clock_nanosleep, 9999, 0, &(struct timespec){0, 1}, NULL) == -1 && errno == EINVAL);
	CHECK(syscall(SYS_clock_nanosleep, CLOCK_MONOTONIC_RAW, 0, &(struct timespec){0, 1}, NULL) == -1 && errno == EOPNOTSUPP);
	// neither can be synced; a directory fd that is none
	struct stat sb;
	CHECK(fsync(nf) == -1 && errno == EINVAL && fdatasync(zf) == -1 && errno == EINVAL);
	CHECK(fstatat(nf, "x", &sb, 0) == -1 && errno == ENOTDIR && fstatat(777, "x", &sb, 0) == -1 && errno == EBADF);
	CHECK(syscall(SYS_newfstatat, AT_FDCWD, "/", &sb, 9999) == -1 && errno == EINVAL);
	close(zf), close(nf);
	// an exec without arguments has an empty argv[0]
	char *noarg[] = {NULL};
	if (!(kid = fork())) { execve("/proc/self/exe", noarg, noarg); _exit(9); }
	waitpid(kid, &ws, 0);
	CHECK(WIFEXITED(ws) && WEXITSTATUS(ws) == 77);
	unlink("/tmp/sc"); unlink("/tmp/sc-ln");
	puts("syscalls ok");
	return 0;
}

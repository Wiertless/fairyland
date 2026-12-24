// Bad addresses for every call that takes a lock, makes an fd or hands something out on the way: EFAULT, and then the same
// thing used as it should be: nothing stays locked (it would hang: alarm), no fd is left behind, framed messages stay whole.
// efault.c has the plain calls. (Raw system calls: libc looks into some of these itself.) Prints "badptr ok".
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <mqueue.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/msg.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/select.h>
#include <sys/sem.h>
#include <sys/shm.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

static int fails;
static void *b, *w;  // the bad address of this round; one that is bad to write to
static const char *round_;
#define FAILED(...) do { fails++; printf("%s, line %d: ", round_, __LINE__); printf(__VA_ARGS__); puts(""); } while (0)
#define EF(call) do { errno = 0; long r_ = (long)(call); if (r_ != -1 || errno != EFAULT) FAILED("%s: %ld errno %d", #call, r_, errno); } while (0)
#define OK(call) do { errno = 0; long r_ = (long)(call); if (r_ < 0) FAILED("%s: %ld errno %d", #call, r_, errno); } while (0)
#define IS(call, want) do { errno = 0; long r_ = (long)(call), w_ = (long)(want); if (r_ != w_) FAILED("%s: %ld errno %d, not %ld", #call, r_, errno, w_); } while (0)
#define SC syscall

static int lowest(void) { int f = dup(0); close(f); return f; }

static void events(void) {
	struct epoll_event ev = {.events = EPOLLIN, .data.u32 = 7}, out[2];
	struct itimerspec its = {{0, 0}, {0, 1000000}}, was;
	uint64_t v = 3;
	int e = eventfd(0, EFD_NONBLOCK), t = timerfd_create(CLOCK_MONOTONIC, 0), ep = epoll_create1(0);
	EF(SC(SYS_epoll_ctl, ep, EPOLL_CTL_ADD, e, b));
	EF(SC(SYS_write, e, b, 8));
	EF(SC(SYS_timerfd_settime, t, 0, b, NULL));
	EF(SC(SYS_timerfd_settime, t, 0, &its, w));
	EF(SC(SYS_timerfd_gettime, t, w));
	OK(epoll_ctl(ep, EPOLL_CTL_ADD, e, &ev)); OK(write(e, &v, 8));
	EF(SC(SYS_epoll_pwait, ep, w, 2, 100, NULL, 8));
	IS(epoll_wait(ep, out, 2, 100), 1); IS(out[0].data.u32, 7);
	EF(read(e, w, 8));
	OK(write(e, &v, 8)); OK(read(e, &v, 8)); IS(v >= 3, 1);
	OK(timerfd_settime(t, 0, &its, &was)); OK(read(t, &v, 8)); IS(v, 1);
	close(e), close(t), close(ep);

	sigset_t s, old;
	sigemptyset(&s), sigaddset(&s, SIGUSR1), sigaddset(&s, SIGRTMIN + 3);
	sigprocmask(SIG_BLOCK, &s, &old);
	EF(SC(SYS_signalfd4, -1, b, 8, 0));
	int sf = signalfd(-1, &s, SFD_NONBLOCK);
	struct signalfd_siginfo si;
	raise(SIGUSR1);
	EF(read(sf, w, sizeof si));
	raise(SIGUSR1);
	IS(read(sf, &si, sizeof si), sizeof si); IS(si.ssi_signo, SIGUSR1);
	EF(SC(SYS_rt_sigtimedwait, b, NULL, NULL, 8));
	EF(SC(SYS_rt_sigpending, w, 8));
	EF(SC(SYS_rt_sigqueueinfo, getpid(), SIGUSR1, b));
	EF(SC(SYS_rt_sigaction, SIGUSR2, NULL, w, 8)); EF(SC(SYS_sigaltstack, b, NULL)); EF(SC(SYS_sigaltstack, NULL, w));
	OK(sigqueue(getpid(), SIGRTMIN + 3, (union sigval){.sival_int = 5}));
	siginfo_t gi;
	IS(sigtimedwait(&s, &gi, &(struct timespec){1, 0}), SIGRTMIN + 3); IS(gi.si_value.sival_int, 5);
	sigprocmask(SIG_SETMASK, &old, NULL);
	close(sf);

	int i = inotify_init1(IN_NONBLOCK), wd;
	char dir[] = "/tmp/badptr.XXXXXX", f[64], buf[512];
	if (!mkdtemp(dir)) return;
	snprintf(f, sizeof f, "%s/f", dir);
	EF(SC(SYS_inotify_add_watch, i, b, IN_CREATE));
	OK(wd = inotify_add_watch(i, dir, IN_CREATE | IN_DELETE));
	close(open(f, O_CREAT | O_WRONLY, 0600));
	struct pollfd p = {i, POLLIN, 0};
	IS(poll(&p, 1, 3000), 1); EF(read(i, w, sizeof buf));
	unlink(f);
	IS(poll(&p, 1, 3000), 1); IS(read(i, buf, sizeof buf) > 0, 1); OK(inotify_rm_watch(i, wd));
	close(i), rmdir(dir);
}

static void timers(void) {
	struct sigevent sev = {.sigev_notify = SIGEV_NONE};
	struct itimerspec its = {{0, 0}, {100, 0}}, cur;
	int id = -1;
	EF(SC(SYS_timer_create, CLOCK_MONOTONIC, b, &id));
	for (int i = 0; i < 40; i++) EF(SC(SYS_timer_create, CLOCK_MONOTONIC, &sev, w));  // none of them stays
	OK(SC(SYS_timer_create, CLOCK_MONOTONIC, &sev, &id));
	EF(SC(SYS_timer_settime, id, 0, b, NULL)); EF(SC(SYS_timer_settime, id, 0, &its, w)); EF(SC(SYS_timer_gettime, id, w));
	OK(SC(SYS_timer_settime, id, 0, &its, NULL)); OK(SC(SYS_timer_gettime, id, &cur)); IS(cur.it_value.tv_sec >= 99, 1);
	OK(SC(SYS_timer_delete, id));
}

static void ipc(void) {
	struct { long type; char text[16]; } m = {1, "hello"}, got;
	int q = msgget(IPC_PRIVATE, 0600), s = semget(IPC_PRIVATE, 3, 0600), h = shmget(IPC_PRIVATE, 100, 0600);
	struct msqid_ds md;
	struct semid_ds sd;
	struct shmid_ds hd;
	unsigned short vals[3] = {1, 2, 3}, now[3] = {0};
	OK(q); OK(s); OK(h);
	EF(SC(SYS_msgsnd, q, b, 5, 0)); EF(SC(SYS_msgctl, q, IPC_STAT, w)); EF(SC(SYS_msgctl, q, IPC_SET, b));
	OK(msgsnd(q, &m, 6, 0)); EF(SC(SYS_msgrcv, q, w, 16, 0, IPC_NOWAIT));
	while (msgrcv(q, &got, 16, 0, IPC_NOWAIT) >= 0) {}
	m.type = 4;
	OK(msgsnd(q, &m, 6, 0)); IS(msgrcv(q, &got, 16, 0, 0), 6); IS(got.type == 4 && !strcmp(got.text, "hello"), 1);
	OK(msgctl(q, IPC_STAT, &md)); IS(md.msg_qnum, 0);
	EF(SC(SYS_semctl, s, 0, SETALL, b)); EF(SC(SYS_semctl, s, 0, IPC_STAT, w)); EF(SC(SYS_semctl, s, 0, GETALL, w));
	EF(SC(SYS_semop, s, b, 1)); EF(SC(SYS_semtimedop, s, &(struct sembuf){0, 1, 0}, 1, b));
	OK(semctl(s, 0, SETALL, vals)); OK(semop(s, &(struct sembuf){1, 5, 0}, 1)); OK(semctl(s, 0, GETALL, now)); IS(now[1], 7);
	OK(semctl(s, 0, IPC_STAT, &sd)); IS(sd.sem_nsems, 3);
	EF(SC(SYS_shmctl, h, IPC_STAT, w)); EF(SC(SYS_shmctl, h, IPC_SET, b)); OK(shmctl(h, IPC_STAT, &hd)); IS(hd.shm_segsz, 100);
	OK(msgctl(q, IPC_RMID, NULL)); OK(semctl(s, 0, IPC_RMID)); OK(shmctl(h, IPC_RMID, NULL));

	struct mq_attr at = {.mq_maxmsg = 4, .mq_msgsize = 64}, cur;
	char text[64];
	unsigned prio = 0;
	EF(SC(SYS_mq_open, b, O_RDWR | O_CREAT, 0600, &at)); EF(SC(SYS_mq_unlink, b));
	SC(SYS_mq_unlink, "badptr");
	int mq = (int)SC(SYS_mq_open, "badptr", O_RDWR | O_CREAT | O_NONBLOCK, 0600, &at);
	OK(mq);
	EF(SC(SYS_mq_timedsend, mq, b, 5, 1, NULL)); EF(SC(SYS_mq_getsetattr, mq, b, NULL)); EF(SC(SYS_mq_getsetattr, mq, NULL, w));
	EF(SC(SYS_mq_notify, mq, b));
	OK(SC(SYS_mq_timedsend, mq, "one", 4, 1, NULL)); EF(SC(SYS_mq_timedreceive, mq, w, 64, NULL, NULL));
	while (SC(SYS_mq_timedreceive, mq, text, 64, NULL, NULL) >= 0) {}
	OK(SC(SYS_mq_timedsend, mq, "two", 4, 9, NULL)); OK(SC(SYS_mq_getsetattr, mq, NULL, &cur)); IS(cur.mq_curmsgs, 1);
	IS(SC(SYS_mq_timedreceive, mq, text, 64, &prio, NULL), 4); IS(prio == 9 && !strcmp(text, "two"), 1);
	close(mq), SC(SYS_mq_unlink, "badptr");
}

static uint32_t fut;
static void *waker(void *a) { (void)a; usleep(20000); __atomic_store_n(&fut, 1, __ATOMIC_SEQ_CST); SC(SYS_futex, &fut, 1, 1, NULL, NULL, 0); return NULL; }
static void locks(void) {
	struct timespec ts = {0, 1000000};
	uint32_t *x = b == (void *)-1 ? (uint32_t *)-4 : b, other = 0;
	EF(SC(SYS_futex, x, 0, 0, &ts, NULL, 0)); EF(SC(SYS_futex, x, 128, 0, &ts, NULL, 0)); EF(SC(SYS_futex, x, 9, 0, NULL, NULL, 1));
	EF(SC(SYS_futex, &fut, 0, 0, b, NULL, 0));
	EF(SC(SYS_futex, x, 4 | 128, 1, 1, &other, 0));  // CMP_REQUEUE
	EF(SC(SYS_set_robust_list, NULL, 1) == -1 && errno == EINVAL ? (errno = EFAULT, -1) : 0);
	fut = 0;
	pthread_t t;
	OK(pthread_create(&t, NULL, waker, NULL) ? -1 : 0);
	while (!__atomic_load_n(&fut, __ATOMIC_SEQ_CST)) SC(SYS_futex, &fut, 0, 0, NULL, NULL, 0);
	pthread_join(t, NULL);

	char n[] = "/tmp/badptr.XXXXXX";
	int f = mkstemp(n);
	struct flock l = {.l_type = F_WRLCK, .l_len = 10};
	EF(SC(SYS_fcntl, f, F_SETLK, b)); EF(SC(SYS_fcntl, f, F_GETLK, b)); EF(SC(SYS_fcntl, f, F_OFD_SETLK, b));
	OK(fcntl(f, F_SETLK, &l));
	EF(SC(SYS_fcntl, f, F_GETLK, w));
	pid_t p = fork();
	int ws = 0;
	if (!p) { l.l_type = F_WRLCK; _exit(fcntl(f, F_SETLK, &l) != -1); }
	waitpid(p, &ws, 0);
	IS(ws, 0);
	l.l_type = F_UNLCK;
	OK(fcntl(f, F_SETLK, &l));
	// files: the calls that hand out names, attributes, positions
	EF(SC(SYS_fsetxattr, f, "user.x", b, 4, 0)); EF(SC(SYS_fsetxattr, f, b, "1", 1, 0));
	if (!fsetxattr(f, "user.x", "abc", 3, 0)) {
		char v[8] = "";
		EF(SC(SYS_fgetxattr, f, "user.x", w, 8)); EF(SC(SYS_flistxattr, f, w, 64));
		IS(fgetxattr(f, "user.x", v, 8), 3); IS(strcmp(v, "abc"), 0);
	}
	OK(pwrite(f, "0123456789", 10, 0));
	int d = open("/", O_RDONLY | O_DIRECTORY), g = open(n, O_RDWR);
	char buf[2048];
	EF(SC(SYS_getdents64, d, w, 2048)); IS(SC(SYS_getdents64, d, buf, sizeof buf) > 0, 1);
	EF(SC(SYS_sendfile, f, g, b, 4)); EF(SC(SYS_copy_file_range, g, b, f, NULL, 4, 0));
	EF(SC(SYS_preadv, g, b, 1, 0, 0)); EF(SC(SYS_pwritev, g, b, 1, 0, 0)); EF(SC(SYS_statx, AT_FDCWD, "/", 0, 0x7ff, w));
	EF(SC(SYS_pread64, g, w, 4, 0)); EF(SC(SYS_pwrite64, g, b, 4, 0)); EF(SC(SYS_fstatfs, g, w)); EF(SC(SYS_utimensat, AT_FDCWD, n, b, 0));
	OK(lseek(f, 0, SEEK_SET)); IS(read(f, buf, 10), 10); IS(memcmp(buf, "0123456789", 10), 0);
	close(d), close(g), close(f), unlink(n);
}

static void sockets(int type) {
	int sv[2], keep = lowest();
	for (int i = 0; i < 600; i++) EF(SC(SYS_socketpair, AF_UNIX, type, 0, w));  // host fds would run out
	for (int i = 0; i < 600; i++) EF(SC(SYS_pipe2, w, 0));
	IS(lowest(), keep);
	OK(socketpair(AF_UNIX, type, 0, sv));
	char a[32] = "first", got[64], ctl[CMSG_SPACE(sizeof(int))] = {0};
	struct iovec good = {a, 6}, half[2] = {{a, 6}, {b, 100}}, in = {got, sizeof got}, badin = {w, 64};
	struct msghdr m = {.msg_iov = half, .msg_iovlen = 2};
	EF(SC(SYS_sendmsg, sv[0], b, 0));
	if (type != SOCK_STREAM) EF(SC(SYS_sendmsg, sv[0], &m, 0));  // (a stream may send the good half)
	m.msg_iov = b, m.msg_iovlen = 1;
	EF(SC(SYS_sendmsg, sv[0], &m, 0));
	m.msg_iov = &good, m.msg_control = b, m.msg_controllen = sizeof ctl;
	EF(SC(SYS_sendmsg, sv[0], &m, 0));
	EF(send(sv[0], b, 10, 0));
	EF(SC(SYS_sendmmsg, sv[0], b, 1, 0));
	OK(send(sv[0], a, 6, 0));
	EF(recv(sv[1], w, 64, 0)); EF(SC(SYS_recvmsg, sv[1], b, MSG_DONTWAIT));
	m = (struct msghdr){.msg_iov = &badin, .msg_iovlen = 1};
	OK(send(sv[0], a, 6, 0));
	EF(SC(SYS_recvmsg, sv[1], &m, 0));
	while (recv(sv[1], got, sizeof got, MSG_DONTWAIT) > 0) {}
	// an fd that comes with a message, for which there is no room at the address given: whole messages after that, no fd kept
	m = (struct msghdr){.msg_iov = &good, .msg_iovlen = 1, .msg_control = ctl, .msg_controllen = sizeof ctl};
	*CMSG_FIRSTHDR(&m) = (struct cmsghdr){.cmsg_len = CMSG_LEN(sizeof(int)), .cmsg_level = SOL_SOCKET, .cmsg_type = SCM_RIGHTS};
	int zero = 0, f = -1, before = lowest();
	memcpy(CMSG_DATA(CMSG_FIRSTHDR(&m)), &zero, sizeof zero);
	OK(sendmsg(sv[0], &m, 0));
	struct msghdr r = {.msg_iov = &in, .msg_iovlen = 1, .msg_control = w, .msg_controllen = sizeof ctl};
	SC(SYS_recvmsg, sv[1], &r, 0);  // Linux: 6, with the fd lost
	IS(lowest(), before);
	while (recv(sv[1], got, sizeof got, MSG_DONTWAIT) > 0) {}
	OK(sendmsg(sv[0], &m, 0));
	r = (struct msghdr){.msg_iov = &in, .msg_iovlen = 1, .msg_control = ctl, .msg_controllen = sizeof ctl};
	IS(recvmsg(sv[1], &r, 0), 6); IS(memcmp(got, a, 6), 0);
	if (CMSG_FIRSTHDR(&r)) memcpy(&f, CMSG_DATA(CMSG_FIRSTHDR(&r)), sizeof f);
	IS(f, before);
	close(f);
	for (int i = 0; i < 3; i++) { a[0] = (char)('a' + i); OK(send(sv[i & 1], a, 6, 0)); IS(recv(sv[!(i & 1)], got, 64, 0), 6); IS(got[0], 'a' + i); }
	socklen_t l = 4;
	int v;
	EF(SC(SYS_getsockname, sv[0], got, w)); EF(SC(SYS_getsockopt, sv[0], SOL_SOCKET, SO_TYPE, w, &l)); EF(SC(SYS_getsockopt, sv[0], SOL_SOCKET, SO_TYPE, &v, w));
	EF(SC(SYS_setsockopt, sv[0], SOL_SOCKET, SO_SNDBUF, b, 4));
	OK(getsockopt(sv[0], SOL_SOCKET, SO_TYPE, &v, &l)); IS(v, type);
	close(sv[0]), close(sv[1]);
	if (type == SOCK_DGRAM) { IS(lowest(), keep); return; }
	// accept: the connection is lost, the next one is not
	struct sockaddr_un u = {.sun_family = AF_UNIX, .sun_path = "/tmp/badptr.sock"}, peer;
	int s = socket(AF_UNIX, type, 0), c = socket(AF_UNIX, type, 0), c2 = socket(AF_UNIX, type, 0), n;
	unlink(u.sun_path);
	EF(SC(SYS_bind, s, b, sizeof u)); OK(bind(s, (struct sockaddr *)&u, sizeof u)); OK(listen(s, 4));
	EF(SC(SYS_connect, c, b, sizeof u)); OK(connect(c, (struct sockaddr *)&u, sizeof u)); OK(connect(c2, (struct sockaddr *)&u, sizeof u));
	before = lowest();
	EF(SC(SYS_accept4, s, &peer, w, 0));
	IS(lowest(), before);
	l = sizeof peer;
	OK(n = accept(s, (struct sockaddr *)&peer, &l)); OK(send(c2, a, 6, 0)); IS(recv(n, got, 64, 0), 6);
	close(n), close(s), close(c), close(c2), unlink(u.sun_path);
	IS(lowest(), keep);
}

static void ttys(void) {
	int m = posix_openpt(O_RDWR | O_NOCTTY), n, s;
	struct termios t;
	struct winsize z = {.ws_row = 33, .ws_col = 77}, z2;
	char buf[64];
	OK(m);
	EF(SC(SYS_ioctl, m, TIOCGPTN, w)); EF(SC(SYS_ioctl, m, TIOCSPTLCK, b));
	OK(ioctl(m, TIOCSPTLCK, &(int){0})); OK(ioctl(m, TIOCGPTN, &n));
	snprintf(buf, sizeof buf, "/dev/pts/%d", n);
	OK(s = open(buf, O_RDWR | O_NOCTTY));
	EF(SC(SYS_ioctl, s, TCGETS, w)); EF(SC(SYS_ioctl, s, TCSETS, b)); EF(SC(SYS_ioctl, s, TIOCGWINSZ, w)); EF(SC(SYS_ioctl, m, TIOCSWINSZ, b));
	EF(SC(SYS_ioctl, s, FIONREAD, w)); EF(write(m, b, 4)); EF(write(s, b, 4));
	OK(write(m, "lost\n", 5)); EF(read(s, w, 16));
	for (struct pollfd p = {s, POLLIN, 0}; poll(&p, 1, 50) > 0 && read(s, buf, 64) > 0;) {}
	OK(tcgetattr(s, &t));
	t.c_lflag &= ~(tcflag_t)ECHO;
	OK(tcsetattr(s, TCSAFLUSH, &t)); OK(ioctl(m, TIOCSWINSZ, &z)); OK(ioctl(s, TIOCGWINSZ, &z2)); IS(z2.ws_col, 77);
	OK(write(m, "line\n", 5)); IS(read(s, buf, 64), 5); IS(memcmp(buf, "line\n", 5), 0);
	close(s), close(m);
}

static void processes(void) {
	int ws = 0, keep = lowest(), p[2];
	pid_t k = fork();
	if (!k) _exit(3);
	EF(SC(SYS_wait4, k, w, 0, NULL)); IS(waitpid(k, NULL, 0) == -1 && errno == ECHILD, 1);  // it was reaped
	if (!(k = fork())) _exit(4);
	IS(waitpid(k, &ws, 0), k); IS(WEXITSTATUS(ws), 4);
	for (int i = 0; i < 3; i++) EF(SC(SYS_clone, 0x1000 | SIGCHLD, 0, w, 0, 0));  // CLONE_PIDFD
	IS(waitpid(-1, NULL, WNOHANG) == -1 && errno == ECHILD, 1); IS(lowest(), keep);
	k = (pid_t)SC(SYS_clone, 0x100000 | SIGCHLD, 0, w, 0, 0);  // CLONE_PARENT_SETTID: Linux does not mind
	if (!k) _exit(5);
	IS(waitpid(k, &ws, 0), k); IS(WEXITSTATUS(ws), 5);
	EF(SC(SYS_clone3, b, 88));
	char *none[] = {b, NULL}, *some[] = {"true", NULL};
	EF(execve("/bin/true", none, some)); EF(execve("/bin/true", some, none)); EF(execve("/bin/true", b, some));
	if (!(k = fork())) { execv("/bin/true", some); _exit(9); }
	IS(waitpid(k, &ws, 0), k); IS(ws, 0);
	EF(prctl(PR_SET_NAME, b)); EF(prctl(PR_GET_NAME, w)); EF(prctl(PR_SET_PDEATHSIG, 0) ? 0 : prctl(PR_GET_PDEATHSIG, w));
	EF(prctl(PR_SET_SECCOMP, 2, b));
	cpu_set_t c;
	EF(SC(SYS_sched_getaffinity, 0, sizeof c, w)); EF(SC(SYS_sched_setaffinity, 0, sizeof c, b)); OK(sched_getaffinity(0, sizeof c, &c)); OK(sched_setaffinity(0, sizeof c, &c));
	struct rlimit rl;
	EF(SC(SYS_prlimit64, 0, RLIMIT_CORE, NULL, w)); EF(SC(SYS_prlimit64, 0, RLIMIT_CORE, b, NULL)); OK(getrlimit(RLIMIT_CORE, &rl)); OK(setrlimit(RLIMIT_CORE, &rl));
	uint32_t hdr[2] = {0x20080522, 0};
	EF(SC(SYS_capget, b, NULL)); EF(SC(SYS_capget, hdr, w)); EF(SC(SYS_capset, hdr, b));
	EF(SC(SYS_getresuid, w, w, w)); if (getgroups(0, NULL) > 0) EF(SC(SYS_getgroups, 64, w));
	EF(SC(SYS_getrusage, RUSAGE_SELF, w)); EF(SC(SYS_times, w)); EF(SC(SYS_sysinfo, w)); EF(SC(SYS_getrandom, w, 4, 0));
	// pipes, select, splice
	OK(pipe(p));
	EF(write(p[1], b, 100)); OK(write(p[1], "abc", 3)); EF(read(p[0], w, 3));
	fcntl(p[0], F_SETFL, O_NONBLOCK);
	char buf[8];
	while (read(p[0], buf, 8) > 0) {}
	EF(SC(SYS_pselect6, 4, b, NULL, NULL, NULL, NULL)); EF(SC(SYS_ppoll, b, 1, NULL, NULL, 0)); EF(SC(SYS_vmsplice, p[1], b, 1, 0));
	OK(write(p[1], "xyz", 3)); IS(read(p[0], buf, 8), 3); IS(memcmp(buf, "xyz", 3), 0);
	close(p[0]), close(p[1]);
	IS(lowest(), keep);
}

int main(void) {
	size_t pg = (size_t)sysconf(_SC_PAGESIZE);
	void *none = mmap(NULL, 4 * pg, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0), *ro = mmap(NULL, 4 * pg, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	void *bad[][2] = {{none, none}, {(void *)8, (void *)8}, {(void *)-1, (void *)-1}, {none, ro}};
	static const char *const names[] = {"PROT_NONE", "unmapped", "-1", "read-only"};
	setvbuf(stdout, NULL, _IOLBF, 0);
	for (int i = 0; i < 4; i++) {
		round_ = names[i], b = bad[i][0], w = bad[i][1];
		alarm(60);
		events(), timers(), ipc(), locks();
		sockets(SOCK_STREAM), sockets(SOCK_SEQPACKET), sockets(SOCK_DGRAM);
		ttys(), processes();
	}
	puts(fails ? "badptr FAILED" : "badptr ok");
	return fails != 0;
}

// Kernel server: process-wide state that spans guest processes. It lives in the root process (the one that called
// lxk_run: the iOS app, lxkrun on macOS); the host processes that run every other guest process are its clients ("host
// processes" below). The server owns guest pids (virtual: a vfork child needs its pid before its process exists), the
// process tree (exit statuses, zombies, wait4, reparenting; pid 1 is a pseudo process kept here),
// process groups and sessions, kill across processes, and the tty (termios, window size, foreground group): ^C,
// ^D and SIGWINCH go to the foreground process group wherever its processes run.
#include "lxk.h"
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <mach/mach_time.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <stdio.h>
#include <time.h>

int lx_pid;                 // this guest process's pid
static int is_server, kfd = -1;

enum { K_REPLY = 1, K_SIGNAL, K_ALLOC, K_HELLO, K_SETPGID, K_GETPGID, K_SETSID, K_GETSID,
       K_KILL, K_TTY, K_EXIT, K_SOCKOP, K_PTY, K_DRM, K_INPUT, K_DRMSIZE, K_PEERPID,
       K_SETINFO, K_PROCINFO, K_PROCDBG, K_SETCRED, K_GETCRED, K_REGSOCK, K_SOCKPID,
       K_MOUNT, K_UMOUNT, K_MNTINFO, K_CG, K_PIDFD, K_UEVENT, K_SYSV, K_EVENTS, K_SETGROUPS, K_WAIT, K_REAP,
       K_DIE, K_PRCTL, K_STOPPED, K_TTYCHK, K_UTS, K_NLKICK, K_PLK, K_RLIMIT, K_RLIMITS, K_RLSET, K_PTRACE, K_PTON, K_PTOFF, K_PTINTR, K_SND, K_NICE, K_OOM,
       K_REPLYSOCK, K_GOTSOCK, K_HOLD, K_UNHOLD,  // sockets on their way, below
       K_PTYGONE, K_PLACE,
       K_SPAWN, K_FDS, K_HOST, K_EXITED, K_IDLE, K_NOFIT, K_GONE,  // host processes, below
       K_CHLD, K_PPID, K_ROMNT, K_NICED, K_WELCOME, K_JOB, K_QUIT };  // the last seven, like K_SIGNAL, go from the server to a process
struct kmsg { uint32_t type, id; int64_t a, b, c; uint8_t d[256]; };  // d: tty ioctl data, a sockaddr

#define KFDS 128            // descriptors in one message (Darwin takes about 250)
#define KBIG (64 << 10)     // what may follow a message
#define KQUEUE (256 << 10)  // room of a connection (the host's own is 4 to 8 KiB)
union kfds { struct cmsghdr h; char buf[CMSG_SPACE(sizeof(int) * KFDS)]; };

static void put_fds(struct msghdr *msg, union kfds *u, const int *fds, int n) {
	if (!n) return;
	msg->msg_control = u->buf;
	msg->msg_controllen = (socklen_t)CMSG_SPACE(sizeof(int) * (size_t)n);
	struct cmsghdr *cm = CMSG_FIRSTHDR(msg);
	cm->cmsg_level = SOL_SOCKET; cm->cmsg_type = SCM_RIGHTS; cm->cmsg_len = (socklen_t)CMSG_LEN(sizeof(int) * (size_t)n);
	memcpy(CMSG_DATA(cm), fds, sizeof(int) * (size_t)n);
}

// A datagram: m, then len bytes of more, with nfd descriptors. A queue that is full is looked at again every 0.1 ms.
static int ksend(int s, const struct kmsg *m, const int *fds, int nfd, const void *more, size_t len) {
	struct iovec iov[2] = {{(void *)m, sizeof *m}, {(void *)more, len}};
	union kfds u;
	struct msghdr msg = {.msg_iov = iov, .msg_iovlen = len ? 2 : 1};
	put_fds(&msg, &u, fds, nfd);
	ssize_t k;
	int tries = 1000;
	do k = sendmsg(s, &msg, 0); while (k < 0 && (errno == EINTR || (errno == ENOBUFS && tries-- > 0 && !usleep(100))));
	return k == (ssize_t)(sizeof *m + len) ? 0 : -1;
}

// The next message: a datagram, which may have up to KBIG bytes of `more` (*len: how many), or the next of a stream.
// fds: room for KFDS. -> 0, or -1: the other end is gone
static int krecv(int s, struct kmsg *m, int *fds, int *nfd, void *more, size_t *len) {
	struct iovec iov[2] = {{m, sizeof *m}, {more, KBIG}};
	union kfds u;
	struct msghdr msg = {.msg_iov = iov, .msg_iovlen = more ? 2 : 1, .msg_control = u.buf, .msg_controllen = sizeof u.buf};
	ssize_t k;
	*nfd = 0;
	do k = recvmsg(s, &msg, more ? 0 : MSG_WAITALL); while (k < 0 && errno == EINTR);
	if (k < (ssize_t)sizeof *m) return -1;
	if (more) *len = (size_t)k - sizeof *m;
	struct cmsghdr *cm = msg.msg_controllen ? CMSG_FIRSTHDR(&msg) : NULL;
	if (cm && cm->cmsg_type == SCM_RIGHTS) {
		*nfd = (int)((cm->cmsg_len - CMSG_LEN(0)) / sizeof(int));
		memcpy(fds, CMSG_DATA(cm), sizeof(int) * (size_t)*nfd);
		for (int i = 0; i < *nfd; i++) fcntl(fds[i], F_SETFD, FD_CLOEXEC);
	}
	return 0;
}

// ---- sockets on their way ----
// A socket must stay open in some process while it travels in an SCM_RIGHTS message. XNU's collector of lost sockets
// (uipc_usrreq.c unp_gc) runs when any process closes a unix socket while any fd travels, and shuts down the receiving
// side of each travelling socket that no process has open: it looks for the messages only in sockets that travel
// themselves. The receiver then gets a socket at end of file (a new process lost its kernel connection, an eventfd or
// a tty was dead from the start, a TCP connection was reset).
// So the server closes the socket of a reply only once the client says it has it (K_REPLYSOCK, K_GOTSOCK), the
// descriptors of a new process once that runs (struct job), and keeps
// a copy of each socket a guest sends to another process (lk_hold) until the receiver has it (lk_unhold), or for
// HOLD_NS where that never comes (a message nobody reads): a copy also keeps the other end from seeing its close.
#define HOLD_NS 10000000000ull
static struct sockhold { uint64_t so, t; int fd; } *holds;
static int nholds, capholds;
static pthread_mutex_t hl = PTHREAD_MUTEX_INITIALIZER;

static void unhold_sock(uint64_t so) {  // one copy of so goes, and all that are too old (0: only those)
	uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
	pthread_mutex_lock(&hl);
	for (int i = 0; i < nholds;) {
		if (holds[i].so != so && now - holds[i].t < HOLD_NS) { i++; continue; }
		if (holds[i].so == so) so = 0;
		close(holds[i].fd);
		holds[i] = holds[--nholds];
	}
	pthread_mutex_unlock(&hl);
}

static long hold_sock(int fd, uint64_t so) {
	int d = fd < 0 ? -1 : fcntl(fd, F_DUPFD_CLOEXEC, 3);
	if (d < 0) return -9;
	pthread_mutex_lock(&hl);
	if (nholds == capholds) {
		struct sockhold *n = realloc(holds, (size_t)(capholds + 64) * sizeof *n);
		if (!n) { pthread_mutex_unlock(&hl); close(d); return -12; }
		holds = n, capholds += 64;
	}
	holds[nholds++] = (struct sockhold){so, clock_gettime_nsec_np(CLOCK_UPTIME_RAW), d};
	pthread_mutex_unlock(&hl);
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)HOLD_NS + 100000000), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{ unhold_sock(0); lx_tty_slaves_check(); });
	return 0;
}

// ---- server ----
// conn: its host process (hosts[]); -1 = the root process itself, -2 = it is starting (signals wait in q until its
// hello), -3 = gone (a zombie, pid 1)
// hpid: host process (HELLO / root), 0 unknown. comm/str/len: what /proc shows (lk_setinfo), inherited at fork
struct ksig { int sig; struct lk_sinfo si; };
struct kproc { int pid, ppid, pgid, sid, conn, hpid, cg_id; struct ksig *q; int nq; uint64_t start_ns; char comm[16]; char *str[4]; uint32_t len[4];
               uint32_t u[4], g[4];  // credentials others see (kill, SO_PEERCRED, /proc/N/status): as lx_cred
               int ngroups; uint32_t groups[LX_NGROUPS_SHOWN];
               struct lx_rlim rl[LX_RLIM_N];
               int pidfd[2];   // lx_pidfd_pair, made at the first pidfd_open (pidfd[1] 0: none, -1: closed, it exited)
               uint8_t zombie, dying, vfork, execed, subreaper, pdeathsig;  // vfork: runs on its parent's process until exec
               uint8_t stopped;  // the stop signal it is stopped by, 0: running
               uint8_t stop_report, cont_report;  // for the parent's wait (WUNTRACED, WCONTINUED)
               uint32_t contgen;  // SIGCONTs sent to it (a stop report older than the last is stale)
               int8_t nice;
               int16_t oom, oom_min;  // oom_score_adj, and the lowest anyone may set it to
               uint8_t xsig;     // signal its parent gets at its exit (SIGCHLD but for some clones)
               int ws;           // zombie: Linux wait status
               uint64_t cpu[3];  // zombie: its lx_cpu_total
               uint64_t used[2]; };  // CPU time of its host process before it, ns
static struct kproc *procs;
static char uts[2][65];         // host and domain name, the guest's own (under sl)
static struct kproc init_proc;  // pid 1: not in procs[], so nothing that walks processes counts or signals it
static int wkq = -1;            // kqueue that sees host processes end
static int nprocs, capprocs, next_pid = 100;
static struct { int tid, pid; } tids[4096];  // thread ids handed out, newest last (ring)
static unsigned ntids;
static pthread_mutex_t sl = PTHREAD_MUTEX_INITIALIZER;

static struct kproc *find(int pid) {
	if (pid == 1) return &init_proc;
	for (int i = 0; i < nprocs; i++) if (procs[i].pid == pid) return &procs[i];
	return NULL;
}

static uint64_t mono_ns(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);  // the clock of /proc/uptime
	return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

static void kfree(struct kproc *p) {
	for (int i = 0; i < 4; i++) free(p->str[i]);
	if (p->pidfd[1] > 0) close(p->pidfd[1]);  // every pidfd of it becomes readable
	if (p->pidfd[1]) close(p->pidfd[0]);
	free(p->q);
}

// Signals for a process that cannot take them yet, in the order sent; a standard one once. 1024 at most.
static void hold(struct kproc *p, int sig, const struct lk_sinfo *si) {
	for (int i = 0; sig < 32 && i < p->nq; i++) if (p->q[i].sig == sig) return;
	if (p->nq >= 1024) return;
	struct ksig *q = realloc(p->q, sizeof *q * (size_t)(p->nq + 1));
	if (!q) return;
	p->q = q;
	q[p->nq++] = (struct ksig){sig, *si};
}

static void reap(struct kproc *p) {  // forget it (moves the last record into its place)
	kfree(p);
	*p = procs[--nprocs];
}

// kind: 0 a process (fork), 1 a thread id only, 2 a vfork child
static int srv_alloc(int ppid, int kind, int conn, int sibling) {
	pthread_mutex_lock(&sl);
	struct kproc *up = kind == 1 || ppid == 1 ? NULL : find(ppid);
	if (up && up->u[0] && up->rl[6].cur < 32768) {  // RLIMIT_NPROC, once lowered. shortcut: threads are not counted
		uint64_t n = 0;
		for (int i = 0; i < nprocs; i++) n += procs[i].u[0] == up->u[0];
		if (n >= up->rl[6].cur) { pthread_mutex_unlock(&sl); return -11; }
	}
	int pid = next_pid++, cg_id = 0;
	if (kind == 1) tids[ntids % 4096].tid = pid, tids[ntids % 4096].pid = ppid, ntids++;
	if (kind != 1) {
		if (nprocs == capprocs) {
			capprocs = capprocs ? capprocs * 2 : 64;
			procs = realloc(procs, sizeof *procs * (size_t)capprocs);
		}
		// ppid 1: the root process, a session of its own (nothing forks from pid 1)
		struct kproc *p = ppid == 1 ? NULL : find(ppid),
		             n = {.pid = pid, .ppid = sibling && p ? p->ppid : ppid, .pgid = p ? p->pgid : pid, .sid = p ? p->sid : pid, .conn = conn,
		                  .hpid = conn == -1 ? getpid() : 0, .cg_id = p ? p->cg_id : 0, .start_ns = mono_ns(),
		                  .vfork = kind == 2, .xsig = 17};
		cg_id = n.cg_id;
		lx_rlimit_defaults(n.rl);
		if (p) {
			memcpy(n.rl, p->rl, sizeof n.rl);  // fork: the child shows the parent's name, exe, cwd, cmdline, environ until it changes them
			memcpy(n.comm, p->comm, sizeof n.comm);
			n.nice = p->nice;
			n.oom = p->oom, n.oom_min = p->oom_min;
			memcpy(n.u, p->u, sizeof n.u);
			memcpy(n.g, p->g, sizeof n.g);
			n.ngroups = p->ngroups;
			memcpy(n.groups, p->groups, sizeof n.groups);
			for (int i = 0; i < 4; i++)
				if ((n.len[i] = p->len[i]) && (n.str[i] = malloc(p->len[i]))) memcpy(n.str[i], p->str[i], p->len[i]);
				else n.len[i] = 0;
		}
		procs[nprocs++] = n;
	}
	pthread_mutex_unlock(&sl);
	if (kind != 1) lx_cg_proc_add(cg_id);
	return pid;
}

// ---- host processes ----
// A guest process runs in a host process of its own, but a host process runs one guest after the other: starting one
// costs milliseconds on a Mac and a tenth of a second on iOS (an app extension). The server starts them (lxk_config.
// start), and a few more than are needed. Each has two connections: requests and their answers (datagrams, read by its
// serve thread here), and a stream on which only the server writes: signals, child events, jobs. The stream ends when
// either side is gone. A job is what a guest process starts from: its image (process.c) and descriptors, of which the
// server keeps its copies until the process says hello.
// (A struct host is not freed: who has just been given one may find that it has ended. Lock order: sl, then a host's wl.)
#define MAXHOST 2048
struct job { int pid, tries, nfd, *fds; void *data; size_t len; };
enum { H_READY, H_ENDING, H_NEW, H_LEAVING };  // waits for a job; still cleans up after its last guest; starts; takes no more
static struct host {
	int slot, state;
	int req, peer, push;  // the server's ends, and a copy of the host's end of req (K_GONE, "sockets on their way")
	int img;              // the file a fork's memory goes through, -1: not made yet
	int hpid, pid, runs;  // pid: its guest or the one it is kept for, 0: none. runs: guests it has had
	uint64_t since;       // it waits
	struct job *job;      // given to it, and not running yet
	pthread_mutex_t wl;   // one sender at a time
	_Atomic uint32_t npush;
} *hosts[MAXHOST];
static int nhosts;  // the slots from here on are free
static int unfit;   // host processes in a row that ended before they could take anything (the arena's place was taken)

static void job_free(struct job *j) {
	if (!j) return;
	for (int i = 0; i < j->nfd; i++) close(j->fds[i]);
	free(j->fds), free(j->data), free(j);
}

// One that has stopped reading (a suspended extension) must not hold up the others: a message is dropped when there is
// no room for it within ms. It has a KQUEUE full of them to read by then. Caller holds h->wl
static int hsend_(struct host *h, const struct kmsg *m, const int *fds, int nfd, const void *more, size_t len, int ms) {
	struct iovec iov[2] = {{(void *)m, sizeof *m}, {(void *)more, len}}, *v = iov;
	union kfds u;
	struct msghdr msg = {.msg_iov = v, .msg_iovlen = len ? 2 : 1};
	size_t all = sizeof *m + len, left = all;
	int e = 0;
	put_fds(&msg, &u, fds, nfd);
	while (left && !e) {
		ssize_t k = sendmsg(h->push, &msg, 0);
		if (k < 0 && errno == EINTR) continue;
		if (k < 0) {
			struct pollfd p = {.fd = h->push, .events = POLLOUT};
			e = (errno != EAGAIN && errno != ENOBUFS) || poll(&p, 1, left == all || ms > 1000 ? ms : 1000) <= 0;
			if (e && left != all) shutdown(h->push, SHUT_RDWR);  // half a message: the connection is of no more use
			continue;
		}
		left -= (size_t)k;
		msg.msg_control = NULL, msg.msg_controllen = 0;
		for (; k && (size_t)k >= msg.msg_iov->iov_len; msg.msg_iov++, msg.msg_iovlen--) k -= (ssize_t)msg.msg_iov->iov_len;
		if (k) msg.msg_iov->iov_base = (char *)msg.msg_iov->iov_base + k, msg.msg_iov->iov_len -= (size_t)k;
	}
	if (e) LOG("[lxk] server: message %u to host process %d dropped: %s", m->type, h->hpid, strerror(errno));
	else h->npush++;
	return e ? -1 : 0;
}
static int hsend(struct host *h, const struct kmsg *m, const int *fds, int nfd, int ms) {
	pthread_mutex_lock(&h->wl);
	int r = hsend_(h, m, fds, nfd, NULL, 0, ms);
	pthread_mutex_unlock(&h->wl);
	return r;
}
static int kpush(int conn, const struct kmsg *m, int fd) {  // under sl
	return conn >= 0 && hosts[conn] ? hsend(hosts[conn], m, &fd, fd >= 0, 1) : -1;
}

// ---- places (struct lx_place) ----
// Code goes into the lower half of the arena from the bottom up, everything else from its top down.
static struct lx_place *places;
static int place_fd = -1;
static uint64_t place_top;

static void places_init(void) {  // once: the arena, too, is the same for every guest of this process
	size_t len = LX_NPLACE * sizeof *places;
	if (places || (place_fd = lx_proc_tmp()) < 0) return;
	void *p = ftruncate(place_fd, (off_t)len) ? MAP_FAILED : mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, place_fd, 0);
	if (p == MAP_FAILED) { LOG("[lxk] server: no table of places: %s", strerror(errno)); return; }
	lx_places = places = p;
	place_top = (lx_arena_lo + 0x1ffff) & ~0xffffull;
}

static long srv_place(const struct lx_place *k) {
	pthread_mutex_lock(&sl);
	struct lx_place *p = (struct lx_place *)lx_place_find(k);
	uint64_t at = p ? atomic_load(&p->addr) : 0, room = lx_arena_lo + (lx_arena_hi - lx_arena_lo) / 2 - place_top;
	if (p && !at && k->len && k->len <= room) {
		at = place_top;
		place_top += (k->len + 0xffff) & ~0xffffull;  // ELF's segments may want 64 KiB alignment
		memcpy(p, k, offsetof(struct lx_place, addr));
		atomic_store_explicit(&p->addr, at, memory_order_release);
	}
	pthread_mutex_unlock(&sl);
	return (long)at;
}

static void *serve(void *arg);

// Starts a host process for guest pid (0: to wait for one). NULL: the system will not have another. Without sl.
static struct host *host_start(int pid) {
	struct host *h = calloc(1, sizeof *h);
	int rq[2] = {-1, -1}, ps[2] = {-1, -1}, room = KQUEUE, on = 1;
	if (!h || !lxk_cfg->start || socketpair(AF_UNIX, SOCK_DGRAM, 0, rq) || socketpair(AF_UNIX, SOCK_STREAM, 0, ps)) goto fail;
	for (int i = 0; i < 4; i++) {
		int s = i < 2 ? rq[i] : ps[i - 2];
		fcntl(s, F_SETFD, FD_CLOEXEC);
		setsockopt(s, SOL_SOCKET, SO_RCVBUF, &room, sizeof room);
		setsockopt(s, SOL_SOCKET, SO_SNDBUF, &room, sizeof room);
	}
	fcntl(ps[0], F_SETFL, O_NONBLOCK);
	setsockopt(ps[0], SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
	*h = (struct host){.slot = -1, .state = H_LEAVING, .req = rq[0], .peer = rq[1], .push = ps[0], .img = -1, .pid = pid};
	pthread_mutex_init(&h->wl, NULL);
	pthread_mutex_lock(&sl);
	for (int i = 0; i < MAXHOST && h->slot < 0; i++) if (!hosts[i]) hosts[h->slot = i] = h;
	if (h->slot >= nhosts) nhosts = h->slot + 1;
	pthread_mutex_unlock(&sl);
	if (h->slot < 0) goto fail;
	int e = lxk_cfg->start(lxk_cfg, ps[1]);
	close(ps[1]);
	ps[1] = -1;
	struct kmsg m = {.type = K_WELCOME, .a = (int64_t)lx_arena_lo, .b = (int64_t)lx_arena_hi};
	pthread_t th;
	pthread_attr_t at;
	pthread_attr_init(&at);
	pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
	int with[2] = {h->peer, place_fd};
	e = e < 0 || hsend(h, &m, with, place_fd < 0 ? 1 : 2, 1000) || pthread_create(&th, &at, serve, h);
	pthread_attr_destroy(&at);
	pthread_mutex_lock(&sl);
	if (e) hosts[h->slot] = NULL;
	else if (h->state == H_LEAVING) h->state = H_NEW;
	pthread_mutex_unlock(&sl);
	if (!e) return h;
fail:
	LOG("[lxk] server: no new host process: %s", strerror(errno));
	for (int i = 0; i < 2; i++) { if (rq[i] >= 0) close(rq[i]); if (ps[i] >= 0) close(ps[i]); }
	free(h);
	return NULL;
}

static int free_host(const struct host *h) { return h && !h->pid && !h->job && h->state != H_LEAVING; }

// Keeps cfg->spares host processes waiting or on their way there
static void more_hosts(void) {
	static dispatch_queue_t q;
	static dispatch_once_t once;
	dispatch_once(&once, ^{ q = dispatch_queue_create("lxk.hosts", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0)); });
	dispatch_async(q, ^{
		int n = 0;
		pthread_mutex_lock(&sl);
		for (int i = 0; i < nhosts; i++) n += free_host(hosts[i]);
		pthread_mutex_unlock(&sl);
		if (n < lxk_cfg->spares && host_start(0) && n + 1 < lxk_cfg->spares) more_hosts();
	});
}

// A host process for guest pid: one that waits (the last to have run something: its memory is warm), else one that is
// about to, else a new one. fresh: one without a past
static struct host *host_take(int pid, int fresh) {
	struct host *h = NULL;
	int n = 0;
	pthread_mutex_lock(&sl);
	for (int i = 0; i < nhosts; i++) {
		struct host *o = hosts[i];
		if (!free_host(o) || (fresh && o->runs)) continue;
		n++;
		if (!h || o->state < h->state || (o->state == h->state && o->since > h->since)) h = o;
	}
	if (h) h->pid = pid;
	pthread_mutex_unlock(&sl);
	if (n <= lxk_cfg->spares) more_hosts();
	return h ? h : host_start(pid);
}

static struct host *host_of(int pid) {  // under sl
	for (int i = 0; i < nhosts; i++) if (hosts[i] && hosts[i]->pid == pid) return hosts[i];
	return NULL;
}
static void host_release(int pid) {  // the guest it was kept for will not come (under sl)
	struct host *h = host_of(pid);
	if (h && !h->job) h->pid = 0;
}

// Gives job j to h, or to any host process if NULL. -> 0, or -EAGAIN: there is none (j is gone)
static long job_give(struct job *j, struct host *h) {
	for (;; h = NULL) {
		if (j->tries > 8 || (!h && !(h = host_take(j->pid, j->tries > 0)))) { job_free(j); return -11; }
		j->tries++;
		pthread_mutex_lock(&sl);
		h->job = j;
		pthread_mutex_unlock(&sl);
		pthread_mutex_lock(&h->wl);
		int e = h->push < 0, at = 0;  // it has ended, and j may be gone already
		for (; !e && j->nfd - at > KFDS; at += KFDS) e = hsend_(h, &(struct kmsg){.type = K_FDS}, j->fds + at, KFDS, NULL, 0, 10000);
		e = e || hsend_(h, &(struct kmsg){.type = K_JOB, .a = j->pid, .b = (int64_t)j->len}, j->fds + at, j->nfd - at, j->data, j->len, 10000);
		pthread_mutex_unlock(&h->wl);
		if (!e) return 0;
		pthread_mutex_lock(&sl);  // whoever takes the job back looks for another
		int mine = h->job == j;
		if (mine) h->job = NULL, h->pid = 0, h->state = H_LEAVING;
		pthread_mutex_unlock(&sl);
		if (!mine) return 0;
	}
}

// Process pid starts from this image and these descriptors, which are taken over
static long srv_spawn(int pid, int exec, int xsig, void *data, size_t len, int *fds, int nfd) {
	struct job *j = lxk_cfg->start ? malloc(sizeof *j) : NULL;
	if (!j) { while (nfd) close(fds[--nfd]); free(fds), free(data); return lxk_cfg->start ? -12 : -38; }
	*j = (struct job){pid, 0, nfd, fds, data, len};
	pthread_mutex_lock(&sl);
	struct kproc *p = find(pid);
	if (p) p->conn = -2, p->vfork = 0, p->execed |= (uint8_t)exec, p->xsig = xsig >= 0 && xsig <= 64 ? (uint8_t)xsig : 0;
	struct host *h = p ? host_of(pid) : NULL;
	pthread_mutex_unlock(&sl);
	if (!p) { job_free(j); return -3; }
	return job_give(j, h);
}

// The file through which a fork's memory goes to process pid's host. One for all its guests: making a file costs more
// than filling this one, and may wait for the file system
static long srv_image(int pid, int *fd_out) {
	struct host *h = lxk_cfg->start ? host_take(pid, 0) : NULL;
	if (!h) return lxk_cfg->start ? -11 : -38;
	if (h->img < 0 && (h->img = lx_proc_tmp()) < 0) return h->img;
	return (*fd_out = fcntl(h->img, F_DUPFD_CLOEXEC, 3)) < 0 ? lx_err(errno) : 0;
}

// Tells parent p about a child (code: CLD_*): wakes its wait4, raises SIGCHLD (at exit: the child's exit signal).
static void notify(struct kproc *p, const struct kproc *child, int code, int status) {
	if (p->conn == -1) lx_child_event(child->pid, code, status, child->xsig);
	else if (p->conn >= 0) {
		struct kmsg m = {.type = K_CHLD, .a = child->pid, .b = code, .c = status, .d = {child->xsig}};
		kpush(p->conn, &m, -1);
	}
}

static int is_stop(int sig) { return sig >= 19 && sig <= 22; }

// ---- ptrace: who traces whom, and what the tracer has to hear (under sl) ----
// on: its process has heard of the tracer (so what it does from here on is traced)
struct tracee { int tid, pid, tracer, cmd, report; uint32_t opts; uint8_t seized, attach, stopped, exited, intr, first, on; };
static struct tracee *pts;
static int npts, cappts;

static struct tracee *pt_find(int tid) {
	for (int i = 0; i < npts; i++) if (pts[i].tid == tid) return &pts[i];
	return NULL;
}
static void pt_remove(struct tracee *e) {
	if (e->cmd >= 0) close(e->cmd);
	*e = pts[--npts];
}
static struct tracee *pt_add(struct tracee n) {
	if (npts == cappts) {
		struct tracee *more = realloc(pts, sizeof *pts * (size_t)(cappts ? cappts * 2 : 8));
		if (!more) return NULL;
		pts = more, cappts = cappts ? cappts * 2 : 8;
	}
	pts[npts] = n;
	return &pts[npts++];
}

// The tracer's SIGCHLD and wait (code: CLD_*)
static void pt_tell(const struct tracee *e, int code, int status) {
	struct kproc *p = find(e->tracer);
	if (!p || p == &init_proc || p->zombie) return;
	if (p->conn == -1) lx_child_event(e->tid, code, status, 17);
	else if (p->conn >= 0) {
		struct kmsg m = {.type = K_CHLD, .a = e->tid, .b = code, .c = status, .d = {17}};
		kpush(p->conn, &m, -1);
	}
}
// To the tracee's process: K_PTON, K_PTOFF, K_PTINTR
static void pt_post(const struct kproc *p, int type, int tid, int flags, uint32_t opts) {
	if (p->conn == -1) {
		if (type == K_PTON) lx_pt_on(tid, flags, opts);
		else if (type == K_PTOFF) lx_pt_off(tid);
		else lx_pt_interrupt(tid);
	} else if (p->conn >= 0) {
		struct kmsg m = {.type = (uint32_t)type, .a = tid, .b = flags, .c = opts};
		kpush(p->conn, &m, -1);
	}
}

static void deliver(struct kproc *p, int type, int sig, const struct lk_sinfo *si);

static long srv_ptrace(int caller, int op, int tid, long arg, int fd_in, int *fd_out) {
	pthread_mutex_lock(&sl);
	struct kproc *c = find(caller);
	struct tracee *e = pt_find(tid);
	int mine = e && e->tracer == caller && !e->exited;
	long r = -3;
	switch (op) {
	case LX_PT_STOP:  // the tracee stopped (arg: its wait status); fd_in: the channel's other end
		if (!e || e->exited || fd_in < 0) break;
		if (e->cmd >= 0) close(e->cmd);
		e->cmd = fcntl(fd_in, F_DUPFD_CLOEXEC, 3);
		e->stopped = 1, e->report = (int)arg;
		pt_tell(e, 4, (int)arg >> 8 & 0xff);  // CLD_TRAPPED
		r = 0;
		break;
	case LX_PT_GET:
		if (mine && e->stopped && e->cmd >= 0 && (*fd_out = fcntl(e->cmd, F_DUPFD_CLOEXEC, 3)) >= 0) r = 0;
		break;
	case LX_PT_RESUMED:
		if (mine) { e->stopped = 0, e->report = 0; if (e->cmd >= 0) close(e->cmd); e->cmd = -1; r = 0; }
		break;
	case LX_PT_DETACH:  // (the tracee let go before this: it may even have exited)
		if (e && e->tracer == caller) pt_remove(e), r = 0;
		break;
	case LX_PT_ON:
		if (e) e->on = 1, r = 0;
		break;
	case LX_PT_ISON:
		if (mine) r = e->on;
		break;
	case LX_PT_TRACEME: case LX_PT_DOATTACH: {
		int pid = tid;
		struct kproc *p = find(tid);
		for (unsigned i = ntids; !p && i-- > (ntids > 4096 ? ntids - 4096 : 0);)
			if (tids[i % 4096].tid == tid) pid = tids[i % 4096].pid, p = find(pid);
		if (!p || p->zombie || !c) break;
		r = -1;
		if (e) break;  // traced already
		if (op == LX_PT_TRACEME) {
			if (pt_add((struct tracee){.tid = tid, .pid = p->pid, .tracer = p->ppid, .cmd = -1, .on = 1})) r = 0;
			break;
		}
		// Linux's rule (euid 0 stands for CAP_SYS_PTRACE): all of the target's ids are the caller's real ones
		if (p == &init_proc || p == c || (c->u[1] && (c->u[0] != p->u[0] || c->u[0] != p->u[1] || c->u[0] != p->u[2] ||
		    c->g[0] != p->g[0] || c->g[0] != p->g[1] || c->g[0] != p->g[2]))) break;
		int flags = (int)arg & 3;
		if (!pt_add((struct tracee){.tid = tid, .pid = pid, .tracer = caller, .cmd = -1, .opts = (uint32_t)(arg >> 8),
		                            .seized = flags & LX_PT_SEIZED, .attach = p->conn == -2 && flags & LX_PT_ATTACH, .on = p->conn < 0})) { r = -12; break; }
		pt_post(p, K_PTON, tid, flags, (uint32_t)(arg >> 8));
		r = 0;
		break;
	}
	case LX_PT_KILL: case LX_PT_INTERRUPT: {
		struct kproc *p = mine ? find(e->pid) : NULL;
		if (!p) break;
		if (op == LX_PT_KILL) deliver(p, K_SIGNAL, 9, NULL);
		else if (!e->seized) { r = -5; break; }
		else if (p->conn == -2) e->intr = 1;  // still starting: its hello's answer says so
		else pt_post(p, K_PTINTR, tid, 0, 0);
		r = 0;
		break;
	}
	case LX_PT_OPTIONS:
		if (mine) e->opts = (uint32_t)arg, r = 0;
		break;
	case LX_PT_CHILD: {  // arg: child | event << 32
		int child = (int)arg, ev = (int)(arg >> 32);
		r = 0;
		if (!e || e->exited || !(e->opts & (ev == 1 ? 2u : ev == 2 ? 4u : 8u))) break;
		struct tracee n = {.tid = child, .pid = ev == 3 && !find(child) ? e->pid : child, .tracer = e->tracer, .cmd = -1,
		                   .opts = e->opts, .seized = e->seized, .first = 1, .on = 1};
		if (pt_add(n)) r = 4 | n.seized;
		break;
	}
	case LX_PT_EXITED:  // a thread of a traced process ended (arg: wait status)
		if (!e || e->exited) break;
		e->exited = 1, e->stopped = 0, e->report = (int)arg;
		pt_tell(e, (int)arg & 0x7f ? 2 : 1, (int)arg & 0x7f ? (int)arg & 0x7f : (int)arg >> 8);
		r = 0;
		break;
	}
	pthread_mutex_unlock(&sl);
	return r;
}

// A process says hello (under sl): is it traced? -> what lk_traced returns there
static int pt_hello(int pid, uint32_t *opts) {
	struct tracee *e = pt_find(pid);
	if (!e || e->exited) return 0;
	int r = 4 | (e->seized ? LX_PT_SEIZED : 0) | (e->attach ? LX_PT_ATTACH : 0) | (e->intr ? LX_PT_INTR : 0) |
	        (e->first ? LX_PT_FIRST : 0);
	*opts = e->opts;
	e->attach = e->intr = e->first = 0;
	return r;
}

// Process p is dying with wait status ws (under sl): as a tracer it lets go, as a tracee its end is news for the
// tracer too (before the parent's, when they differ)
static void pt_died(const struct kproc *p, int ws) {
	for (int i = 0; i < npts; i++) {
		struct tracee *e = &pts[i];
		if (e->tracer == p->pid) {
			struct kproc *q = find(e->pid);
			if (q && !q->zombie && !e->exited) {
				if (e->opts & 0x100000) deliver(q, K_SIGNAL, 9, NULL);  // PTRACE_O_EXITKILL
				else if (e->stopped && e->cmd >= 0) lx_pt_send_detach(e->cmd);
				else pt_post(q, K_PTOFF, e->tid, 0, 0);
			}
			pt_remove(e), i--;
		} else if (e->pid == p->pid && !e->exited) {
			if (e->tid == p->pid && e->tracer == p->ppid) { pt_remove(e), i--; continue; }  // the ordinary wait tells
			e->exited = 1, e->stopped = 0, e->report = ws;
			pt_tell(e, ws & 0x7f ? 2 : 1, ws & 0x7f ? ws & 0x7f : ws >> 8);
		}
	}
}

// si: the signal's siginfo, NULL: the kernel's own (tty, job control)
static void deliver(struct kproc *p, int type, int sig, const struct lk_sinfo *si) {  // caller holds sl
	if (p->zombie || p == &init_proc) return;  // pid 1 ignores every signal
	struct lk_sinfo own = {.code = 0x80 /* SI_KERNEL */, .set = 1};
	if (!si) si = &own;
	if (type == K_SIGNAL) {
		if (sig == 18) {  // SIGCONT resumes the process whatever it does with the signal
			p->contgen++;
			for (int i = 0; i < p->nq; i++)
				if (is_stop(p->q[i].sig)) memmove(&p->q[i], &p->q[i + 1], sizeof *p->q * (size_t)(--p->nq - i)), i--;
			if (p->stopped) {
				p->stopped = p->stop_report = 0;
				p->cont_report = 1;
				struct kproc *par = find(p->ppid);
				if (par && par != &init_proc) notify(par, p, 6, 18);  // CLD_CONTINUED
			}
		} else if (is_stop(sig)) {
			for (int i = 0; i < p->nq; i++)
				if (p->q[i].sig == 18) memmove(&p->q[i], &p->q[i + 1], sizeof *p->q * (size_t)(--p->nq - i)), i--;
		}
		else if (sig == 9) p->stopped = p->stop_report = 0;
	}
	// not connected yet; or a vfork child: its parent, whose process it runs on, must not get what is the child's.
	// shortcut: it waits for the child's exec, a child that never comes to that is not interrupted
	if (p->conn == -2 || (p->vfork && type == K_SIGNAL)) {
		if (type == K_SIGNAL && sig > 0 && sig <= 64) hold(p, sig, si);
		return;
	}
	if (p->conn == -1) {
		if (sig == 18) lx_signal_cont_gen(p->contgen);
		if (lx_signal_send(NULL, sig, si)) LOG("[lxk] signal %d dropped: the queue is full", sig);
	} else if (p->conn >= 0) {
		struct kmsg m = {.type = (uint32_t)type, .a = sig, .b = p->pid, .c = p->contgen};
		memcpy(m.d, si, sizeof *si);
		kpush(p->conn, &m, -1);
	}
}

// No member of the group has a parent in another group of the same session: nobody is there to continue it
static int orphaned(int pgid) {
	for (int i = 0; i < nprocs; i++) {
		struct kproc *p = &procs[i];
		if (p->pgid != pgid || p->zombie) continue;
		struct kproc *par = find(p->ppid);
		if (par && par != &init_proc && par->pgid != pgid && par->sid == p->sid) return 0;
	}
	return 1;
}

static int any_stopped(int pgid) {
	for (int i = 0; i < nprocs; i++) if (procs[i].pgid == pgid && procs[i].stopped) return 1;
	return 0;
}

static void signal_group(int pgid, int sig) {
	for (int i = 0; i < nprocs; i++) if (procs[i].pgid == pgid) deliver(&procs[i], K_SIGNAL, sig, NULL);
}

// Linux's permission rule (euid 0 stands for CAP_KILL): the sender's real or effective uid is the target's real or
// saved one, or SIGCONT within the session
static int may_signal(const struct kproc *c, const struct kproc *p, int sig) {
	if (!c || c == p || !c->u[1] || (sig == 18 && c->sid == p->sid)) return 1;
	return c->u[0] == p->u[0] || c->u[0] == p->u[2] || c->u[1] == p->u[0] || c->u[1] == p->u[2];
}

static long srv_kill(int caller, int pid, int sig, int type, const struct lk_sinfo *si) {
	if (type == K_SIGNAL && (sig < 0 || sig > 64)) return -22;
	if (pid == INT_MIN) return -3;
	pthread_mutex_lock(&sl);
	struct kproc *c = caller > 1 ? find(caller) : NULL;  // NULL: the server itself (tty)
	long r = -3;
	struct lk_sinfo from = {.code = 0 /* SI_USER */, .set = 1};
	if (!si && c && type == K_SIGNAL) from.a = (uint32_t)c->pid | (uint64_t)c->u[0] << 32, si = &from;
	if (pid == 1) r = may_signal(c, &init_proc, sig) ? 0 : -1;
	else for (int i = 0; i < nprocs; i++) {
		struct kproc *p = &procs[i];
		int hit = pid > 0 ? p->pid == pid : pid == 0 ? (c && p->pgid == c->pgid) : pid == -1 ? p->pid != caller
		                                                                                      : p->pgid == -pid;
		if (!hit) continue;
		if (type == K_SIGNAL && !may_signal(c, p, sig)) { if (r) r = pid == -1 ? 0 : -1; continue; }
		r = 0;
		if (sig) deliver(p, type, sig, si);
	}
	pthread_mutex_unlock(&sl);
	return r;
}

// ---- the process tree ----
static void push_ppid(struct kproc *p) {
	if (p->conn < 0 || p->vfork) return;  // the root's parent is always 1; starting ones hear it with their hello
	// with the SIGCONT count, which a new image has not heard (lk_stopped)
	struct kmsg m = {.type = K_PPID, .a = p->ppid, .b = p->pid, .c = p->contgen};
	kpush(p->conn, &m, -1);
}

// Zombie p goes to its parent, or is reaped at once if that is init (or ignores SIGCHLD). Returns 1 if reaped.
static int report_exit(struct kproc *p) {
	struct kproc *par = find(p->ppid);
	if (!par || par == &init_proc || par->zombie) { reap(p); return 1; }
	int sig = p->ws & 0x7f;
	// a process elsewhere reaps by itself when it ignores SIGCHLD (lx_child_event); the server's own cannot ask then
	int drop = par->conn == -1 && p->xsig == 17 && lx_signal_nocldwait();
	notify(par, p, sig ? p->ws & 0x80 ? 3 : 2 : 1, sig ? sig : (p->ws >> 8) & 0xff);  // CLD_DUMPED, KILLED, EXITED
	if (drop) reap(p);
	return drop;
}

// Process pid ended with Linux wait status ws: a zombie from now on, its children go to the nearest living
// subreaper above it, else to init.
static void proc_die(int pid, int ws, const uint64_t *cpu) {
	pthread_mutex_lock(&sl);
	struct kproc *p = find(pid);
	if (!p || p == &init_proc || p->zombie || p->dying) { pthread_mutex_unlock(&sl); return; }
	if (lx_strace) LOG("[lxk] server: process %d gone (status %#x, sid %d)", pid, ws, p->sid);
	int cg_id = p->cg_id, leader = p->sid == pid;
	p->dying = 1;
	p->conn = -3;
	// out of its cgroup before anyone can see it dead (a parent rmdirs the group right after wait)
	pthread_mutex_unlock(&sl);
	lx_cg_proc_del(cg_id);
	pthread_mutex_lock(&sl);
	if (!(p = find(pid))) { pthread_mutex_unlock(&sl); return; }
	// the groups this death can orphan: its own and its children's (those not orphaned already)
	int grp[64], ng = 0;
	for (int i = -1; i < nprocs && ng < 64; i++) {
		struct kproc *c = i < 0 ? p : &procs[i];
		if (i >= 0 && c->ppid != pid) continue;
		int seen = 0;
		for (int k = 0; k < ng; k++) seen |= grp[k] == c->pgid;
		if (!seen && !orphaned(c->pgid)) grp[ng++] = c->pgid;
	}
	p->zombie = 1;
	lx_sysv_exit(pid), lx_plk_exit(pid);  // detach, SEM_UNDO
	p->stopped = p->stop_report = p->cont_report = 0;
	p->ws = ws;
	if (cpu) memcpy(p->cpu, cpu, sizeof p->cpu);
	p->hpid = 0;
	p->nq = 0;
	pt_died(p, ws);
	for (int i = 0; i < 4; i++) { free(p->str[i]); p->str[i] = NULL; p->len[i] = 0; }
	if (p->pidfd[1] > 0) { close(p->pidfd[1]); p->pidfd[1] = -1; }
	host_release(pid);
	int np = 1;
	for (struct kproc *q = find(p->ppid); q && q != &init_proc; q = find(q->ppid))
		if (q->subreaper && !q->zombie) { np = q->pid; break; }
	for (int i = 0; i < nprocs; i++) {
		struct kproc *c = &procs[i];
		if (c->ppid != pid) continue;
		c->ppid = np;
		c->xsig = 17;  // as Linux: an adopted child reports with SIGCHLD
		push_ppid(c);
		if (c->pdeathsig) deliver(c, K_SIGNAL, c->pdeathsig, NULL);
		if (c->zombie && report_exit(c)) i--;
	}
	report_exit(find(pid));
	for (int k = 0; k < ng; k++)
		if (orphaned(grp[k]) && any_stopped(grp[k])) {  // Linux: SIGHUP, then SIGCONT
			signal_group(grp[k], 1);
			signal_group(grp[k], 18);
		}
	pthread_mutex_unlock(&sl);
	if (leader) lx_tty_session_exit(pid);  // its controlling tty hangs up
	lx_tty_slaves_check();
}

static void srv_forget(int pid) {  // a process that never ran (failed fork): no status, no zombie
	pthread_mutex_lock(&sl);
	struct kproc *p = find(pid);
	int cg_id = -1;
	if (p && p != &init_proc) {
		struct tracee *e = pt_find(pid);
		if (e) pt_remove(e);
		if (!p->zombie) { cg_id = p->cg_id; lx_sysv_exit(pid), lx_plk_exit(pid); }  // fork counted its attachments
		reap(p);
		host_release(pid);
	}
	pthread_mutex_unlock(&sl);
	if (cg_id >= 0) lx_cg_proc_del(cg_id);
}

// Whatever still runs on this host process ends with it (it crashed, or iOS took it), or with the guest there that had
// it as a vfork child
static void srv_gone(int conn) {
	for (;;) {
		int pid = 0;
		pthread_mutex_lock(&sl);
		for (int i = 0; i < nprocs && !pid; i++) if (procs[i].conn == conn) pid = procs[i].pid;
		pthread_mutex_unlock(&sl);
		if (!pid) return;
		proc_die(pid, 9, NULL);  // without a status: SIGKILL
	}
}

// The end of a host process, as the last message on its connection: what it said before is dealt with first
static void *watcher(void *arg) {
	for (;;) {
		struct kevent ev;
		if (kevent(wkq, NULL, 0, &ev, 1, NULL) < 1) continue;  // EINTR
		struct kmsg m = {.type = K_GONE};
		ksend(((struct host *)ev.udata)->peer, &m, NULL, 0, NULL, 0);
	}
	return NULL;
}

// wait4/waitid of process caller: options are Linux's (WEXITED 4, WNOWAIT), discard: it ignores SIGCHLD, so dead
// children just go. Returns the child's pid (*w filled), 0 if there is nothing yet, -ECHILD.
static long srv_wait(int caller, int pid, int options, int discard, struct lk_wstat *w) {
	if (pid == INT_MIN) return -3;
	pthread_mutex_lock(&sl);
	struct kproc *c = find(caller);
	int pg = pid < -1 ? -pid : pid == 0 && c ? c->pgid : 0;
	long r = -10;
	int traced = 0;
	for (int i = 0; i < npts; i++) {  // tracees first: their stops and, when the parent is someone else, their end
		struct tracee *e = &pts[i];
		struct kproc *p = pg ? find(e->pid) : NULL;
		if (e->tracer != caller || (pid > 0 && e->tid != pid) || (pg && (!p || p->pgid != pg))) continue;
		traced = 1;
		if (e->exited ? !(options & 4) : !e->report) continue;  // (exit status 0 is a report too)
		r = e->tid;
		*w = (struct lk_wstat){.ws = e->report};
		if (!(options & 0x1000000)) { e->report = 0; if (e->exited) pt_remove(e); }
		pthread_mutex_unlock(&sl);
		return r;
	}
	for (int i = 0; i < nprocs; i++) {
		struct kproc *p = &procs[i];
		if (p->ppid != caller || (pid > 0 && p->pid != pid) || (pg && p->pgid != pg)) continue;
		// __WCLONE: only children whose exit signal is not SIGCHLD, else only the others; __WALL: both
		if (!(options & 0x40000000) && (p->xsig != 17) != !!(options & 0x80000000)) continue;
		if (p->zombie) {
			if (!(options & 4)) continue;  // no child to wait for without WEXITED
			if (discard && p->xsig == 17) { reap(p); i--; continue; }
			r = p->pid;
			*w = (struct lk_wstat){.ws = p->ws, .uid = p->u[0], .cpu = {p->cpu[0], p->cpu[1], p->cpu[2]}};
			if (!(options & 0x1000000)) reap(p);
			break;
		}
		if ((p->stop_report && (options & 2)) || (p->cont_report && (options & 8))) {  // WUNTRACED, WCONTINUED
			int st = p->stop_report && (options & 2);
			r = p->pid;
			*w = (struct lk_wstat){.ws = st ? p->stopped << 8 | 0x7f : 0xffff, .uid = p->u[0]};
			if (!(options & 0x1000000)) *(st ? &p->stop_report : &p->cont_report) = 0;
			break;
		}
		r = 0;
	}
	if (r == -10 && traced) r = 0;
	pthread_mutex_unlock(&sl);
	return r;
}

// prlimit64 on pid (d: set it or not, the new limit; out: the old one)
static long srv_rlimit(int caller, int pid, int res, uint64_t *d) {
	struct lx_rlim nw = {d[1], d[2]};
	if ((unsigned)res >= LX_RLIM_N) return -22;
	pthread_mutex_lock(&sl);
	struct kproc *c = find(caller), *p = find(pid);
	long r = !p || p == &init_proc ? -3 : 0;
	if (!r && p != c && c && c->u[1] &&
	    (c->u[0] != p->u[0] || c->u[0] != p->u[1] || c->u[0] != p->u[2] || c->g[0] != p->g[0] || c->g[0] != p->g[1] || c->g[0] != p->g[2]))
		r = -1;
	// the process itself has checked (prlimit_); for another one, raising the hard limit is root's
	if (!r && d[0] && p != c && c && c->u[1] && nw.max > p->rl[res].max) r = -1;
	if (!r) {
		struct lx_rlim old = p->rl[res];
		if (d[0]) {
			p->rl[res] = nw;
			if (p != c && p->conn == -1) lx_rlimit_remote(res, &nw);
			else if (p != c && p->conn >= 0) {
				struct kmsg m = {.type = K_RLSET, .a = res, .b = p->pid};
				memcpy(m.d, &nw, sizeof nw);
				kpush(p->conn, &m, -1);
			}
		}
		memcpy(d, &old, sizeof old);
	}
	pthread_mutex_unlock(&sl);
	return r;
}

// setpriority and getpriority: which PRIO_PROCESS 0, PRIO_PGRP 1, PRIO_USER 2. can: the caller has CAP_SYS_NICE
static long srv_nice(int caller, int which, int who, int set, int nice, int can) {
	pthread_mutex_lock(&sl);
	struct kproc *c = find(caller);
	long r = -3;
	for (int i = 0; c && i < nprocs; i++) {
		struct kproc *p = &procs[i];
		if (p->zombie || !(which == 0 ? p->pid == (who ? who : caller) : which == 1 ? p->pgid == (who ? who : c->pgid) : p->u[0] == (who ? (uint32_t)who : c->u[0]))) continue;
		if (!set) { if (20 - p->nice > r) r = 20 - p->nice; continue; }
		uint64_t lim = p->rl[13].cur;  // RLIMIT_NICE
		if (!can && c->u[1] != p->u[0] && c->u[1] != p->u[1]) { r = -1; continue; }
		if (!can && nice < p->nice && (uint64_t)(20 - nice) > lim) { r = -13; continue; }
		p->nice = (int8_t)nice;
		if (r == -3) r = 0;
		struct kmsg m = {.type = K_NICED, .a = nice, .b = p->pid};
		if (p->conn == -1) lx_nice_set(nice);
		else if (p->conn >= 0 && !p->vfork) kpush(p->conn, &m, -1);
	}
	pthread_mutex_unlock(&sl);
	return r;
}

// kept and handed on by fork; nothing goes by it (iOS ends the whole app)
static long srv_oom(int pid, int set, int v, int can) {
	pthread_mutex_lock(&sl);
	struct kproc *p = find(pid);
	long r = !p ? -3 : set && v < p->oom_min && !can ? -13 : 1000 + (set ? v : p->oom);
	if (r >= 0 && set) { p->oom = (int16_t)v; if (can) p->oom_min = (int16_t)v; }
	pthread_mutex_unlock(&sl);
	return r;
}

static long srv_prctl(int caller, int op, int arg) {
	pthread_mutex_lock(&sl);
	struct kproc *p = find(caller);
	long r = p ? 0 : -3;
	if (p) switch (op) {
	case 1: if (arg < 0 || arg > 64) r = -22; else p->pdeathsig = (uint8_t)arg; break;  // PR_SET_PDEATHSIG
	case 2: r = p->pdeathsig; break;
	case 36: p->subreaper = arg != 0; break;  // PR_SET_CHILD_SUBREAPER
	case 37: r = p->subreaper; break;
	}
	pthread_mutex_unlock(&sl);
	return r;
}

// Process caller is about to stop by sig, having seen contgen SIGCONTs. -EPERM: it must not.
static long srv_stopped(int caller, int sig, uint32_t contgen) {
	pthread_mutex_lock(&sl);
	struct kproc *p = find(caller);
	long r = !p || p == &init_proc ? -3 : contgen != p->contgen || (sig != 19 && orphaned(p->pgid)) ? -1 : 0;
	if (!r) {
		p->stopped = (uint8_t)sig;
		p->stop_report = 1;
		p->cont_report = 0;
		struct kproc *par = find(p->ppid);
		if (par && par != &init_proc) notify(par, p, 5, sig);  // CLD_STOPPED
	}
	pthread_mutex_unlock(&sl);
	return r;
}

long lx_kproc_tty_check(int caller, int sid, int fg, int sig, int shielded) {
	pthread_mutex_lock(&sl);
	struct kproc *c = find(caller);
	long r = 0;
	// only for the caller's controlling terminal, from outside its foreground group
	// (shortcut: nor for a vfork child, which cannot stop before its exec)
	if (c && !c->vfork && c->sid == sid && fg > 0 && c->pgid != fg) {
		if (shielded) r = sig == 21 ? -5 : 0;  // EIO for a read, a write or change goes ahead
		else if (orphaned(c->pgid)) r = -5;
		else signal_group(c->pgid, sig), r = -4;
	}
	pthread_mutex_unlock(&sl);
	return r;
}

long lx_kproc_tty_setpgrp(int caller, int sid, int pgrp) {
	pthread_mutex_lock(&sl);
	struct kproc *c = find(caller);
	long r = -3;  // ESRCH
	if (sid && (!c || c->sid != sid)) r = -25;  // ENOTTY: not its controlling terminal (sid 0: nobody's yet)
	else if (pgrp < 0) r = -22;
	else for (int i = 0; i < nprocs && r; i++)
		if (procs[i].pgid == pgrp) r = c && procs[i].sid != c->sid ? -1 : 0;
	pthread_mutex_unlock(&sl);
	return r;
}

// Some process of session sid is in group pgid
static int group_in_session(int pgid, int sid) {
	for (int i = 0; i < nprocs; i++) if (procs[i].pgid == pgid && procs[i].sid == sid) return 1;
	return 0;
}

static long srv_pg(int type, int caller, int pid, int pgid) {
	pthread_mutex_lock(&sl);
	struct kproc *c = find(caller), *p = pid ? find(pid) : c;
	long r = -3;
	if (type == K_SETSID) {
		int leads = 0;  // its pid already names a process group
		for (int i = 0; i < nprocs && !leads; i++) leads = procs[i].pgid == caller;
		if (c) r = leads ? -1 : (c->sid = c->pgid = c->pid);
	} else if (p) switch (type) {
	case K_GETPGID: r = p->pgid; break;
	case K_GETSID: r = p->sid; break;
	case K_SETPGID:
		if (!pgid) pgid = p->pid;
		if (pgid < 0) r = -22;
		else if (!c || p == &init_proc || (p != c && p->ppid != caller)) r = -3;
		else if (p != c && p->sid != c->sid) r = -1;
		else if (p != c && p->execed) r = -13;  // EACCES
		else if (p->sid == p->pid || (pgid != p->pid && !group_in_session(pgid, c->sid))) r = -1;
		else p->pgid = pgid, r = 0;
		break;
	}
	pthread_mutex_unlock(&sl);
	return r;
}

// K_SETINFO data
static void srv_setinfo(struct kproc *p, int what, const uint8_t *b, size_t n) {
	const uint8_t *part[5] = {0};  // comm, then str[0..3]: exe, cwd, cmdline, environ
	uint32_t len[5] = {0};
	if (what == LK_INFO_COMM) { part[0] = b; len[0] = (uint32_t)n; }
	else if (what == LK_INFO_CWD) { part[2] = b; len[2] = (uint32_t)n; }
	else if (what == LK_INFO_EXEC && n >= 20) {  // u32 lengths of comm, exe, cwd, cmdline, environ, then those bytes
		size_t at = 20;
		for (int i = 0; i < 5; i++) {
			memcpy(&len[i], b + 4 * i, 4);
			if (len[i] > n - at) len[i] = (uint32_t)(n - at);  // truncated in the pipe
			part[i] = b + at;
			at += len[i];
		}
	} else return;
	if (part[0]) {
		memset(p->comm, 0, sizeof p->comm);
		memcpy(p->comm, part[0], len[0] < 15 ? len[0] : 15);
		p->comm[strcspn(p->comm, "\n")] = 0;
	}
	for (int i = 0; i < 4; i++) {
		if (!part[i + 1]) continue;
		free(p->str[i]);
		p->str[i] = NULL;
		p->len[i] = 0;
		if (len[i + 1] && (p->str[i] = malloc(len[i + 1]))) { memcpy(p->str[i], part[i + 1], len[i + 1]); p->len[i] = len[i + 1]; }
	}
}

// Host-side numbers of a process: CPU time, RSS. [VERIFY] iOS: proc_pidinfo on another app extension's pid may be
// refused by the sandbox; the fields stay 0 then (a process reports its own numbers itself, proc.c).
struct ptaskinfo {  // struct proc_taskinfo (sys/proc_info.h; not in the iOS SDK)
	uint64_t virtual_size, resident_size, total_user, total_system, threads_user, threads_system;
	int32_t policy, faults, pageins, cow_faults, msgs_sent, msgs_recv, sys_mach, sys_unix, csw, threadnum, numrunning, prio;
};
int proc_pidinfo(int pid, int flavor, uint64_t arg, void *buffer, int buffersize);

static void host_stats(int hpid, const uint64_t used[2], struct lk_pinfo *o) {
	struct ptaskinfo ti;
	if (hpid <= 0 || proc_pidinfo(hpid, 4 /* PROC_PIDTASKINFO */, 0, &ti, sizeof ti) != (int)sizeof ti) return;
	static mach_timebase_info_data_t tb;
	if (!tb.denom) mach_timebase_info(&tb);
	uint64_t us[2] = {ti.total_user * tb.numer / tb.denom, ti.total_system * tb.numer / tb.denom};  // Mach ticks on Apple silicon
	o->utime_ns = us[0] > used[0] ? us[0] - used[0] : 0;
	o->stime_ns = us[1] > used[1] ? us[1] - used[1] : 0;
	o->rss = ti.resident_size;
	if (!o->state) o->state = ti.numrunning > 0 ? 'R' : 'S';
}

// Records of process pid (0: every process) into a temp file; full: with the strings. Returns the count.
static long srv_procinfo(int pid, int full, int *fd_out) {
	int fd = lx_proc_tmp();
	if (fd < 0) return fd;
	FILE *f = fdopen(dup(fd), "w");
	if (!f) { close(fd); return -12; }
	pthread_mutex_lock(&sl);
	long n = 0;
	for (int i = -1; i < nprocs; i++) {
		struct kproc *p = i < 0 ? &init_proc : &procs[i];
		if (pid && p->pid != pid) continue;
		struct lk_pinfo o = {.pid = p->pid, .ppid = p->ppid, .pgid = p->pgid, .sid = p->sid, .starting = p->conn == -2,
		                     .state = p->zombie ? 'Z' : p->stopped ? 'T' : p->conn == -2 ? 'R' : 0, .start_ns = p->start_ns};
		memcpy(o.comm, p->comm, sizeof o.comm);
		o.nice = p->nice;
		o.ngroups = p->ngroups;
		memcpy(o.u, p->u, sizeof o.u);
		memcpy(o.g, p->g, sizeof o.g);
		memcpy(o.groups, p->groups, sizeof o.groups);
		if (full) {
			host_stats(p->hpid, p->used, &o);
			memcpy(o.len, p->len, sizeof o.len);
		}
		fwrite(&o, sizeof o, 1, f);
		for (int k = 0; full && k < 4; k++) if (p->len[k]) fwrite(p->str[k], 1, p->len[k], f);
		n++;
	}
	pthread_mutex_unlock(&sl);
	fclose(f);
	lseek(fd, 0, SEEK_SET);
	*fd_out = fd;
	return n;
}

// /proc/PID/{syscall,wchan,fd,task} of another process: only that process knows them. The root process writes
// them here; a client gets K_PROCDBG with a pipe's write end and fills it (lx_proc_dbg), the caller reads to EOF.
static long srv_procdbg(int pid, int *fd_out) {
	pthread_mutex_lock(&sl);
	struct kproc *p = find(pid);
	int conn = p ? p->conn : -3;
	if (conn == -3) { pthread_mutex_unlock(&sl); return -3; }
	if (conn == -1) {
		pthread_mutex_unlock(&sl);
		int fd = lx_proc_tmp();
		if (fd < 0) return fd;
		FILE *f = fdopen(dup(fd), "w");
		if (f) { lx_proc_dbg(f); fclose(f); }
		lseek(fd, 0, SEEK_SET);
		*fd_out = fd;
		return 0;
	}
	int pp[2] = {-1, -1};
	long r = conn < 0 ? -11 : pipe(pp) ? lx_err(errno) : 0;  // conn -2: still starting (EAGAIN)
	if (!r) {
		fcntl(pp[0], F_SETFD, FD_CLOEXEC);
		fcntl(pp[1], F_SETFD, FD_CLOEXEC);
		struct kmsg q = {.type = K_PROCDBG, .a = pid};
		if (kpush(conn, &q, pp[1])) r = -3;
	}
	pthread_mutex_unlock(&sl);
	if (pp[1] >= 0) close(pp[1]);
	if (r) { if (pp[0] >= 0) close(pp[0]); return r; }
	*fd_out = pp[0];
	return 0;
}

static long srv_info(int caller, int what, const void *data, size_t n) {
	pthread_mutex_lock(&sl);
	struct kproc *p = find(caller);
	if (p) srv_setinfo(p, what, data, n);
	if (p && what == LK_INFO_EXEC) p->execed = 1, p->xsig = 17;  // setpgid from the parent: EACCES from now on
	pthread_mutex_unlock(&sl);
	return p ? 0 : -3;
}

// The answer to a guest process's hello
struct hello { uint32_t opts; int32_t ro_mounts, nice, ppid; uint32_t contgen; };

// One request from process `caller` on host process `conn` (-1: the root process itself).
static long srv_handle(struct kmsg *m, int conn, int fd_in, int *fd_out) {
	*fd_out = -1;
	int caller = (int)m->c;
	switch (m->type) {
	case K_ALLOC: {
		int pid = srv_alloc(caller, (int)m->a, conn, (int)m->b);
		long e = pid > 0 && !m->a ? srv_image(pid, fd_out) : 0;
		if (e) srv_forget(pid);
		return e ? e : pid;
	}
	case K_HELLO: {
		pthread_mutex_lock(&sl);
		struct kproc *p = find((int)m->a);
		if (p && (p->zombie || p == &init_proc)) p = NULL;
		struct job *j = hosts[conn]->job;
		hosts[conn]->job = NULL;
		if (p) {
			p->conn = conn;
			p->hpid = hosts[conn]->hpid;
			memcpy(p->used, m->d, sizeof p->used);
			p->vfork = 0;
			struct ksig *q = p->q;
			int nq = p->nq;
			p->q = NULL, p->nq = 0;
			struct hello r = {0, atomic_load(&lx_ro_mounts), p->nice, p->ppid, p->contgen};  // (nice: maybe set in a vfork child before its exec)
			m->b = pt_hello(p->pid, &r.opts);
			memcpy(m->d, &r, sizeof r);
			for (int i = 0; i < nq; i++) deliver(p, K_SIGNAL, q[i].sig, &q[i].si);
			free(q);
		}
		pthread_mutex_unlock(&sl);
		job_free(j);
		return p ? 0 : -3;
	}
	case K_HOLD: return hold_sock(fd_in, (uint64_t)m->a);
	case K_SETPGID: case K_GETPGID: case K_SETSID: case K_GETSID: return srv_pg((int)m->type, caller, (int)m->a, (int)m->b);
	case K_KILL: {
		struct lk_sinfo si;
		memcpy(&si, m->d, sizeof si);
		return srv_kill(caller, (int)m->a, (int)m->b, K_SIGNAL, si.set ? &si : NULL);
	}
	case K_WAIT: {
		struct lk_wstat w = {0};
		long r = srv_wait(caller, (int)m->a, (int)m->b, m->d[0], &w);
		memcpy(m->d, &w, sizeof w);
		return r;
	}
	case K_REAP: {  // a child of a process that ignores SIGCHLD
		pthread_mutex_lock(&sl);
		struct kproc *p = find((int)m->a);
		if (p && p->zombie && p->ppid == caller) reap(p);
		pthread_mutex_unlock(&sl);
		return 0;
	}
	case K_DIE: proc_die((int)m->a, (int)m->b, NULL); return 0;
	case K_UTS: {  // a: which name to set, -1 none; d: in the new one (b bytes), out both
		pthread_mutex_lock(&sl);
		if (m->a >= 0 && m->a < 2 && m->b >= 0 && m->b <= 64) {
			memset(uts[m->a], 0, sizeof uts[0]);
			memcpy(uts[m->a], m->d, (size_t)m->b);
		}
		_Static_assert(sizeof uts <= sizeof m->d, "kmsg");
		memcpy(m->d, uts, sizeof uts);
		pthread_mutex_unlock(&sl);
		return 0;
	}
	case K_PTRACE: {  // a: op, b: tid, d: arg
		long arg;
		memcpy(&arg, m->d, sizeof arg);
		return srv_ptrace(caller, (int)m->a, (int)m->b, arg, fd_in, fd_out);
	}
	case K_NICE: return srv_nice(caller, (int)m->a, (int)m->b, m->d[0], (int8_t)m->d[1], m->d[2]);
	case K_OOM: return srv_oom((int)m->a, m->d[1], (int)m->b, m->d[0]);
	case K_PRCTL: return srv_prctl(caller, (int)m->a, (int)m->b);
	case K_RLIMIT: return srv_rlimit(caller, (int)m->a, (int)m->b, (uint64_t *)(void *)m->d);
	case K_RLIMITS: {
		pthread_mutex_lock(&sl);
		struct kproc *p = find((int)m->a);
		if (p) {
			_Static_assert(sizeof p->rl <= sizeof m->d, "kmsg");
			memcpy(m->d, p->rl, sizeof p->rl);
			if (p == &init_proc) lx_rlimit_defaults((struct lx_rlim *)(void *)m->d);
		}
		pthread_mutex_unlock(&sl);
		return p ? 0 : -3;
	}
	case K_STOPPED: return srv_stopped(caller, (int)m->a, (uint32_t)m->b);
	case K_TTYCHK: lx_tty_mode((int)m->a, m->d); return lx_tty_check_local((int)m->a, caller, (int)m->b & 3, (int)m->b >> 2);
	case K_TTY: return lx_tty_ioctl_local((int)m->b, (unsigned long)m->a, m->d, caller);
	case K_PTY: return lx_pty_local((int)m->a, (int)m->b, fd_out);
	case K_DRM: return fd_in < 0 && *(const uint32_t *)m->d ? -9 : lx_drm_present_local(fd_in, (const uint32_t *)m->d);
	case K_INPUT: return lx_input_local((int)m->a, fd_out);
	case K_UEVENT: return lx_uevent_local((int)m->a, fd_out);
	case K_NLKICK: lx_nl_kick(); return 0;
	case K_SYSV: return lx_sysv_server(caller, (struct lx_ipc *)m->d, fd_in, fd_out);
	case K_PLK: return lx_plk_server(caller, (struct lx_ipc *)m->d, fd_in);
	case K_EVENTS: return lx_events_server((struct lx_ipc *)m->d, fd_in, fd_out);
	case K_SND: return lx_snd_server((struct lx_ipc *)m->d, fd_in, fd_out);
	case K_DRMSIZE: return lx_drm_size_local();
	case K_PEERPID: {  // host pid -> guest pid of the process running there (newest if several)
		pthread_mutex_lock(&sl);
		long r = 0;
		for (int i = 0; i < nprocs; i++) if (procs[i].hpid == (int)m->a && procs[i].pid > r) r = procs[i].pid;
		pthread_mutex_unlock(&sl);
		return r;
	}
	case K_PIDFD: {
		pthread_mutex_lock(&sl);
		struct kproc *p = find((int)m->a);
		long r = !p ? -3 : p->pidfd[1] ? 0 : lx_pidfd_pair(p->pid, p->pidfd);
		if (!r && p->zombie && p->pidfd[1] > 0) { close(p->pidfd[1]); p->pidfd[1] = -1; }  // readable at once
		if (!r && (*fd_out = fcntl(p->pidfd[0], F_DUPFD_CLOEXEC, 3)) < 0) r = lx_err(errno);
		pthread_mutex_unlock(&sl);
		return r;
	}
	case K_EXIT: srv_forget((int)m->a); return 0;
	case K_REGSOCK: case K_SOCKPID: {  // unix socket kernel id <-> guest pid (lx_sock_owner): newest first, ring of 512
		static struct { uint64_t so; int pid; } socks[512];
		static unsigned nsocks;
		pthread_mutex_lock(&sl);
		long r = 0;
		if (m->type == K_REGSOCK) { socks[nsocks % 512].so = (uint64_t)m->a; socks[nsocks % 512].pid = caller; nsocks++; }
		else for (unsigned i = nsocks; i-- > (nsocks > 512 ? nsocks - 512 : 0) && !r;) if (socks[i % 512].so == (uint64_t)m->a) r = socks[i % 512].pid;
		pthread_mutex_unlock(&sl);
		return r;
	}
	case K_SETCRED: case K_GETCRED: {
		pthread_mutex_lock(&sl);
		struct kproc *p = find(m->type == K_SETCRED ? caller : (int)m->a);
		long r = p ? 0 : -3;
		if (p && m->type == K_SETCRED) {  // d: u[4], g[4]
			uint32_t id[8];
			memcpy(id, m->d, sizeof id);
			// as Linux, a change of the effective or filesystem ids drops the parent-death signal
			if (p->u[1] != id[1] || p->u[3] != id[3] || p->g[1] != id[5] || p->g[3] != id[7]) p->pdeathsig = 0;
			memcpy(p->u, id, sizeof p->u);
			memcpy(p->g, id + 4, sizeof p->g);
		}
		else if (p) r = (long)((uint64_t)(p->u[1] & 0x7fffffffu) << 32 | p->g[1]);
		pthread_mutex_unlock(&sl);
		return r;
	}
	case K_SETGROUPS: {
		pthread_mutex_lock(&sl);
		struct kproc *p = find(caller);
		if (p) {
			p->ngroups = m->a > LX_NGROUPS_SHOWN ? LX_NGROUPS_SHOWN : (int)m->a;
			memcpy(p->groups, m->d, sizeof p->groups);
		}
		pthread_mutex_unlock(&sl);
		return p ? 0 : -3;
	}
	case K_PROCINFO: return srv_procinfo((int)m->a, (int)m->b, fd_out);
	case K_PROCDBG: return srv_procdbg((int)m->a, fd_out);
	case K_SOCKOP: {  // bind (a = 0) / connect (a = 1) the caller's socket to the host address in d
		if (fd_in < 0 || m->b <= 0 || m->b > (int64_t)sizeof m->d) return -22;
		int v = m->a ? connect(fd_in, (struct sockaddr *)m->d, (socklen_t)m->b) : bind(fd_in, (struct sockaddr *)m->d, (socklen_t)m->b);
		return v ? lx_err(errno) : 0;
	}
	case K_MOUNT: return lx_mnt_op(0, (uint64_t)m->a, (const char *)m->d, fd_out);
	case K_PLACE: {
		struct lx_place k;
		memcpy(&k, m->d, sizeof k);
		return srv_place(&k);
	}
	case K_UMOUNT: return lx_mnt_op(1, (uint64_t)m->a, (const char *)m->d, fd_out);
	case K_MNTINFO: return lx_mnt_op(2, (uint64_t)m->a, NULL, fd_out);
	case K_CG: return lx_cg_op((int)m->a, caller, (int)m->b, (char *)m->d, fd_out);
	}
	return -38;
}

static uint8_t *file_data(int fd, size_t *n) {  // all of a file
	struct stat st;
	uint8_t *b = fstat(fd, &st) || st.st_size > 64 << 20 ? NULL : malloc((size_t)st.st_size + 1);
	if (b && pread(fd, b, (size_t)st.st_size, 0) != (ssize_t)st.st_size) free(b), b = NULL;
	*n = b ? (size_t)st.st_size : 0;
	return b;
}

// What host process h says about itself
static void host_says(struct host *h, const struct kmsg *m) {
	struct job *j = NULL;
	int pid = (int)m->a, quit = 0, n = 0, big = -1;
	pthread_mutex_lock(&sl);
	switch (m->type) {
	case K_HOST:
		h->hpid = pid;
		unfit = 0;
		if (h->state == H_NEW) h->state = H_READY;
		break;
	case K_EXITED: {  // its guest: b: wait status, d: exit signal, CPU time. Free first: the parent may fork again at once
		struct kproc *p = find(pid);
		int32_t xsig;
		memcpy(&xsig, m->d, sizeof xsig);
		if (p && p->xsig != 17) p->xsig = (uint8_t)xsig;  // an exec made it SIGCHLD; an adopted child stays SIGCHLD
		if (h->pid == pid) h->pid = 0;
		if (h->state < H_LEAVING) h->state = H_ENDING;
		h->since = mono_ns();
		break;
	}
	case K_IDLE: {  // a: ready for another
		struct stat st;
		h->runs++;
		if (h->state < H_LEAVING) h->state = m->a ? H_READY : H_LEAVING;
		for (int i = 0; i < nhosts; i++) n += free_host(hosts[i]);
		if (free_host(h) && n > 4 * lxk_cfg->spares) h->state = H_LEAVING, quit = 1;
		else if (!h->pid && h->img >= 0 && !fstat(h->img, &st) && st.st_size > 8 << 20) big = h->img, h->img = -1;
		break;
	}
	case K_NOFIT:  // the guest's memory cannot lie where it has to there: another one, and the file goes with it
		j = h->job;
		h->job = NULL, h->pid = 0;
		if (h->img >= 0) close(h->img), h->img = -1;
		break;
	}
	pthread_mutex_unlock(&sl);
	if (big >= 0) close(big);
	uint64_t cpu[3];
	memcpy(cpu, m->d + 8, sizeof cpu);
	if (m->type == K_EXITED) proc_die(pid, (int)m->b, cpu), srv_gone(h->slot);  // and vfork children on it
	if (quit) hsend(h, &(struct kmsg){.type = K_QUIT}, NULL, 0, 1000);
	if (j && (pid = j->pid, job_give(j, NULL))) proc_die(pid, 9, NULL);
}

static void *serve(void *arg) {
	struct host *h = arg;
	uint8_t *more = malloc(KBIG);
	int got[LX_MAXFD + KFDS], ngot = 0;  // descriptors for the next K_SPAWN
	int sent = -1;                       // the socket in the last answer, until the client has it
	struct kmsg m;
	struct kevent ev;
	EV_SET(&ev, h->push, EVFILT_READ, EV_ADD | EV_ONESHOT, 0, 0, h);
	kevent(wkq, &ev, 1, NULL, 0, NULL);
	while (more) {
		int in[KFDS], nin = 0, fd = -1;
		size_t len;
		long r = 0;
		if (krecv(h->req, &m, in, &nin, more, &len) || m.type == K_GONE) break;
		switch (m.type) {
		case K_GOTSOCK: if (sent >= 0) close(sent); sent = -1; break;
		case K_UNHOLD: unhold_sock((uint64_t)m.a); break;
		case K_PTYGONE: lx_tty_slaves_check(); break;
		case K_HOST: case K_EXITED: case K_IDLE: case K_NOFIT: host_says(h, &m); break;
		case K_FDS: case K_SPAWN:  // a: pid, d: exec, exit signal. The image follows, or is a file, the last descriptor
			if (ngot + nin > LX_MAXFD + KFDS) break;
			memcpy(got + ngot, in, sizeof *in * (size_t)nin);
			ngot += nin, nin = 0;
			if (m.type == K_FDS) break;
			if (!len && ngot) in[nin++] = got[--ngot];
			uint8_t *data = nin ? file_data(in[0], &len) : malloc(len);
			int *fds = malloc(sizeof *fds * (size_t)(ngot + 1));
			if (data && !nin) memcpy(data, more, len);
			if (fds) memcpy(fds, got, sizeof *fds * (size_t)ngot);
			if (data && fds) r = srv_spawn((int)m.a, m.d[0], (int8_t)m.d[1], data, len, fds, ngot);
			else { free(data), free(fds), r = -12; while (ngot) close(got[--ngot]); }
			ngot = 0;
			break;
		case K_SETINFO: {
			uint8_t *f = nin ? file_data(in[0], &len) : NULL;
			r = srv_info((int)m.c, (int)m.a, f ? f : more, len);
			free(f);
			break;
		}
		// shortcut: a connect here holds up this process's requests until it completes (unix: immediate or
		// ECONNREFUSED/EAGAIN, so short)
		default: r = srv_handle(&m, h->slot, nin ? in[0] : -1, &fd);
		}
		while (nin) close(in[--nin]);
		int sock = m.id && fd >= 0 && lx_sock_so(fd);
		m.type = sock ? K_REPLYSOCK : K_REPLY;
		m.a = r;
		m.c = atomic_load(&h->npush);
		if (m.id) ksend(h->req, &m, &fd, fd >= 0, NULL, 0);  // (0: a message that wants no answer)
		if (sock) sent = fd; else if (fd >= 0) close(fd);
	}
	free(more);
	if (sent >= 0) close(sent);
	while (ngot) close(got[--ngot]);
	pthread_mutex_lock(&h->wl);  // nobody is still sending it a job, and nobody will
	close(h->push), close(h->peer);
	h->push = h->peer = -1;
	pthread_mutex_unlock(&h->wl);
	pthread_mutex_lock(&sl);
	struct job *j = h->job;
	h->job = NULL, h->state = H_LEAVING;
	int pid = j ? j->pid : 0, again = !h->hpid && unfit++ < 20;
	pthread_mutex_unlock(&sl);
	if (again) more_hosts();
	if (j && job_give(j, NULL)) proc_die(pid, 9, NULL);
	srv_gone(h->slot);
	pthread_mutex_lock(&sl);
	hosts[h->slot] = NULL;
	pthread_mutex_unlock(&sl);
	close(h->req);
	if (h->img >= 0) close(h->img);  // (a fork for it that is under way has its own descriptor)
	return NULL;
}

void lx_kernel_server_init(void) {
	is_server = 1;
	kfd = -1;
	pthread_mutex_lock(&sl);
	memset(uts, 0, sizeof uts);
	strcpy(uts[0], "fairyland");
	strcpy(uts[1], "(none)");
	while (npts) pt_remove(&pts[0]);
	for (int i = 0; i < nprocs; i++) { if (!procs[i].zombie) lx_sysv_exit(procs[i].pid), lx_plk_exit(procs[i].pid); kfree(&procs[i]); }
	nprocs = 0;  // a previous guest tree in this process: its stragglers go on without entries, their host processes stay
	kfree(&init_proc);
	init_proc = (struct kproc){.pid = 1, .pgid = 1, .sid = 1, .conn = -3, .comm = "init", .start_ns = mono_ns()};
	static const char *const str[4] = {"", "/", "/sbin/init", ""};  // exe, cwd, cmdline, environ
	for (int i = 0; i < 4; i++)
		if (*str[i] && (init_proc.str[i] = strdup(str[i]))) init_proc.len[i] = (uint32_t)strlen(str[i]) + 1;
	if (wkq < 0) {
		wkq = kqueue();
		pthread_t th;
		pthread_attr_t at;
		pthread_attr_init(&at);
		pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
		pthread_create(&th, &at, watcher, NULL);
		pthread_attr_destroy(&at);
	}
	pthread_mutex_unlock(&sl);
	struct rlimit rl;  // four descriptors for each host process, and those on their way to one
	if (!getrlimit(RLIMIT_NOFILE, &rl) && rl.rlim_cur < 10240) {
		rl.rlim_cur = rl.rlim_max < 10240 ? rl.rlim_max : 10240;
		setrlimit(RLIMIT_NOFILE, &rl);
	}
	places_init();
	if (lxk_cfg->start && lxk_cfg->spares) more_hosts();
	lx_ppid = 1;
	lx_pid = srv_alloc(1, 0, -1, 0);
	lx_mnt_server_init(lxk_cfg->root);
	lx_tty_set_pgrp(lx_pid);
}

// ---- client: a host process ----
static pthread_mutex_t rl = PTHREAD_MUTEX_INITIALIZER;  // one request at a time: what comes next on kfd is its answer
static _Atomic uint32_t heard;  // the server's messages dealt with
static int hello_pt;            // the answer to our hello (lk_traced)
static uint32_t hello_opts;
static int starting;            // a guest process is, and has not said hello
static struct lx_job next_job;
static int quit;
static dispatch_semaphore_t jobs;

static void *procdbg(void *arg) {  // K_PROCDBG: off the reader thread, which must stay free
	int fd = (int)(intptr_t)arg;
	fcntl(fd, F_SETNOSIGPIPE, 1);  // the asker may give up (timeout) and close its end
	FILE *f = fdopen(fd, "w");
	if (f) { lx_proc_dbg(f); fclose(f); } else close(fd);
	return NULL;
}

static int recv_all(int s, void *p, size_t n) {
	while (n) {
		ssize_t k = recv(s, p, n, MSG_WAITALL);
		if (k < 0 && errno == EINTR) continue;
		if (k <= 0) return -1;
		p = (char *)p + k, n -= (size_t)k;
	}
	return 0;
}

static void *reader(void *arg) {  // what the server says by itself. It asks nothing of the server: nobody would hear the answer
	int s = (int)(intptr_t)arg, *fds = NULL, nfd = 0;
	struct kmsg m;
	int in[KFDS], nin;
	for (; !krecv(s, &m, in, &nin, NULL, NULL); atomic_fetch_add(&heard, 1)) {
		int fd = nin ? in[0] : -1;
		switch (m.type) {
		case K_SIGNAL: {
			if (m.a == 18) lx_signal_cont_gen((uint32_t)m.c);
			struct lk_sinfo si;
			memcpy(&si, m.d, sizeof si);
			lx_signal_remote((int)m.a, &si);
			break;
		}
		case K_RLSET: {
			struct lx_rlim v;
			memcpy(&v, m.d, sizeof v);
			if (m.b == lx_pid) lx_rlimit_remote((int)m.a, &v);
			break;
		}
		case K_PTON: {
			lx_pt_on((int)m.a, (int)m.b, (uint32_t)m.c);
			struct kmsg on = {.type = K_PTRACE, .a = LX_PT_ON, .b = m.a, .c = lx_pid};
			ksend(kfd, &on, NULL, 0, NULL, 0);
			break;
		}
		case K_PTOFF: lx_pt_off((int)m.a); break;
		case K_PTINTR: lx_pt_interrupt((int)m.a); break;
		case K_CHLD: lx_child_event((int)m.a, (int)m.b, (int)m.c, m.d[0]); break;
		case K_NICED: if (m.b == lx_pid) lx_nice_set((int)m.a); break;
		case K_ROMNT: atomic_store(&lx_ro_mounts, (int)m.a); break;
		case K_PPID: if (m.b == lx_pid) { lx_ppid = (int)m.a; lx_signal_cont_gen((uint32_t)m.c); } break;
		case K_PROCDBG: {
			pthread_t th;
			pthread_attr_t at;
			pthread_attr_init(&at);
			pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
			if (fd >= 0 && pthread_create(&th, &at, procdbg, (void *)(intptr_t)fd)) close(fd);
			pthread_attr_destroy(&at);
			break;
		}
		case K_FDS: case K_JOB:
			fds = realloc(fds, sizeof *fds * (size_t)(nfd + nin + 1));
			if (!fds) _exit(1);
			memcpy(fds + nfd, in, sizeof *in * (size_t)nin);
			nfd += nin;
			if (m.type == K_FDS) break;
			next_job = (struct lx_job){(int)m.a, malloc((size_t)m.b + 1), (size_t)m.b, fds, nfd};
			if (!next_job.data || recv_all(s, next_job.data, (size_t)m.b)) _exit(1);
			fds = NULL, nfd = 0;
			dispatch_semaphore_signal(jobs);
			break;
		case K_QUIT:
			quit = 1;
			dispatch_semaphore_signal(jobs);
			break;
		}
	}
	_exit(0);  // the server is gone, and with it all that a guest could ask for
}

// The server's messages from before its answer come first, as if there were one queue: SIGCHLD is pending when wait4
// returns, a signal when the kill that sent it does.
static void catch_up(uint32_t n) {
	for (int i = 0; (int32_t)(atomic_load(&heard) - n) < 0; i++) if (i < 100) sched_yield(); else usleep(20);
}

// A request, and its answer in *m. fds are sent along, not consumed; so is `more`
static long ask(struct kmsg *m, const int *fds, int nfd, const void *more, size_t len, int *fd_out) {
	static uint32_t id;  // under rl
	int got[KFDS], n = 0, e;
	m->c = lx_getpid();
	if (fd_out) *fd_out = -1;
	if (is_server) {
		int fd;
		long r = srv_handle(m, -1, nfd ? fds[0] : -1, &fd);
		if (fd_out) *fd_out = fd; else if (fd >= 0) close(fd);
		return r;
	}
	if (kfd < 0) return -38;
	pthread_mutex_lock(&rl);
	if (!++id) id = 1;  // 0: a message without an answer
	for (e = 0; nfd > KFDS && !e; fds += KFDS, nfd -= KFDS) e = ksend(kfd, &(struct kmsg){.type = K_FDS}, fds, KFDS, NULL, 0);
	m->id = id;
	e = e || ksend(kfd, m, fds, nfd, more, len) || krecv(kfd, m, got, &n, NULL, NULL);
	if (!e && m->type == K_REPLYSOCK) ksend(kfd, &(struct kmsg){.type = K_GOTSOCK}, NULL, 0, NULL, 0);
	pthread_mutex_unlock(&rl);
	if (e) return -5;
	if (fd_out && n) *fd_out = got[--n];
	while (n) close(got[--n]);
	catch_up((uint32_t)m->c);
	return m->a;
}
static long request_fd(struct kmsg *m, int fd_in, int *fd_out) { return ask(m, &fd_in, fd_in >= 0, NULL, 0, fd_out); }
static long request(struct kmsg *m, int *fd_out) { return ask(m, NULL, 0, NULL, 0, fd_out); }
static void tell(struct kmsg *m, const void *more, size_t len) {  // from a client, no answer wanted
	m->id = 0;
	if (kfd >= 0) ksend(kfd, m, NULL, 0, more, len);
}

// In a new host process: sock is what lxk_config.start was given. -1: it can run no guest (something of the host's lies
// where the guests' memory has to be: another process has another layout)
int lk_connect(int sock) {
	struct kmsg m;
	int in[KFDS], n = 0, room = KQUEUE;
	is_server = 0;
	fcntl(sock, F_SETFD, FD_CLOEXEC);
	if (krecv(sock, &m, in, &n, NULL, NULL) || m.type != K_WELCOME || n < 1) return -1;
	kfd = in[0];
	void *t = n > 1 ? mmap(NULL, LX_NPLACE * sizeof *lx_places, PROT_READ, MAP_SHARED, in[1], 0) : MAP_FAILED;
	if (t != MAP_FAILED) lx_places = t;
	if (n > 1) close(in[1]);
	setsockopt(kfd, SOL_SOCKET, SO_SNDBUF, &room, sizeof room);
	atomic_store(&heard, 1);
	if (lx_vm_init((uint64_t)m.a, (uint64_t)(m.b - m.a))) {
		LOG("[lxk] arena %#llx not available in process %d", (unsigned long long)m.a, getpid());
		return -1;
	}
	jobs = dispatch_semaphore_create(0);
	pthread_t th;
	pthread_attr_t at;
	pthread_attr_init(&at);
	pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
	int e = pthread_create(&th, &at, reader, (void *)(intptr_t)sock);
	pthread_attr_destroy(&at);
	if (!e) tell(&(struct kmsg){.type = K_HOST, .a = getpid()}, NULL, 0);
	return e ? -1 : 0;
}

int lk_next_job(struct lx_job *j) {  // waits. -1: this process is not needed any more
	dispatch_semaphore_wait(jobs, DISPATCH_TIME_FOREVER);
	*j = next_job;
	starting = 1;
	return quit ? -1 : 0;
}
void lk_nofit(int pid) { tell(&(struct kmsg){.type = K_NOFIT, .a = pid}, NULL, 0); }

void lk_hello(int pid, const uint64_t used[2]) {  // from here on guest pid takes signals
	struct kmsg m = {.type = K_HELLO, .a = pid};
	struct hello h;
	memcpy(m.d, used, 2 * sizeof *used);
	long r = request(&m, NULL);
	starting = 0;
	hello_pt = r ? 0 : (int)m.b;
	memcpy(&h, m.d, sizeof h);
	hello_opts = h.opts;
	if (r) return;
	atomic_store(&lx_ro_mounts, h.ro_mounts);
	lx_nice_set(h.nice);
	lx_ppid = h.ppid;
	lx_signal_cont_gen(h.contgen);
}
int lk_traced(uint32_t *opts) { *opts = hello_opts; return hello_pt; }

uint64_t lk_place(const struct lx_place *k) {
	struct kmsg m = {.type = K_PLACE};
	memcpy(m.d, k, sizeof *k);
	long r = request(&m, NULL);
	return r > 0 ? (uint64_t)r : 0;
}

void lk_exited(int pid, int ws, int xsig, const uint64_t cpu[3]) {
	struct kmsg m = {.type = K_EXITED, .a = pid, .b = ws};
	int32_t x = xsig;
	memcpy(m.d, &x, sizeof x);
	memcpy(m.d + 8, cpu, 3 * sizeof *cpu);
	tell(&m, NULL, 0);
}
void lk_idle(int ok) { tell(&(struct kmsg){.type = K_IDLE, .a = ok}, NULL, 0); }

// ---- API (local in the server, a round trip elsewhere) ----
int lk_alloc_pid(int kind, int sibling) { struct kmsg m = {.type = K_ALLOC, .a = kind, .b = sibling}; return (int)request(&m, NULL); }
long lk_setpgid(int pid, int pgid) { struct kmsg m = {.type = K_SETPGID, .a = pid, .b = pgid}; return request(&m, NULL); }
long lk_getpgid(int pid) { struct kmsg m = {.type = K_GETPGID, .a = pid}; return request(&m, NULL); }
long lk_setsid(void) { struct kmsg m = {.type = K_SETSID}; return request(&m, NULL); }
long lk_getsid(int pid) { struct kmsg m = {.type = K_GETSID, .a = pid}; return request(&m, NULL); }
long lk_kill(int pid, int sig) { struct kmsg m = {.type = K_KILL, .a = pid, .b = sig}; return request(&m, NULL); }
long lk_sigqueue(int pid, int sig, const struct lk_sinfo *si) {
	struct kmsg m = {.type = K_KILL, .a = pid, .b = sig};
	struct lk_sinfo s = *si;
	s.set = 1;
	memcpy(m.d, &s, sizeof s);
	return request(&m, NULL);
}
long lk_pidfd(int pid, int *fd_out) { struct kmsg m = {.type = K_PIDFD, .a = pid}; return request(&m, fd_out); }
// A pid for a fork, and the file its memory is to go through (srv_image)
int lk_alloc_fork(int sibling, int *img) { struct kmsg m = {.type = K_ALLOC, .b = sibling}; return (int)request(&m, img); }
// Process pid starts from an image (process.c) and descriptors, which stay the caller's
long lk_spawn(int pid, int exec, int xsig, const void *data, size_t len, const int *fds, int nfd) {
	if (is_server) {
		int *d = malloc(sizeof *d * (size_t)(nfd + 1)), n = 0;
		void *copy = malloc(len);
		if (!d || !copy) { free(d), free(copy); return -12; }
		memcpy(copy, data, len);
		while (n < nfd && (d[n] = fcntl(fds[n], F_DUPFD_CLOEXEC, 3)) >= 0) n++;
		if (n == nfd) return srv_spawn(pid, exec, xsig, copy, len, d, n);
		while (n) close(d[--n]);
		free(d), free(copy);
		return -24;
	}
	struct kmsg m = {.type = K_SPAWN, .a = pid, .d = {(uint8_t)exec, (uint8_t)xsig}};
	if (len <= KBIG) return ask(&m, fds, nfd, data, len, NULL);
	int all[LX_MAXFD + 2], f = lx_proc_tmp();  // too long for a message: in a file, the last descriptor
	if (f < 0) return f;
	memcpy(all, fds, sizeof *fds * (size_t)nfd);
	all[nfd] = f;
	long r = pwrite(f, data, len, 0) == (ssize_t)len ? ask(&m, all, nfd + 1, NULL, 0, NULL) : -28;
	close(f);
	return r;
}
long lk_peerpid(int hpid) { struct kmsg m = {.type = K_PEERPID, .a = hpid}; return request(&m, NULL); }
// Before fd (a socket, so = lx_sock_so) is sent to another process, and once that has it, or the sending failed
long lk_hold(int fd, uint64_t so) { struct kmsg m = {.type = K_HOLD, .a = (int64_t)so}; return request_fd(&m, fd, NULL); }
void lk_unhold(uint64_t so) {
	struct kmsg m = {.type = K_UNHOLD, .a = (int64_t)so};
	if (is_server) unhold_sock(so); else tell(&m, NULL, 0);
}
void lk_regsock(uint64_t so) { struct kmsg m = {.type = K_REGSOCK, .a = (int64_t)so}; request(&m, NULL); }
long lk_sockpid(uint64_t so) { struct kmsg m = {.type = K_SOCKPID, .a = (int64_t)so}; return request(&m, NULL); }
void lk_setcred(void) {
	struct kmsg m = {.type = K_SETCRED};
	memcpy(m.d, lx_cred.u, sizeof lx_cred.u);
	memcpy(m.d + sizeof lx_cred.u, lx_cred.g, sizeof lx_cred.g);
	request(&m, NULL);
}
// -> euid << 32 | egid of process pid, or -3 (ESRCH)
long lk_getcred(int pid) { struct kmsg m = {.type = K_GETCRED, .a = pid}; return request(&m, NULL); }
void lk_setgroups(const uint32_t *list, int n) {
	struct kmsg m = {.type = K_SETGROUPS, .a = n};
	_Static_assert(LX_NGROUPS_SHOWN * 4 <= sizeof m.d, "kmsg");
	memcpy(m.d, list, (size_t)(n < LX_NGROUPS_SHOWN ? n : LX_NGROUPS_SHOWN) * sizeof *list);
	request(&m, NULL);
}
void lk_exit(int pid) { struct kmsg m = {.type = K_EXIT, .a = pid}; request(&m, NULL); }
void lk_die(int pid, int ws) { struct kmsg m = {.type = K_DIE, .a = pid, .b = ws}; request(&m, NULL); }
long lk_wait(int pid, int options, int discard, struct lk_wstat *w) {
	struct kmsg m = {.type = K_WAIT, .a = pid, .b = options};
	m.d[0] = discard != 0;
	long r = request(&m, NULL);
	memcpy(w, m.d, sizeof *w);
	return r;
}
void lk_reap(int pid) {  // no answer wanted: the reader thread sends it, and could not receive one
	struct kmsg m = {.type = K_REAP, .a = pid, .c = lx_pid};
	tell(&m, NULL, 0);
}
void lk_uts(char names[2][65]) {
	struct kmsg m = {.type = K_UTS, .a = -1};
	request(&m, NULL);
	memcpy(names, m.d, 130);
}
void lk_uts_set(int which, const char *s, size_t n) {
	struct kmsg m = {.type = K_UTS, .a = which, .b = (int64_t)n};
	memcpy(m.d, s, n);
	request(&m, NULL);
}
long lk_rlimit(int pid, int res, const struct lx_rlim *nw, struct lx_rlim *old) {
	struct kmsg m = {.type = K_RLIMIT, .a = pid, .b = res};
	uint64_t d[3] = {nw != NULL, nw ? nw->cur : 0, nw ? nw->max : 0};
	memcpy(m.d, d, sizeof d);
	long r = request(&m, NULL);
	if (!r && old) memcpy(old, m.d, sizeof *old);
	return r;
}
long lk_rlimits(int pid, struct lx_rlim *out) {
	struct kmsg m = {.type = K_RLIMITS, .a = pid};
	long r = request(&m, NULL);
	if (!r) memcpy(out, m.d, LX_RLIM_N * sizeof *out);
	return r;
}
long lk_ptrace(int op, int tid, long arg, int fd_in) {
	struct kmsg m = {.type = K_PTRACE, .a = op, .b = tid};
	memcpy(m.d, &arg, sizeof arg);
	int fd = -1;
	long r = request_fd(&m, fd_in, &fd);
	if (op == LX_PT_GET && !r) return fd >= 0 ? fd : -3;
	if (fd >= 0) close(fd);
	return r;
}
long lk_nice(int which, int who, int set, int nice) {
	struct kmsg m = {.type = K_NICE, .a = which, .b = who, .d = {set != 0, (uint8_t)(int8_t)nice, lx_capable(CAP_SYS_NICE)}};
	return request(&m, NULL);
}
long lk_oom(int pid, int set, int v) {
	struct kmsg m = {.type = K_OOM, .a = pid, .b = v, .d = {lx_capable(CAP_SYS_RESOURCE), set != 0}};  // (.c is request's)
	return request(&m, NULL);
}
long lk_prctl(int op, int arg) { struct kmsg m = {.type = K_PRCTL, .a = op, .b = arg}; return request(&m, NULL); }
long lk_stopped(int sig, uint32_t gen) { struct kmsg m = {.type = K_STOPPED, .a = sig, .b = gen}; return request(&m, NULL); }
long lk_ttycheck(int id, int op, int shielded, uint8_t mode[3]) {
	struct kmsg m = {.type = K_TTYCHK, .a = id, .b = op | (shielded != 0) << 2};
	long r = request(&m, NULL);
	if (mode && !r) memcpy(mode, m.d, 3);
	return r;
}
long lk_sockop(int connect_, int fd, const void *addr, unsigned len) {
	struct kmsg m = {.type = K_SOCKOP, .a = connect_, .b = len};
	if (len > sizeof m.d) return -36;
	memcpy(m.d, addr, len);
	return request_fd(&m, fd, NULL);
}
long lk_procinfo(int pid, int full, int *fd_out) { struct kmsg m = {.type = K_PROCINFO, .a = pid, .b = full}; return request(&m, fd_out); }

long lk_procdbg(int pid, int *fd_out) { struct kmsg m = {.type = K_PROCDBG, .a = pid}; return request(&m, fd_out); }

long lk_setinfo(int what, const void *data, size_t len) {
	if (is_server) return srv_info(lx_getpid(), what, data, len);
	struct kmsg m = {.type = K_SETINFO, .a = what, .c = lx_getpid()};
	if (len <= KBIG && starting) { tell(&m, data, len); return 0; }  // the hello's answer will say that it is there
	if (len <= KBIG) return ask(&m, NULL, 0, data, len, NULL);
	int f = lx_proc_tmp();
	if (f < 0) return f;
	long r = pwrite(f, data, len, 0) == (ssize_t)len ? request_fd(&m, f, NULL) : -28;
	close(f);
	return r;
}

long lk_tty(int id, unsigned long req, void *arg, size_t len) {
	struct kmsg m = {.type = K_TTY, .a = (int64_t)req, .b = id};
	if (len > sizeof m.d) return -22;
	memcpy(m.d, arg, len);
	long r = request(&m, NULL);
	memcpy(arg, m.d, len);
	return r;
}

void lk_pty_gone(void) {
	struct kmsg m = {.type = K_PTYGONE};
	if (is_server) lx_tty_slaves_check(); else tell(&m, NULL, 0);
}
long lk_pty(int op, int id, int *fd_out) { struct kmsg m = {.type = K_PTY, .a = op, .b = id}; return request(&m, fd_out); }

long lk_drm_present(int fd, const uint32_t geo[5]) {
	struct kmsg m = {.type = K_DRM};
	memcpy(m.d, geo, 5 * sizeof *geo);
	return request_fd(&m, fd, NULL);
}

long lk_drm_size(void) { struct kmsg m = {.type = K_DRMSIZE}; return request(&m, NULL); }

static long call_ipc(int type, struct lx_ipc *q, int fd_in, int *fd_out) {
	struct kmsg m = {.type = (uint32_t)type};
	memcpy(m.d, q, sizeof *q);
	long r = request_fd(&m, fd_in, fd_out);
	memcpy(q, m.d, sizeof *q);
	return r;
}
long lk_sysv(struct lx_ipc *q, int fd_in, int *fd_out) { return call_ipc(K_SYSV, q, fd_in, fd_out); }
long lk_plk(struct lx_ipc *q, int fd_in) { return call_ipc(K_PLK, q, fd_in, NULL); }
long lk_events(struct lx_ipc *q, int fd_in, int *fd_out) { return call_ipc(K_EVENTS, q, fd_in, fd_out); }
void lk_events_post(const struct lx_ipc *q) {  // no answer wanted
	struct kmsg m = {.type = K_EVENTS, .c = lx_getpid()};
	memcpy(m.d, q, sizeof *q);
	if (is_server) lx_events_server((struct lx_ipc *)m.d, -1, NULL); else tell(&m, NULL, 0);
}
long lk_snd(struct lx_ipc *q, int fd_in, int *fd_out) { return call_ipc(K_SND, q, fd_in, fd_out); }

long lk_uevent(int route, int *fd_out) { struct kmsg m = {.type = K_UEVENT, .a = route}; return request(&m, fd_out); }
void lk_nl_kick(void) { struct kmsg m = {.type = K_NLKICK}; request(&m, NULL); }

long lk_input(int n, int *fd_out) { struct kmsg m = {.type = K_INPUT, .a = n}; return request(&m, fd_out); }

long lx_drm_present_local(int fd, const uint32_t geo[5]) {
	lx_screen_off = !geo[0];
	if (lxk_cfg && lxk_cfg->present) lxk_cfg->present(lxk_cfg, fd, geo[0], geo[1], geo[2], geo[3], geo[4]);
	return 0;
}

int lk_is_server(void) { return is_server; }

// From the tty (server only): signal / EOF to the foreground process group.
void lk_tty_signal(int pgrp, int sig) { srv_kill(0, -pgrp, sig, K_SIGNAL, NULL); }  // -pid: that process only

// ---- mount.c helpers (server-side procs[] access; never call back into mount.c while holding sl) ----
int lx_kproc_cg_count(int cg_id) {
	pthread_mutex_lock(&sl);
	int c = 0;
	for (int i = 0; i < nprocs; i++) if (procs[i].cg_id == cg_id && !procs[i].zombie) c++;
	pthread_mutex_unlock(&sl);
	return c;
}

void lx_kproc_ro_mounts(int n) {
	struct kmsg m = {.type = K_ROMNT, .a = n};
	pthread_mutex_lock(&sl);
	atomic_store(&lx_ro_mounts, n);
	for (int i = 0; i < nhosts; i++) if (hosts[i]) hsend(hosts[i], &m, NULL, 0, 1);
	pthread_mutex_unlock(&sl);
}

int lx_kproc_get_cg(int pid) {
	pthread_mutex_lock(&sl);
	struct kproc *p = find(pid);
	int r = p && p != &init_proc ? p->cg_id : -1;
	pthread_mutex_unlock(&sl);
	return r;
}

int lx_kproc_set_cg(int pid, int cg_id) {
	pthread_mutex_lock(&sl);
	struct kproc *p = find(pid);
	if (p && (p->zombie || p->dying || p == &init_proc)) p = NULL;
	int old = p ? p->cg_id : -1;
	if (p) p->cg_id = cg_id;
	pthread_mutex_unlock(&sl);
	return old;
}

void lx_kproc_write_cg_pids(int cg_id, FILE *f) {
	pthread_mutex_lock(&sl);
	for (int i = 0; i < nprocs; i++) if (procs[i].cg_id == cg_id && !procs[i].zombie) fprintf(f, "%d\n", procs[i].pid);
	pthread_mutex_unlock(&sl);
}

void lx_kproc_kill_cg_pids(const int *ids, int nids, int sig) {
	pthread_mutex_lock(&sl);
	for (int i = 0; i < nprocs; i++)
		for (int j = 0; j < nids; j++)
			if (procs[i].cg_id == ids[j]) { deliver(&procs[i], K_SIGNAL, sig, NULL); break; }
	pthread_mutex_unlock(&sl);
}

// ---- mount.c client API ----
long lk_mount(const char *source, const char *target, const char *fstype, uint64_t flags, const char *opts) {
	struct kmsg m = {.type = K_MOUNT, .a = (int64_t)flags};
	size_t tl = strlen(target) + 1, fl = strlen(fstype) + 1, sl_ = strlen(source) + 1, ol = strlen(opts) + 1;
	if (tl + fl + sl_ + ol > sizeof m.d) return -36;  // ENAMETOOLONG
	char *p = (char *)m.d;
	memcpy(p, target, tl); p += tl;
	memcpy(p, fstype, fl); p += fl;
	memcpy(p, source, sl_); p += sl_;
	memcpy(p, opts, ol);
	return request(&m, NULL);
}

long lk_umount(const char *target, int flags) {
	struct kmsg m = {.type = K_UMOUNT, .a = flags};
	if (snprintf((char *)m.d, sizeof m.d, "%s", target) >= (int)sizeof m.d) return -36;
	return request(&m, NULL);
}

long lk_mntinfo(int mountinfo, int *fd_out) {
	struct kmsg m = {.type = K_MNTINFO, .a = mountinfo};
	return request(&m, fd_out);
}

long lk_cg(int op, int pid, char *path, int *fd_out) {
	struct kmsg m = {.type = K_CG, .a = op, .b = pid};
	if (snprintf((char *)m.d, sizeof m.d, "%s", path ? path : "") >= (int)sizeof m.d) return -36;
	long r = request(&m, fd_out);
	if (!r && op == LX_CG_PIDPATH && path) snprintf(path, 256, "%s", (char *)m.d);
	return r;
}

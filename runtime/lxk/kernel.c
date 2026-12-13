// Kernel server: process-wide state that spans guest processes. It lives in the root process (the one that called
// lxk_run: the iOS app, lxkrun on macOS); every other guest process is a client over an AF_UNIX datagram socket it
// got at spawn. The server owns guest pids (virtual: a vfork child needs its pid before its process exists),
// process groups and sessions, kill across processes, and the tty (termios, window size, foreground group): ^C,
// ^D and SIGWINCH go to the foreground process group wherever its processes run.
#include "lxk.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include <stdio.h>

int lx_pid;                 // this guest process's pid
static int is_server, kfd = -1;

enum { K_REPLY = 1, K_SIGNAL, K_TTYEOF, K_ALLOC, K_HELLO, K_NEWCONN, K_SETPGID, K_GETPGID, K_SETSID, K_GETSID,
       K_KILL, K_TTY, K_EXIT, K_PENDING, K_SOCKOP, K_PTY, K_DRM, K_INPUT, K_DRMSIZE, K_PEERPID };
struct kmsg { uint32_t type, id; int64_t a, b, c; uint8_t d[256]; };  // d: tty ioctl data, a sockaddr

static int ksend(int s, const struct kmsg *m, int fd) {
	struct iovec iov = {(void *)m, sizeof *m};
	union { struct cmsghdr h; char buf[CMSG_SPACE(sizeof(int))]; } u;
	struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1};
	if (fd >= 0) {
		msg.msg_control = u.buf;
		msg.msg_controllen = sizeof u.buf;
		struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
		cm->cmsg_level = SOL_SOCKET; cm->cmsg_type = SCM_RIGHTS; cm->cmsg_len = CMSG_LEN(sizeof(int));
		memcpy(CMSG_DATA(cm), &fd, sizeof fd);
	}
	ssize_t k;
	do k = sendmsg(s, &msg, 0); while (k < 0 && errno == EINTR);
	return k == (ssize_t)sizeof *m ? 0 : -1;
}

static _Thread_local int kerr;
static _Thread_local ssize_t klen;
static int krecv(int s, struct kmsg *m, int *fd) {
	struct iovec iov = {m, sizeof *m};
	union { struct cmsghdr h; char buf[CMSG_SPACE(sizeof(int))]; } u;
	struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = u.buf, .msg_controllen = sizeof u.buf};
	ssize_t k;
	do k = recvmsg(s, &msg, 0); while (k < 0 && errno == EINTR);
	if (k != (ssize_t)sizeof *m) { kerr = k < 0 ? errno : 0; klen = k; return -1; }
	if (fd) *fd = -1;
	struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
	if (cm && cm->cmsg_type == SCM_RIGHTS) {
		int got;
		memcpy(&got, CMSG_DATA(cm), sizeof got);
		fcntl(got, F_SETFD, FD_CLOEXEC);
		if (fd) *fd = got; else close(got);
	}
	return 0;
}

// ---- server ----
// conn: -1 = the root process itself, -2 = its process is starting (signals wait in `queued` until it connects)
struct kproc { int pid, ppid, pgid, sid, conn, hpid; uint64_t queued; };  // hpid: host process (HELLO / root), 0 unknown
static struct kproc *procs;
static int nprocs, capprocs, next_pid = 100;
static pthread_mutex_t sl = PTHREAD_MUTEX_INITIALIZER;

static struct kproc *find(int pid) {
	for (int i = 0; i < nprocs; i++) if (procs[i].pid == pid) return &procs[i];
	return NULL;
}

static int srv_alloc(int ppid, int thread, int conn) {
	pthread_mutex_lock(&sl);
	int pid = next_pid++;
	if (!thread) {
		if (nprocs == capprocs) {
			capprocs = capprocs ? capprocs * 2 : 64;
			procs = realloc(procs, sizeof *procs * (size_t)capprocs);
		}
		struct kproc *p = find(ppid);
		procs[nprocs++] = (struct kproc){pid, ppid, p ? p->pgid : pid, p ? p->sid : pid, conn, conn == -1 ? getpid() : 0, 0};
	}
	pthread_mutex_unlock(&sl);
	return pid;
}

static void srv_remove_if(int pid, int conn) {  // pid > 0: that process; else every process on conn
	int leaders[64], nl = 0;
	pthread_mutex_lock(&sl);
	for (int i = 0; i < nprocs; i++)
		if (pid > 0 ? procs[i].pid == pid : procs[i].conn == conn) {
			if (lxk_cfg->strace) LOG("[lxk] server: process %d gone (sid %d)", procs[i].pid, procs[i].sid);
			if (procs[i].sid == procs[i].pid && nl < 64) leaders[nl++] = procs[i].pid;
			procs[i--] = procs[--nprocs];
		}
	pthread_mutex_unlock(&sl);
	for (int i = 0; i < nl; i++) lx_tty_session_exit(leaders[i]);  // its controlling tty hangs up
}

static void deliver(struct kproc *p, int type, int sig) {  // caller holds sl
	if (p->conn == -2) { if (type == K_SIGNAL && sig > 0 && sig <= 64) p->queued |= 1ull << (sig - 1); return; }
	if (p->conn == -1) {
		if (type == K_TTYEOF) lx_tty_eof_local(sig); else lx_signal_process(sig);
	} else if (p->conn >= 0) {
		struct kmsg m = {.type = (uint32_t)type, .a = sig, .b = p->pid};
		ksend(p->conn, &m, -1);
	}
}

static long srv_kill(int caller, int pid, int sig, int type) {
	pthread_mutex_lock(&sl);
	struct kproc *c = find(caller);
	int n = 0;
	for (int i = 0; i < nprocs; i++) {
		struct kproc *p = &procs[i];
		int hit = pid > 0 ? p->pid == pid : pid == 0 ? (c && p->pgid == c->pgid) : pid == -1 ? p->pid != caller
		                                                                                      : p->pgid == -pid;
		if (!hit) continue;
		n++;
		if (sig || type == K_TTYEOF) deliver(p, type, sig);
	}
	pthread_mutex_unlock(&sl);
	return n ? 0 : -3;  // ESRCH
}

static long srv_pg(int type, int caller, int pid, int pgid) {
	pthread_mutex_lock(&sl);
	long r = -3;
	struct kproc *p = find(pid > 0 ? pid : caller);
	if (p) switch (type) {
	case K_SETPGID: p->pgid = pgid > 0 ? pgid : p->pid; r = 0; break;
	case K_GETPGID: r = p->pgid; break;
	case K_SETSID: p->sid = p->pgid = p->pid; r = p->pid; break;
	case K_GETSID: r = p->sid; break;
	}
	pthread_mutex_unlock(&sl);
	return r;
}

static void *serve(void *arg);

static int srv_newconn(void) {
	int sv[2];
	if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv)) return -1;
	fcntl(sv[0], F_SETFD, FD_CLOEXEC);
	fcntl(sv[1], F_SETFD, FD_CLOEXEC);
	pthread_t th;
	pthread_attr_t at;
	pthread_attr_init(&at);
	pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
	pthread_create(&th, &at, serve, (void *)(intptr_t)sv[0]);
	pthread_attr_destroy(&at);
	return sv[1];
}

// One request from process `caller` on connection `conn` (-1: the root process itself).
static long srv_handle(struct kmsg *m, int conn, int fd_in, int *fd_out) {
	*fd_out = -1;
	int caller = (int)m->c;
	switch (m->type) {
	case K_ALLOC: return srv_alloc(caller, (int)m->a, conn);
	case K_HELLO: {
		pthread_mutex_lock(&sl);
		struct kproc *p = find((int)m->a);
		if (p) {
			p->conn = conn;
			p->hpid = (int)m->b;
			for (int s = 1; s <= 64; s++) if (p->queued & (1ull << (s - 1))) deliver(p, K_SIGNAL, s);
			p->queued = 0;
		}
		pthread_mutex_unlock(&sl);
		return p ? 0 : -3;
	}
	case K_NEWCONN: return (*fd_out = srv_newconn()) < 0 ? -24 : 0;
	case K_SETPGID: case K_GETPGID: case K_SETSID: case K_GETSID: return srv_pg((int)m->type, caller, (int)m->a, (int)m->b);
	case K_KILL: return srv_kill(caller, (int)m->a, (int)m->b, K_SIGNAL);
	case K_TTY: return lx_tty_ioctl_local((int)m->b, (unsigned long)m->a, m->d, caller);
	case K_PTY: return lx_pty_local((int)m->a, (int)m->b, fd_out);
	case K_DRM: return fd_in < 0 ? -9 : lx_drm_present_local(fd_in, (const uint32_t *)m->d);
	case K_INPUT: return lx_input_local((int)m->a, fd_out);
	case K_DRMSIZE: return lx_drm_size_local();
	case K_PEERPID: {  // host pid -> guest pid of the process running there (newest if several)
		pthread_mutex_lock(&sl);
		long r = 0;
		for (int i = 0; i < nprocs; i++) if (procs[i].hpid == (int)m->a && procs[i].pid > r) r = procs[i].pid;
		pthread_mutex_unlock(&sl);
		return r;
	}
	case K_EXIT: srv_remove_if((int)m->a, 0); return 0;
	case K_SOCKOP: {  // bind (a = 0) / connect (a = 1) the caller's socket to the host address in d
		if (fd_in < 0 || m->b <= 0 || m->b > (int64_t)sizeof m->d) return -22;
		int v = m->a ? connect(fd_in, (struct sockaddr *)m->d, (socklen_t)m->b) : bind(fd_in, (struct sockaddr *)m->d, (socklen_t)m->b);
		return v ? lx_err(errno) : 0;
	}
	case K_PENDING: {
		pthread_mutex_lock(&sl);
		struct kproc *p = find((int)m->a);
		if (p) p->conn = -2;
		pthread_mutex_unlock(&sl);
		return p ? 0 : -3;
	}
	}
	return -38;
}

static void *serve(void *arg) {
	int s = (int)(intptr_t)arg;
	struct kmsg m;
	int in;
	while (!krecv(s, &m, &in)) {
		int fd;
		// shortcut: a connect here blocks this connection's requests until it completes (unix: immediate or
		// ECONNREFUSED/EAGAIN, so short)
		long r = srv_handle(&m, s, in, &fd);
		if (in >= 0) close(in);
		m.type = K_REPLY;
		m.a = r;
		ksend(s, &m, fd);
		if (fd >= 0) close(fd);
	}
	srv_remove_if(0, s);  // the process is gone (its last fd to us closed)
	close(s);
	return NULL;
}

void lx_kernel_server_init(void) {
	is_server = 1;
	kfd = -1;
	pthread_mutex_lock(&sl);
	nprocs = 0;  // a previous guest tree in this host process: its stragglers keep their connections, not entries
	pthread_mutex_unlock(&sl);
	lx_pid = srv_alloc(1, 0, -1);
	lx_tty_set_pgrp(lx_pid);
}

// ---- client ----
#define NW 64
static struct { int used, done, id, fd; struct kmsg m; } waits[NW];
static pthread_mutex_t cl = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cc = PTHREAD_COND_INITIALIZER;
static _Atomic uint32_t next_id = 1;

static void *reader(void *arg) {  // arg: its connection (kfd may be replaced by a reused process's next one)
	int kc = (int)(intptr_t)arg;
	struct kmsg m;
	int fd;
	while (!krecv(kc, &m, &fd)) {
		if (m.type == K_SIGNAL) {
			lx_signal_remote((int)m.a);
			continue;
		}
		if (m.type == K_TTYEOF) { lx_tty_eof_local((int)m.a); continue; }
		pthread_mutex_lock(&cl);
		for (int i = 0; i < NW; i++)
			if (waits[i].used && waits[i].id == (int)m.id) { waits[i].m = m; waits[i].fd = fd; waits[i].done = 1; fd = -1; }
		pthread_cond_broadcast(&cc);
		pthread_mutex_unlock(&cl);
		if (fd >= 0) close(fd);
	}
	if (kc == kfd) LOG("[lxk] pid %d: kernel connection lost (recv %zd, %s)", lx_pid, klen, strerror(kerr));
	close(kc);
	return NULL;
}

static long request_fd(struct kmsg *m, int fd_in, int *fd_out) {  // fd_in: sent along, not consumed
	int caller = lx_getpid();
	m->c = caller;
	if (fd_out) *fd_out = -1;
	if (is_server) {
		int fd;
		long r = srv_handle(m, -1, fd_in, &fd);
		if (fd_out) *fd_out = fd; else if (fd >= 0) close(fd);
		return r;
	}
	if (kfd < 0) return -38;
	pthread_mutex_lock(&cl);
	int slot = 0;
	while (waits[slot].used) if (++slot == NW) { slot = 0; pthread_cond_wait(&cc, &cl); }
	m->id = atomic_fetch_add(&next_id, 1);
	waits[slot].used = 1; waits[slot].done = 0; waits[slot].id = (int)m->id;
	pthread_mutex_unlock(&cl);
	if (ksend(kfd, m, fd_in)) { pthread_mutex_lock(&cl); waits[slot].used = 0; pthread_mutex_unlock(&cl); return -5; }
	pthread_mutex_lock(&cl);
	while (!waits[slot].done) pthread_cond_wait(&cc, &cl);
	*m = waits[slot].m;
	if (fd_out) *fd_out = waits[slot].fd; else if (waits[slot].fd >= 0) close(waits[slot].fd);
	waits[slot].used = 0;
	pthread_cond_broadcast(&cc);
	pthread_mutex_unlock(&cl);
	return m->a;
}
static long request(struct kmsg *m, int *fd_out) { return request_fd(m, -1, fd_out); }

void lx_kernel_client_init(int fd, int pid) {
	is_server = 0;
	kfd = fd;
	lx_pid = pid;
	pthread_t th;
	pthread_attr_t at;
	pthread_attr_init(&at);
	pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
	pthread_create(&th, &at, reader, (void *)(intptr_t)fd);
	pthread_attr_destroy(&at);
	struct kmsg m = {.type = K_HELLO, .a = pid, .b = getpid()};
	request(&m, NULL);
}

// ---- API (local in the server, a round trip elsewhere) ----
int lk_alloc_pid(int thread) { struct kmsg m = {.type = K_ALLOC, .a = thread}; return (int)request(&m, NULL); }
long lk_setpgid(int pid, int pgid) { struct kmsg m = {.type = K_SETPGID, .a = pid, .b = pgid}; return request(&m, NULL); }
long lk_getpgid(int pid) { struct kmsg m = {.type = K_GETPGID, .a = pid}; return request(&m, NULL); }
long lk_setsid(void) { struct kmsg m = {.type = K_SETSID}; return request(&m, NULL); }
long lk_getsid(int pid) { struct kmsg m = {.type = K_GETSID, .a = pid}; return request(&m, NULL); }
long lk_kill(int pid, int sig) { struct kmsg m = {.type = K_KILL, .a = pid, .b = sig}; return request(&m, NULL); }
void lk_pending(int pid) { struct kmsg m = {.type = K_PENDING, .a = pid}; request(&m, NULL); }
long lk_peerpid(int hpid) { struct kmsg m = {.type = K_PEERPID, .a = hpid}; return request(&m, NULL); }
void lk_exit(int pid) { struct kmsg m = {.type = K_EXIT, .a = pid}; request(&m, NULL); }
long lk_sockop(int connect_, int fd, const void *addr, unsigned len) {
	struct kmsg m = {.type = K_SOCKOP, .a = connect_, .b = len};
	if (len > sizeof m.d) return -36;
	memcpy(m.d, addr, len);
	return request_fd(&m, fd, NULL);
}
int lk_newconn(void) { struct kmsg m = {.type = K_NEWCONN}; int fd; request(&m, &fd); return fd; }

long lk_tty(int id, unsigned long req, void *arg, size_t len) {
	if (is_server) return lx_tty_ioctl_local(id, req, arg, lx_getpid());
	struct kmsg m = {.type = K_TTY, .a = (int64_t)req, .b = id};
	if (len > sizeof m.d) return -22;
	memcpy(m.d, arg, len);
	long r = request(&m, NULL);
	memcpy(arg, m.d, len);
	return r;
}

long lk_pty(int op, int id, int *fd_out) { struct kmsg m = {.type = K_PTY, .a = op, .b = id}; return request(&m, fd_out); }

long lk_drm_present(int fd, const uint32_t geo[5]) {
	struct kmsg m = {.type = K_DRM};
	memcpy(m.d, geo, 5 * sizeof *geo);
	return request_fd(&m, fd, NULL);
}

long lk_drm_size(void) { struct kmsg m = {.type = K_DRMSIZE}; return request(&m, NULL); }

long lk_input(int n, int *fd_out) { struct kmsg m = {.type = K_INPUT, .a = n}; return request(&m, fd_out); }

long lx_drm_present_local(int fd, const uint32_t geo[5]) {
	if (lxk_cfg && lxk_cfg->present) lxk_cfg->present(lxk_cfg, fd, geo[0], geo[1], geo[2], geo[3], geo[4]);
	return 0;
}

int lk_is_server(void) { return is_server; }

// A reused process (lxk_child_recycle): end this guest's connection; the server forgets the process. The reader
// thread closes the fd.
void lx_kernel_client_fini(void) {
	if (is_server || kfd < 0) return;
	int k = kfd;
	kfd = -1;
	shutdown(k, SHUT_RDWR);
}

// From the tty (server only): signal / EOF to the foreground process group.
void lk_tty_signal(int pgrp, int sig) { srv_kill(0, -pgrp, sig, K_SIGNAL); }
void lk_tty_eof(int pgrp, int id) { srv_kill(0, -pgrp, id, K_TTYEOF); }  // id rides in the signal field

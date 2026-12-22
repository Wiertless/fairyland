// Kernel server: process-wide state that spans guest processes. It lives in the root process (the one that called
// lxk_run: the iOS app, lxkrun on macOS); every other guest process is a client over an AF_UNIX datagram socket it
// got at spawn. The server owns guest pids (virtual: a vfork child needs its pid before its process exists),
// process groups and sessions, kill across processes, and the tty (termios, window size, foreground group): ^C,
// ^D and SIGWINCH go to the foreground process group wherever its processes run.
#include "lxk.h"
#include <errno.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <stdio.h>
#include <time.h>

int lx_pid;                 // this guest process's pid
static int is_server, kfd = -1;

enum { K_REPLY = 1, K_SIGNAL, K_TTYEOF, K_ALLOC, K_HELLO, K_NEWCONN, K_SETPGID, K_GETPGID, K_SETSID, K_GETSID,
       K_KILL, K_TTY, K_EXIT, K_PENDING, K_SOCKOP, K_PTY, K_DRM, K_INPUT, K_DRMSIZE, K_PEERPID,
       K_SETINFO, K_PROCINFO, K_PROCDBG, K_SETCRED, K_GETCRED, K_REGSOCK, K_SOCKPID,
       K_MOUNT, K_UMOUNT, K_MNTINFO, K_CG, K_PIDFD, K_UEVENT, K_SYSV, K_EVENTS, K_SETGROUPS };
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
	int full = 0;  // many threads at once fill a datagram queue (ENOBUFS): wait for it to drain, 0.1 s at most
	do k = sendmsg(s, &msg, 0); while (k < 0 && (errno == EINTR || (errno == ENOBUFS && full++ < 1000 && !usleep(100))));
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
// hpid: host process (HELLO / root), 0 unknown. comm/str/len: what /proc shows (lk_setinfo), inherited at fork
struct kproc { int pid, ppid, pgid, sid, conn, hpid, cg_id; uint64_t queued, start_ns; char comm[16]; char *str[4]; uint32_t len[4];
               uint32_t euid, egid;  // credentials others see (SO_PEERCRED, /proc/N/status)
               int ngroups; uint32_t groups[LX_NGROUPS_SHOWN];
               int pidfd[2]; };  // lx_pidfd_pair, made at the first pidfd_open (pidfd[1] 0: none)
static struct kproc *procs;
static int nprocs, capprocs, next_pid = 100;
static pthread_mutex_t sl = PTHREAD_MUTEX_INITIALIZER;

static struct kproc *find(int pid) {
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
	if (p->pidfd[1]) { close(p->pidfd[1]); close(p->pidfd[0]); }  // every pidfd of it becomes readable
}

static int srv_alloc(int ppid, int thread, int conn) {
	pthread_mutex_lock(&sl);
	int pid = next_pid++, cg_id = 0;
	if (!thread) {
		if (nprocs == capprocs) {
			capprocs = capprocs ? capprocs * 2 : 64;
			procs = realloc(procs, sizeof *procs * (size_t)capprocs);
		}
		struct kproc *p = find(ppid), n = {.pid = pid, .ppid = ppid, .pgid = p ? p->pgid : pid, .sid = p ? p->sid : pid,
		                                   .conn = conn, .hpid = conn == -1 ? getpid() : 0, .cg_id = p ? p->cg_id : 0,
		                                   .start_ns = mono_ns()};
		cg_id = n.cg_id;
		if (p) {  // fork: the child shows the parent's name, exe, cwd, cmdline, environ until it changes them
			memcpy(n.comm, p->comm, sizeof n.comm);
			n.euid = p->euid;
			n.egid = p->egid;
			n.ngroups = p->ngroups;
			memcpy(n.groups, p->groups, sizeof n.groups);
			for (int i = 0; i < 4; i++)
				if ((n.len[i] = p->len[i]) && (n.str[i] = malloc(p->len[i]))) memcpy(n.str[i], p->str[i], p->len[i]);
				else n.len[i] = 0;
		}
		procs[nprocs++] = n;
	}
	pthread_mutex_unlock(&sl);
	if (!thread) lx_cg_proc_add(cg_id);
	return pid;
}

// A connection no process uses any more (its last one exited or exec'd onto a new one): end its serve thread.
// The client's close does not always reach us: a reused host process only shuts its end down (a datagram
// socket's shutdown does not wake the peer) and stray dups elsewhere keep it open; each was a leaked app thread,
// ~2 per command, until thread creation failed (~1000) and every spawn hung. Caller holds sl.
static void conn_release(int c) {
	if (c < 0) return;
	for (int i = 0; i < nprocs; i++) if (procs[i].conn == c) return;
	shutdown(c, SHUT_RD);  // wakes serve's recvmsg with 0 [VERIFY: on iOS as on macOS]
}

static void srv_remove_if(int pid, int conn) {  // pid > 0: that process; else every process on conn
	int leaders[64], nl = 0, gone[64], ng = 0, cgs[64], nc = 0;
	pthread_mutex_lock(&sl);
	for (int i = 0; i < nprocs; i++)
		if (pid > 0 ? procs[i].pid == pid : procs[i].conn == conn) {
			if (lx_strace) LOG("[lxk] server: process %d gone (sid %d)", procs[i].pid, procs[i].sid);
			if (procs[i].sid == procs[i].pid && nl < 64) leaders[nl++] = procs[i].pid;
			if (pid > 0 && ng < 64) gone[ng++] = procs[i].conn;
			if (nc < 64) cgs[nc++] = procs[i].cg_id;
			lx_sysv_exit(procs[i].pid);
			kfree(&procs[i]);
			procs[i--] = procs[--nprocs];
		}
	for (int i = 0; i < ng; i++) conn_release(gone[i]);
	pthread_mutex_unlock(&sl);
	for (int i = 0; i < nc; i++) lx_cg_proc_del(cgs[i]);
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

// K_SETINFO data (from a pipe the caller filled and closed: everything is there, so never block on it)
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

static void host_stats(int hpid, struct lk_pinfo *o) {
	struct ptaskinfo ti;
	if (hpid <= 0 || proc_pidinfo(hpid, 4 /* PROC_PIDTASKINFO */, 0, &ti, sizeof ti) != (int)sizeof ti) return;
	static mach_timebase_info_data_t tb;
	if (!tb.denom) mach_timebase_info(&tb);
	o->utime_ns = ti.total_user * tb.numer / tb.denom;  // Mach ticks on Apple silicon (1:1 ns on Intel)
	o->stime_ns = ti.total_system * tb.numer / tb.denom;
	o->rss = ti.resident_size;
}

// Records of process pid (0: every process) into a temp file; full: with the strings. Returns the count.
static long srv_procinfo(int pid, int full, int *fd_out) {
	int fd = lx_proc_tmp();
	if (fd < 0) return fd;
	FILE *f = fdopen(dup(fd), "w");
	if (!f) { close(fd); return -12; }
	pthread_mutex_lock(&sl);
	long n = 0;
	for (int i = 0; i < nprocs; i++) {
		struct kproc *p = &procs[i];
		if (pid && p->pid != pid) continue;
		struct lk_pinfo o = {.pid = p->pid, .ppid = p->ppid, .pgid = p->pgid, .sid = p->sid, .starting = p->conn == -2,
		                     .start_ns = p->start_ns};
		memcpy(o.comm, p->comm, sizeof o.comm);
		o.ngroups = p->ngroups;
		memcpy(o.groups, p->groups, sizeof o.groups);
		if (full) {
			host_stats(p->hpid, &o);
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
		if (ksend(conn, &q, pp[1])) r = -3;
	}
	pthread_mutex_unlock(&sl);
	if (pp[1] >= 0) close(pp[1]);
	if (r) { if (pp[0] >= 0) close(pp[0]); return r; }
	*fd_out = pp[0];
	return 0;
}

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
			int old = p->conn;
			p->conn = conn;
			p->hpid = (int)m->b;
			if (old != conn) conn_release(old);  // exec: the old image's connection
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
	case K_UEVENT: return lx_uevent_local(fd_out);
	case K_SYSV: return lx_sysv_server(caller, (struct lx_ipc *)m->d, fd_in, fd_out);
	case K_EVENTS: return lx_events_server((struct lx_ipc *)m->d, fd_in, fd_out);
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
		if (!r && (*fd_out = fcntl(p->pidfd[0], F_DUPFD_CLOEXEC, 3)) < 0) r = lx_err(errno);
		pthread_mutex_unlock(&sl);
		return r;
	}
	case K_EXIT: srv_remove_if((int)m->a, 0); return 0;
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
		if (p && m->type == K_SETCRED) p->euid = (uint32_t)m->a, p->egid = (uint32_t)m->b;
		else if (p) r = (long)((uint64_t)(p->euid & 0x7fffffffu) << 32 | p->egid);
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
	case K_SETINFO: {
		if (fd_in < 0) return -22;
		struct stat st;  // a pipe, or a file for a long command line and environment
		size_t cap = !fstat(fd_in, &st) && S_ISREG(st.st_mode) ? (size_t)st.st_size : LK_INFO_MAX;
		if (cap > (8u << 20)) cap = 8u << 20;
		uint8_t *b = malloc(cap + 1);
		size_t n = 0;
		ssize_t k;
		fcntl(fd_in, F_SETFL, O_NONBLOCK);  // a leaked write end (a concurrent spawn) must not hang this thread
		while (b && n < cap && (k = read(fd_in, b + n, cap - n)) > 0) n += (size_t)k;
		pthread_mutex_lock(&sl);
		struct kproc *p = find(caller);
		if (p && b) srv_setinfo(p, (int)m->a, b, n);
		pthread_mutex_unlock(&sl);
		free(b);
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
	case K_UMOUNT: return lx_mnt_op(1, (uint64_t)m->a, (const char *)m->d, fd_out);
	case K_MNTINFO: return lx_mnt_op(2, (uint64_t)m->a, NULL, fd_out);
	case K_CG: return lx_cg_op((int)m->a, caller, (int)m->b, (char *)m->d, fd_out);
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

static _Atomic int nserve;  // live serve threads (diagnostic)
static void *serve(void *arg) {
	int s = (int)(intptr_t)arg;
	int live = ++nserve;
	if (live % 250 == 0) LOG("[lxk] server: %d connections", live);
	struct kmsg m;
	int in;
	// Darwin gives a datagram socketpair no EOF when the client closes its end, so a connection nobody ever
	// uses would keep this thread forever (iOS: the fork's connection, as the child gets its own over XPC).
	// One with no message for 10 s ends (a child says hello as soon as it has it; a smoke run's burst of unused
	// ones peaked near the ~1000 thread limit at 60 s); once used, it lives until its process ends (conn_release).
	struct timeval tv = {10, 0}, none = {0, 0};
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
	for (int first = 1; !krecv(s, &m, &in); first = 0) {
		if (first) setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &none, sizeof none);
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
	nserve--;
	return NULL;
}

void lx_kernel_server_init(void) {
	is_server = 1;
	kfd = -1;
	pthread_mutex_lock(&sl);
	for (int i = 0; i < nprocs; i++) { lx_sysv_exit(procs[i].pid); kfree(&procs[i]); }
	nprocs = 0;  // a previous guest tree in this host process: its stragglers keep their connections, not entries
	pthread_mutex_unlock(&sl);
	lx_pid = srv_alloc(1, 0, -1);
	lx_mnt_server_init(lxk_cfg->root);
	lx_tty_set_pgrp(lx_pid);
}

// ---- client ----
#define NW 64
static struct { int used, done, id, fd; struct kmsg m; } waits[NW];
static pthread_mutex_t cl = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cc = PTHREAD_COND_INITIALIZER;
static _Atomic uint32_t next_id = 1;
static int kgone = -1;  // kfd whose reader saw the connection end (under cl)

static void *procdbg(void *arg) {  // K_PROCDBG: off the reader thread, which must stay free for replies
	int fd = (int)(intptr_t)arg;
	fcntl(fd, F_SETNOSIGPIPE, 1);  // the asker may give up (timeout) and close its end
	FILE *f = fdopen(fd, "w");
	if (f) { lx_proc_dbg(f); fclose(f); } else close(fd);
	return NULL;
}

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
		if (m.type == K_PROCDBG) {
			pthread_t th;
			pthread_attr_t at;
			pthread_attr_init(&at);
			pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
			if (fd >= 0 && pthread_create(&th, &at, procdbg, (void *)(intptr_t)fd)) close(fd);
			pthread_attr_destroy(&at);
			continue;
		}
		pthread_mutex_lock(&cl);
		for (int i = 0; i < NW; i++)
			if (waits[i].used && waits[i].id == (int)m.id) { waits[i].m = m; waits[i].fd = fd; waits[i].done = 1; fd = -1; }
		pthread_cond_broadcast(&cc);
		pthread_mutex_unlock(&cl);
		if (fd >= 0) close(fd);
	}
	if (kc == kfd) {  // fail the requests waiting for a reply that cannot come now (they hung the exit forever)
		pthread_mutex_lock(&cl);
		kgone = kc;
		for (int i = 0; i < NW; i++)
			if (waits[i].used && !waits[i].done) { waits[i].m.a = -5; waits[i].fd = -1; waits[i].done = 1; }
		pthread_cond_broadcast(&cc);
		pthread_mutex_unlock(&cl);
	}
	if (kc == kfd && !atomic_load(&lx_exiting)) LOG("[lxk] pid %d: kernel connection lost (recv %zd, %s)", lx_pid, klen, strerror(kerr));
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
	if (kfd == kgone && !waits[slot].done) { waits[slot].m.a = -5; waits[slot].fd = -1; waits[slot].done = 1; }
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
	pthread_mutex_lock(&cl);
	kgone = -1;
	pthread_mutex_unlock(&cl);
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
long lk_pidfd(int pid, int *fd_out) { struct kmsg m = {.type = K_PIDFD, .a = pid}; return request(&m, fd_out); }
void lk_pending(int pid) { struct kmsg m = {.type = K_PENDING, .a = pid}; request(&m, NULL); }
long lk_peerpid(int hpid) { struct kmsg m = {.type = K_PEERPID, .a = hpid}; return request(&m, NULL); }
void lk_regsock(uint64_t so) { struct kmsg m = {.type = K_REGSOCK, .a = (int64_t)so}; request(&m, NULL); }
long lk_sockpid(uint64_t so) { struct kmsg m = {.type = K_SOCKPID, .a = (int64_t)so}; return request(&m, NULL); }
void lk_setcred(uint32_t euid, uint32_t egid) { struct kmsg m = {.type = K_SETCRED, .a = euid, .b = egid}; request(&m, NULL); }
// -> euid << 32 | egid of process pid, or -3 (ESRCH)
long lk_getcred(int pid) { struct kmsg m = {.type = K_GETCRED, .a = pid}; return request(&m, NULL); }
void lk_setgroups(const uint32_t *list, int n) {
	struct kmsg m = {.type = K_SETGROUPS, .a = n};
	_Static_assert(LX_NGROUPS_SHOWN * 4 <= sizeof m.d, "kmsg");
	memcpy(m.d, list, (size_t)(n < LX_NGROUPS_SHOWN ? n : LX_NGROUPS_SHOWN) * sizeof *list);
	request(&m, NULL);
}
void lk_exit(int pid) { struct kmsg m = {.type = K_EXIT, .a = pid}; request(&m, NULL); }
long lk_sockop(int connect_, int fd, const void *addr, unsigned len) {
	struct kmsg m = {.type = K_SOCKOP, .a = connect_, .b = len};
	if (len > sizeof m.d) return -36;
	memcpy(m.d, addr, len);
	return request_fd(&m, fd, NULL);
}
long lk_procinfo(int pid, int full, int *fd_out) { struct kmsg m = {.type = K_PROCINFO, .a = pid, .b = full}; return request(&m, fd_out); }

long lk_procdbg(int pid, int *fd_out) { struct kmsg m = {.type = K_PROCDBG, .a = pid}; return request(&m, fd_out); }

long lk_setinfo(int what, const void *data, size_t len) {
	int p[2] = {-1, -1};
	if (len > LK_INFO_MAX) {  // more than a pipe holds
		if ((p[0] = lx_proc_tmp()) < 0) return p[0];
		if (pwrite(p[0], data, len, 0) != (ssize_t)len) { close(p[0]); return -5; }
	} else {
		if (pipe(p)) return lx_err(errno);
		fcntl(p[0], F_SETFD, FD_CLOEXEC);
		fcntl(p[1], F_SETFD, FD_CLOEXEC);
		fcntl(p[1], F_SETFL, O_NONBLOCK);  // more than the pipe holds is cut off (the server bounds-checks)
		if (len) (void)!write(p[1], data, len);
		close(p[1]);
	}
	struct kmsg m = {.type = K_SETINFO, .a = what};
	long r = request_fd(&m, p[0], NULL);
	close(p[0]);
	return r;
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

static long call_ipc(int type, struct lx_ipc *q, int fd_in, int *fd_out) {
	struct kmsg m = {.type = (uint32_t)type};
	memcpy(m.d, q, sizeof *q);
	long r = request_fd(&m, fd_in, fd_out);
	memcpy(q, m.d, sizeof *q);
	return r;
}
long lk_sysv(struct lx_ipc *q, int fd_in, int *fd_out) { return call_ipc(K_SYSV, q, fd_in, fd_out); }
long lk_events(struct lx_ipc *q, int fd_in, int *fd_out) { return call_ipc(K_EVENTS, q, fd_in, fd_out); }

long lk_uevent(int *fd_out) { struct kmsg m = {.type = K_UEVENT}; return request(&m, fd_out); }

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

// ---- mount.c helpers (server-side procs[] access; never call back into mount.c while holding sl) ----
int lx_kproc_cg_count(int cg_id) {
	pthread_mutex_lock(&sl);
	int c = 0;
	for (int i = 0; i < nprocs; i++) if (procs[i].cg_id == cg_id) c++;
	pthread_mutex_unlock(&sl);
	return c;
}

int lx_kproc_get_cg(int pid) {
	pthread_mutex_lock(&sl);
	struct kproc *p = find(pid);
	int r = p ? p->cg_id : -1;
	pthread_mutex_unlock(&sl);
	return r;
}

int lx_kproc_set_cg(int pid, int cg_id) {
	pthread_mutex_lock(&sl);
	struct kproc *p = find(pid);
	int old = p ? p->cg_id : -1;
	if (p) p->cg_id = cg_id;
	pthread_mutex_unlock(&sl);
	return old;
}

void lx_kproc_write_cg_pids(int cg_id, FILE *f) {
	pthread_mutex_lock(&sl);
	for (int i = 0; i < nprocs; i++) if (procs[i].cg_id == cg_id) fprintf(f, "%d\n", procs[i].pid);
	pthread_mutex_unlock(&sl);
}

void lx_kproc_kill_cg_pids(const int *ids, int nids, int sig) {
	pthread_mutex_lock(&sl);
	for (int i = 0; i < nprocs; i++)
		for (int j = 0; j < nids; j++)
			if (procs[i].cg_id == ids[j]) { deliver(&procs[i], K_SIGNAL, sig); break; }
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

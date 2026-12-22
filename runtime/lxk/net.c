// Sockets: Linux socket syscalls on host (Darwin) sockets. Translated: address families and sockaddr layout
// (Linux has no sa_len; AF_INET6 is 10 vs 30; unix paths live under the guest root), SOCK_* type flags, MSG_*
// flags, msghdr and cmsg layout (SCM_RIGHTS fds go through the guest fd table), and socket option numbers.
#include "lxk.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <resolv.h>

#define L_AF_UNIX 1
#define L_AF_INET 2
#define L_AF_INET6 10
#define L_SOCK_NONBLOCK 04000
#define L_SOCK_CLOEXEC 02000000
#define L_SOL_SOCKET 1
#define L_MSG_CMSG_CLOEXEC 0x40000000

#define A(i) (r->x[i])

// ---- sockaddr ----

// Darwin takes AF_UNIX addresses longer than struct sockaddr_un (sun_len up to 255): app container paths are
// often past its 104-byte sun_path. [VERIFY] on iOS for bind/connect with ~150-byte paths.
union hsa { struct sockaddr_storage ss; uint8_t big[256]; };  // room for a long AF_UNIX name
struct haddr {
	union { struct sockaddr_storage ss; uint8_t big[256]; };
	socklen_t len;
};

// Linux abstract unix names (leading NUL) have no Darwin equivalent: they become socket files in one directory,
// named after the name so that it can be told back ('A' + escaped name; 'H' + hash where that is too long for a
// path, then reported as unnamed). A file whose socket is gone is stale: the next bind of the name removes it.
static int abstract_dir(char *out, size_t cap) {
	snprintf(out, cap, "%s/abstract-sockets", lxk_cfg->cache);
	mkdir(out, 0700);
	return 0;
}

// Case-preserving on a case-insensitive host (macOS): capitals are '^' + small letter.
static void abstract_path(const char *name, size_t n, char *host, size_t cap) {
	char dir[900], e[400];
	abstract_dir(dir, sizeof dir);
	size_t k = 0;
	for (size_t i = 0; i < n && k < sizeof e - 4; i++) {
		unsigned char c = (unsigned char)name[i];
		if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_') e[k++] = (char)c;
		else if (c >= 'A' && c <= 'Z') e[k++] = '^', e[k++] = (char)(c + 32);
		else if (c == '/') e[k++] = ':';
		else k += (size_t)snprintf(e + k, sizeof e - k, "%%%02x", c);
	}
	e[k] = 0;
	if (strlen(dir) + k + 3 < 250) { snprintf(host, cap, "%s/A%s", dir, e); return; }
	uint64_t hsh = 1469598103934665603ull;
	for (size_t i = 0; i < n; i++) hsh = (hsh ^ (uint8_t)name[i]) * 1099511628211ull;
	snprintf(host, cap, "%s/H%016llx", dir, (unsigned long long)hsh);
}

// The abstract name a host path stands for -> its length, or -1: not one (or a hashed one)
static int abstract_name(const char *path, char *name, size_t cap) {
	char dir[900];
	abstract_dir(dir, sizeof dir);
	size_t dl = strlen(dir);
	if (strncmp(path, dir, dl) || path[dl] != '/' || path[dl + 1] != 'A') return -1;
	size_t n = 0;
	for (const char *p = path + dl + 2; *p && n < cap; p++) {
		if (*p == '^' && p[1]) name[n++] = (char)(*++p - 32);
		else if (*p == ':') name[n++] = '/';
		else if (*p == '%' && p[1] && p[2]) {
			char h[3] = {p[1], p[2], 0};
			name[n++] = (char)strtoul(h, NULL, 16);
			p += 2;
		} else name[n++] = *p;
	}
	return (int)n;
}

// Removes the file of a name nobody holds: a datagram connect tells (ECONNREFUSED) whatever the socket's type.
static void abstract_reap(const struct haddr *h) {
	const char *p = (const char *)h->big + offsetof(struct sockaddr_un, sun_path);
	int s = socket(AF_UNIX, SOCK_DGRAM, 0);
	if (s < 0) return;
	int v = connect(s, (const struct sockaddr *)&h->ss, h->len);
	if (v && (errno == EPERM || errno == EACCES) && !lk_is_server()) v = (int)lk_sockop(1, s, &h->ss, h->len), errno = v == -111 ? ECONNREFUSED : 0;
	if (v && errno == ECONNREFUSED) unlink(p);
	close(s);
}

static long sa_in(const uint8_t *g, uint32_t glen, struct haddr *h, int for_bind) {
	memset(h, 0, sizeof *h);
	if (!g || glen < 2) return -22;
	uint16_t fam;
	memcpy(&fam, g, 2);
	switch (fam) {
	case 0:  // AF_UNSPEC (UDP connect: dissolve the association)
		h->ss.ss_family = AF_UNSPEC;
		h->ss.ss_len = h->len = 16;
		return 0;
	case L_AF_INET: {
		if (glen < 16) return -22;
		struct sockaddr_in *s = (struct sockaddr_in *)&h->ss;
		memcpy(s, g, 16);
		s->sin_len = sizeof *s;
		s->sin_family = AF_INET;
		h->len = sizeof *s;
		return 0;
	}
	case L_AF_INET6: {
		if (glen < 24) return -22;
		struct sockaddr_in6 *s = (struct sockaddr_in6 *)&h->ss;
		memcpy(s, g, glen < 28 ? glen : 28);
		s->sin6_len = sizeof *s;
		s->sin6_family = AF_INET6;
		h->len = sizeof *s;
		return 0;
	}
	case L_AF_UNIX: {
		struct sockaddr_un *s = (struct sockaddr_un *)&h->ss;
		s->sun_family = AF_UNIX;
		size_t n = glen - 2;
		if (n > 108) n = 108;
		const char *p = (const char *)g + 2;
		char host[1024];
		if (n == 0) return -22;  // (autobind: bind_auto)
		int abs_ = p[0] == 0;
		if (abs_) {  // abstract: name = the n-1 bytes after the NUL, any bytes
			abstract_path(p + 1, n - 1, host, sizeof host);
		} else {
			char gp[110];
			memcpy(gp, p, n);
			gp[n] = 0;
			long e = lx_path(-100, gp, host, sizeof host);
			// binding makes a file, connecting and sending need write permission on it
			if (!e) e = for_bind ? lx_may_create(host) : lx_may_path(host, 2);
			if (e < 0) return e;
		}
		size_t hl = strlen(host), off = offsetof(struct sockaddr_un, sun_path);
		if (off + hl + 1 > sizeof h->big - 1) return -36;  // ENAMETOOLONG
		memcpy(h->big + off, host, hl + 1);
		s->sun_len = (unsigned char)(off + hl + 1);
		h->len = s->sun_len;
		if (abs_ && for_bind) abstract_reap(h);
		return 0;
	}
	default: return -97;  // EAFNOSUPPORT (AF_PACKET, ...)
	}
}

// A bound socket's file is its maker's (abstract names are no files: nothing looks at theirs)
static void own_socket(const struct haddr *a) {
	const char *p = (const char *)a->big + offsetof(struct sockaddr_un, sun_path);
	struct lx_newown own;
	if (lx_guest_of_host(p) && lx_new_owner(p, &own)) lx_new_record(-1, p, -1, &own);
}

// Host sockaddr -> guest buffer; *glen in: capacity, out: full Linux length (truncating like Linux).
static void sa_out(const struct sockaddr *h, socklen_t hl, uint8_t *g, uint32_t *glen) {
	if (!g || !glen) return;
	uint8_t tmp[112] = {0};  // a Linux sockaddr_un is 110 bytes
	uint32_t n = 2;
	uint16_t fam = 0;
	if (hl >= 2) switch (h->sa_family) {
	case AF_INET: fam = L_AF_INET; memcpy(tmp, h, 16); n = 16; break;
	case AF_INET6: fam = L_AF_INET6; memcpy(tmp, h, 28); n = 28; break;
	case AF_UNIX: {
		fam = L_AF_UNIX;
		const struct sockaddr_un *s = (const void *)h;
		// shortcut: only abstract names and host paths that map back into the guest root are reported; names
		// bound relative to a directory come back unnamed.
		char path[256];
		size_t pl = hl > offsetof(struct sockaddr_un, sun_path) ? hl - offsetof(struct sockaddr_un, sun_path) : 0;
		if (pl > sizeof path - 1) pl = sizeof path - 1;
		memcpy(path, s->sun_path, pl);
		path[pl] = 0;
		int an = path[0] == '/' ? abstract_name(path, (char *)tmp + 3, 107) : -1;
		if (an >= 0) { n = (uint32_t)(3 + an); break; }
		const char *gp = path[0] == '/' ? lx_guest_of_host(path) : NULL;
		if (gp) { size_t l = strlen(gp); if (l > 107) l = 107; memcpy(tmp + 2, gp, l); n = (uint32_t)(2 + l + 1); }
		break;
	}
	default: fam = h->sa_family; break;
	}
	memcpy(tmp, &fam, 2);
	memcpy(g, tmp, *glen < n ? *glen : n);
	*glen = n;
}

// ---- flags ----

static int msg_in(long f) {
	int o = (int)(f & 7);  // OOB, PEEK, DONTROUTE
	if (f & 0x80) o |= MSG_EOR;
	if (f & 0x40) o |= MSG_DONTWAIT;
	if (f & 0x100) o |= MSG_WAITALL;
	if (f & 0x4000) o |= MSG_NOSIGNAL;
	return o;
}
static int msg_out(int f) {
	int o = f & 7;
	if (f & MSG_TRUNC) o |= 0x20;
	if (f & MSG_CTRUNC) o |= 0x8;
	if (f & MSG_EOR) o |= 0x80;
	return o;
}

static long pipe_check(long v, long linux_flags) {  // send on a broken stream raises SIGPIPE unless MSG_NOSIGNAL
	if (v == -32 && !(linux_flags & 0x4000)) lx_signal_thread(lx_self(), 13);
	return v;
}

// ICMP datagram sockets ("ping sockets"): Darwin hands recv the IPv4 header in front of the ICMP message, Linux
// does not (busybox ping dropped every reply as malformed). Told apart by local port 0: a UDP socket that
// receives always has a port; recvmsg_ also checks the packet is IPv4 carrying ICMP.
static int is_icmp(int h) {
	struct sockaddr_in a;
	socklen_t l = sizeof a;
	int ty = 0;
	socklen_t tl = sizeof ty;
	return !getsockopt(h, SOL_SOCKET, SO_TYPE, &ty, &tl) && ty == SOCK_DGRAM &&
	       !getsockname(h, (struct sockaddr *)&a, &l) && a.sin_family == AF_INET && a.sin_port == 0;
}

static long install(int h, long lflags, int kind) {
	if (lflags & L_SOCK_NONBLOCK) fcntl(h, F_SETFL, fcntl(h, F_GETFL) | O_NONBLOCK);
	int one = 1;
	setsockopt(h, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);  // lxk raises the guest's SIGPIPE itself
	long g = lx_fd_install(h, 0, -1, !!(lflags & L_SOCK_CLOEXEC), kind);
	return g;
}

// ---- AF_UNIX SOCK_SEQPACKET ----
// Darwin has none: a stream socket carries each message as a header (length, the sender's credentials) and its
// bytes. Connections, end of file, poll states and SCM_RIGHTS (they arrive with the header) are the stream's own.
// The socket is marked by its send low-water mark, which travels with it (fork, exec, SCM_RIGHTS) and doubles as the
// room POLLOUT means: a message up to that size sent after it is never cut.
#define SEQ_LOWAT 32771
#define SEQ_SNDBUF (256 << 10)
struct seq_hdr { uint32_t len, pid, uid, gid; };

static void big_bufs(int h, int snd) {
	int r = 1 << 20;
	setsockopt(h, SOL_SOCKET, SO_SNDBUF, &snd, sizeof snd);
	setsockopt(h, SOL_SOCKET, SO_RCVBUF, &r, sizeof r);
}
static void seq_setup(int h) {
	int low = SEQ_LOWAT;
	big_bufs(h, SEQ_SNDBUF);
	setsockopt(h, SOL_SOCKET, SO_SNDLOWAT, &low, sizeof low);
}
// lx_file.tty of a socket received from another process
static int sock_kind(int h) {
	int low = 0;
	socklen_t l = sizeof low;
	if (!getsockopt(h, SOL_SOCKET, SO_SNDLOWAT, &low, &l) && low == SEQ_LOWAT) return LX_DEV_SEQPACKET;
	return lx_events_kind(h);
}

// Two threads must not split a header from its bytes. shortcut: two processes reading one end at once could.
static pthread_mutex_t seq_rl[8] = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_MUTEX_INITIALIZER, PTHREAD_MUTEX_INITIALIZER,
	PTHREAD_MUTEX_INITIALIZER, PTHREAD_MUTEX_INITIALIZER, PTHREAD_MUTEX_INITIALIZER, PTHREAD_MUTEX_INITIALIZER,
	PTHREAD_MUTEX_INITIALIZER};

static int iov_copy(struct iovec *out, const struct iovec *in, int cnt, size_t max) {  // the first max bytes
	int n = 0;
	for (int i = 0; i < cnt && max; i++) {
		out[n] = in[i];
		if (out[n].iov_len > max) out[n].iov_len = max;
		max -= out[n++].iov_len;
	}
	return n;
}
static void iov_skip(struct iovec **v, int *cnt, size_t n) {
	while (*cnt && n >= (*v)->iov_len) n -= (*v)->iov_len, (*v)++, (*cnt)--;
	if (*cnt) (*v)->iov_base = (char *)(*v)->iov_base + n, (*v)->iov_len -= n;
}

// Moves the rest of a message that has been started: signals wait, only the guest's end stops it
static long seq_rest(int h, struct iovec *v, int cnt, int out) {
	while (cnt) {
		struct msghdr m = {.msg_iov = v, .msg_iovlen = cnt};
		ssize_t k = out ? sendmsg(h, &m, 0) : recvmsg(h, &m, 0);
		if (k > 0) { iov_skip(&v, &cnt, (size_t)k); continue; }
		if (!k && !out) return -104;
		if (k < 0 && errno != EAGAIN && errno != EINTR) return lx_err(errno);
		if (atomic_load(&lx_exiting)) return -4;
		struct pollfd p = {.fd = h, .events = out ? POLLOUT : POLLIN};
		poll(&p, 1, 100);
	}
	return 0;
}

// m: the guest's iovecs, host control buffer. lflags: Linux MSG_*. cred: SCM_CREDENTIALS to claim, NULL: the caller's
static long seq_send(int h, struct msghdr *m, long lflags, const uint32_t *cred) {
	struct seq_hdr hd = {0, (uint32_t)lx_getpid(), lx_cred.u[0], lx_cred.g[0]};
	if (cred) hd.pid = cred[0], hd.uid = cred[1], hd.gid = cred[2];
	size_t total = 0;
	int cnt = (int)m->msg_iovlen, buf = 0;
	if (cnt < 0 || cnt > 1023) return -90;
	for (int i = 0; i < cnt; i++) total += m->msg_iov[i].iov_len;
	socklen_t bl = sizeof buf;
	if (getsockopt(h, SOL_SOCKET, SO_SNDBUF, &buf, &bl)) return lx_err(errno);
	if (total + 32 > (size_t)buf) return -90;  // EMSGSIZE
	struct pollfd p = {.fd = h, .events = POLLOUT};
	if (((lflags & 0x40) || (fcntl(h, F_GETFL) & O_NONBLOCK)) && poll(&p, 1, 0) <= 0) return -11;
	struct iovec v[1024], *vp = v;
	hd.len = (uint32_t)total;
	v[0] = (struct iovec){&hd, sizeof hd};
	memcpy(v + 1, m->msg_iov, (size_t)cnt * sizeof *v);
	cnt++;
	struct msghdr o = {.msg_iov = vp, .msg_iovlen = cnt, .msg_control = m->msg_control, .msg_controllen = m->msg_controllen};
	ssize_t k = sendmsg(h, &o, 0);
	if (k < 0) return lx_err(errno);
	iov_skip(&vp, &cnt, (size_t)k);
	long e = seq_rest(h, vp, cnt, 1);
	return e ? e : (long)total;
}

// -> bytes (with MSG_TRUNC in lflags: the message's), m->msg_flags, the control buffer filled; cred[0] 0: no message
static long seq_recv(int h, struct msghdr *m, long lflags, uint32_t cred[3]) {
	pthread_mutex_t *lk = &seq_rl[h & 7];
	struct seq_hdr hd;
	cred[0] = cred[1] = cred[2] = 0;
	socklen_t cl = m->msg_controllen;
	m->msg_controllen = 0;
	m->msg_flags = 0;
	for (;;) {
		ssize_t k = recv(h, &hd, sizeof hd, MSG_PEEK | (lflags & 0x40 ? MSG_DONTWAIT : 0));
		if (k < 0) return lx_err(errno);
		if (!k) return 0;
		if (k < (ssize_t)sizeof hd) { usleep(100); continue; }
		pthread_mutex_lock(lk);
		if (lflags & 2) break;  // MSG_PEEK
		struct iovec hv = {&hd, sizeof hd};
		struct msghdr r = {.msg_iov = &hv, .msg_iovlen = 1, .msg_control = m->msg_control, .msg_controllen = m->msg_control ? cl : 0};
		k = recvmsg(h, &r, MSG_DONTWAIT);
		if (k < 0 && errno == EAGAIN) { pthread_mutex_unlock(lk); continue; }  // another thread took it
		if (k != (ssize_t)sizeof hd) { pthread_mutex_unlock(lk); return k < 0 ? lx_err(errno) : -104; }
		m->msg_controllen = r.msg_controllen;
		m->msg_flags = r.msg_flags;
		break;
	}
	cred[0] = hd.pid, cred[1] = hd.uid, cred[2] = hd.gid;
	size_t room = 0;
	for (int i = 0; i < (int)m->msg_iovlen; i++) room += m->msg_iov[i].iov_len;
	size_t want = hd.len < room ? hd.len : room;
	long e = 0;
	struct iovec v[1024];
	int cnt = iov_copy(v, m->msg_iov, (int)m->msg_iovlen < 1024 ? (int)m->msg_iovlen : 1024, want);
	if (lflags & 2) {  // the whole message has to be there to look past the header. shortcut: PEEK passes no fds
		size_t all = sizeof hd + hd.len;
		uint8_t *t = malloc(all);
		ssize_t k = 0;
		while (t && (k = recv(h, t, all, MSG_PEEK)) >= 0 && (size_t)k < all && !atomic_load(&lx_exiting)) usleep(1000);
		if (!t || k < (ssize_t)all) e = -12;
		for (size_t i = 0, at = sizeof hd; !e && i < (size_t)cnt; at += v[i++].iov_len) memcpy(v[i].iov_base, t + at, v[i].iov_len);
		free(t);
	} else {
		e = seq_rest(h, v, cnt, 0);
		for (size_t left = hd.len - want; !e && left;) {  // the rest of a truncated message goes
			char sink[4096];
			struct iovec s1 = {sink, left < sizeof sink ? left : sizeof sink};
			left -= s1.iov_len;
			e = seq_rest(h, &s1, 1, 0);
		}
	}
	pthread_mutex_unlock(lk);
	if (e) return e;
	if (hd.len > want) m->msg_flags |= MSG_TRUNC;
	return (long)(lflags & 0x20 ? hd.len : want);
}

int lx_seq_next(int h) {  // FIONREAD: the next message's size
	struct seq_hdr hd;
	return recv(h, &hd, sizeof hd, MSG_PEEK | MSG_DONTWAIT) == (ssize_t)sizeof hd ? (int)hd.len : 0;
}

// ---- AF_UNIX SOCK_DGRAM ----
static int unix_dgram(int h) {
	struct sockaddr_storage ss;
	socklen_t sl = sizeof ss, tl = sizeof(int);
	int ty = 0;
	return !getsockopt(h, SOL_SOCKET, SO_TYPE, &ty, &tl) && ty == SOCK_DGRAM &&
	       !getsockname(h, (struct sockaddr *)&ss, &sl) && ss.ss_family == AF_UNIX;
}
// Sockets whose peer is known gone (a receive took Darwin's ECONNRESET): the next send is refused, as on Linux
static _Atomic int refused[8];
static void set_refused(int h) {
	static _Atomic unsigned n;
	refused[n++ % 8] = h + 1;
}
static int take_refused(int h) {
	for (int i = 0; i < 8; i++) { int want = h + 1; if (atomic_compare_exchange_strong(&refused[i], &want, 0)) return 1; }
	return 0;
}

int lx_dgram_reset(int h) {  // a read got ECONNRESET: was it only a datagram socket's peer going?
	if (!unix_dgram(h)) return 0;
	set_refused(h);
	return 1;
}

// sendmsg on a unix datagram socket. Darwin says ENOBUFS where Linux waits for the receiver to take something.
static long dgram_send(int h, const struct msghdr *m, long lflags) {
	struct timeval to = {0};
	socklen_t tl = sizeof to;
	getsockopt(h, SOL_SOCKET, SO_SNDTIMEO, &to, &tl);
	uint64_t end = to.tv_sec || to.tv_usec ? clock_gettime_nsec_np(CLOCK_MONOTONIC) + (uint64_t)to.tv_sec * 1000000000u + (uint64_t)to.tv_usec * 1000u : 0;
	for (useconds_t us = 50;;) {
		ssize_t v = sendmsg(h, m, msg_in(lflags));
		if (v >= 0) return v;
		if (errno == ENOBUFS) {
			if ((lflags & 0x40) || (fcntl(h, F_GETFL) & O_NONBLOCK) || (end && clock_gettime_nsec_np(CLOCK_MONOTONIC) > end)) return -11;
			// shortcut: polls (up to 10 ms apart) until the receiver has room
			if (atomic_load(&lx_exiting) || lx_signal_deliverable(lx_self())) return -4;
			usleep(us);
			if (us < 10000) us *= 2;
			continue;
		}
		if (errno == ECONNRESET) return -111;
		if (errno == ENOTCONN || errno == EDESTADDRREQ) return take_refused(h) ? -111 : -107;
		return lx_err(errno);
	}
}

// ---- socket options ----

enum { OPT_NONE, OPT_INT, OPT_TV, OPT_LINGER, OPT_ERROR, OPT_IGNORE, OPT_DOMAIN, OPT_PROTOCOL, OPT_PEERCRED, OPT_PASSCRED };
struct opt { int level, name, kind; };

static struct opt opt_of(long level, long name) {
	switch (level) {
	case L_SOL_SOCKET:
		switch (name) {
		case 1: return (struct opt){SOL_SOCKET, SO_DEBUG, OPT_INT};
		case 2: return (struct opt){SOL_SOCKET, SO_REUSEADDR, OPT_INT};
		case 3: return (struct opt){SOL_SOCKET, SO_TYPE, OPT_INT};
		case 4: return (struct opt){SOL_SOCKET, SO_ERROR, OPT_ERROR};
		case 5: return (struct opt){SOL_SOCKET, SO_DONTROUTE, OPT_INT};
		case 6: return (struct opt){SOL_SOCKET, SO_BROADCAST, OPT_INT};
		case 7: case 32: return (struct opt){SOL_SOCKET, SO_SNDBUF, OPT_INT};
		case 8: case 33: return (struct opt){SOL_SOCKET, SO_RCVBUF, OPT_INT};
		case 9: return (struct opt){SOL_SOCKET, SO_KEEPALIVE, OPT_INT};
		case 10: return (struct opt){SOL_SOCKET, SO_OOBINLINE, OPT_INT};
		case 13: return (struct opt){SOL_SOCKET, SO_LINGER_SEC, OPT_LINGER};
		case 15: return (struct opt){SOL_SOCKET, SO_REUSEPORT, OPT_INT};
		case 16: return (struct opt){0, 0, OPT_PASSCRED};
		case 17: return (struct opt){0, 0, OPT_PEERCRED};
		case 18: return (struct opt){SOL_SOCKET, SO_RCVLOWAT, OPT_INT};
				case 20: return (struct opt){SOL_SOCKET, SO_RCVTIMEO, OPT_TV};
		case 21: return (struct opt){SOL_SOCKET, SO_SNDTIMEO, OPT_TV};
		case 30: return (struct opt){SOL_SOCKET, SO_ACCEPTCONN, OPT_INT};
		case 38: return (struct opt){0, 0, OPT_PROTOCOL};
		case 39: return (struct opt){0, 0, OPT_DOMAIN};
		case 11: case 12: case 14: return (struct opt){0, 0, OPT_IGNORE};  // NO_CHECK PRIORITY BSDCOMPAT
		}
		break;
	case IPPROTO_IP:
		switch (name) {
		case 1: return (struct opt){IPPROTO_IP, IP_TOS, OPT_INT};
		case 2: return (struct opt){IPPROTO_IP, IP_TTL, OPT_INT};
		case 3: return (struct opt){IPPROTO_IP, IP_HDRINCL, OPT_INT};
		// shortcut: accepted, no effect (IP-level control messages aren't translated); ping asks, then lives without
		case 7: case 12: return (struct opt){0, 0, OPT_IGNORE};  // IP_RETOPTS, IP_RECVTTL
		case 33: return (struct opt){IPPROTO_IP, IP_MULTICAST_TTL, OPT_INT};
		case 34: return (struct opt){IPPROTO_IP, IP_MULTICAST_LOOP, OPT_INT};
		case 10: case 11: return (struct opt){0, 0, OPT_IGNORE};  // MTU_DISCOVER, RECVERR
		}
		break;
	case IPPROTO_IPV6:
		switch (name) {
		case 26: return (struct opt){IPPROTO_IPV6, IPV6_V6ONLY, OPT_INT};
		case 16: return (struct opt){IPPROTO_IPV6, IPV6_UNICAST_HOPS, OPT_INT};
		case 18: return (struct opt){IPPROTO_IPV6, IPV6_MULTICAST_HOPS, OPT_INT};
		case 19: return (struct opt){IPPROTO_IPV6, IPV6_MULTICAST_LOOP, OPT_INT};
		case 67: return (struct opt){IPPROTO_IPV6, IPV6_TCLASS, OPT_INT};
		case 23: case 25: return (struct opt){0, 0, OPT_IGNORE};  // MTU_DISCOVER, RECVERR
		}
		break;
	case IPPROTO_TCP:
		switch (name) {
		case 1: return (struct opt){IPPROTO_TCP, TCP_NODELAY, OPT_INT};
		case 2: return (struct opt){IPPROTO_TCP, TCP_MAXSEG, OPT_INT};
		case 3: return (struct opt){IPPROTO_TCP, TCP_NOPUSH, OPT_INT};  // TCP_CORK
		case 4: return (struct opt){IPPROTO_TCP, TCP_KEEPALIVE, OPT_INT};  // TCP_KEEPIDLE
		case 5: return (struct opt){IPPROTO_TCP, TCP_KEEPINTVL, OPT_INT};
		case 6: return (struct opt){IPPROTO_TCP, TCP_KEEPCNT, OPT_INT};
		case 25: return (struct opt){IPPROTO_TCP, TCP_NOTSENT_LOWAT, OPT_INT};
		case 9: case 12: case 13: case 18: return (struct opt){0, 0, OPT_IGNORE};  // DEFER_ACCEPT QUICKACK CONGESTION USER_TIMEOUT
		}
		break;
	}
	return (struct opt){0, 0, OPT_NONE};
}

// The kernel id of a unix socket (own: 0, the connected peer's: 1), from Darwin's PROC_PIDFDSOCKETINFO. On iOS
// LOCAL_PEERPID names the app for every extension's socket, so SO_PEERCRED finds the peer process by this id:
// each process registers the sockets it connects or accepts with the kernel server (lk_regsock).
// struct socket_fdinfo offsets (MacOSX.sdk sys/proc_info.h; iPhoneOS.sdk has no header): size 792, psi.soi_so 160,
// psi.soi_family 184, psi.soi_proto.pri_un.unsi_conn_so 264. [VERIFY] the opaque ids match across processes on iOS
int proc_pidfdinfo(int pid, int fd, int flavor, void *buffer, int buffersize);
static uint64_t sock_id(int h, int peer) {
	uint8_t b[792];
	if (proc_pidfdinfo(getpid(), h, 3 /* PROC_PIDFDSOCKETINFO */, b, sizeof b) != (int)sizeof b) return 0;
	int fam;
	uint64_t id;
	memcpy(&fam, b + 184, 4);
	memcpy(&id, b + (peer ? 264 : 160), 8);
	return fam == AF_UNIX ? id : 0;
}
static void sock_register(int h) {
	uint64_t id = sock_id(h, 0);
	if (id) lk_regsock(id);
}

// Per-socket SO_PASSCRED flag (keyed by kernel socket id). Used by recvmsg_ to attach SCM_CREDENTIALS.
static pthread_mutex_t pcl = PTHREAD_MUTEX_INITIALIZER;
static uint64_t passcred_ids[64];
static int passcred_n;
// shortcut: closing any fd of a dup'd socket clears its flag; fine until guests dup SO_PASSCRED sockets
void lx_passcred_closed(int h) {
	if (!passcred_n) return;
	uint64_t id = sock_id(h, 0);
	if (!id) return;
	pthread_mutex_lock(&pcl);
	for (int i = 0; i < 64; i++) if (passcred_ids[i] == id) { passcred_ids[i] = 0; passcred_n--; }
	pthread_mutex_unlock(&pcl);
}
static int passcred_get(int h) {
	if (!passcred_n) return 0;
	uint64_t id = sock_id(h, 0);
	if (!id) return 0;
	int found = 0;
	pthread_mutex_lock(&pcl);
	for (int i = 0; i < 64; i++) if (passcred_ids[i] == id) { found = 1; break; }
	pthread_mutex_unlock(&pcl);
	return found;
}
static int passcred_set(int h, int on) {
	uint64_t id = sock_id(h, 0);
	if (!id) return 0;
	int r = 0;
	pthread_mutex_lock(&pcl);
	int free_ = -1;
	for (int i = 0; i < 64; i++) {
		if (passcred_ids[i] == id) { if (!on) { passcred_ids[i] = 0; passcred_n--; } pthread_mutex_unlock(&pcl); return 0; }
		if (!passcred_ids[i] && free_ < 0) free_ = i;
	}
	if (on) { if (free_ >= 0) { passcred_ids[free_] = id; passcred_n++; } else r = -12; }  // ENOMEM: table full
	pthread_mutex_unlock(&pcl);
	return r;
}

static void peercred_of(int h, int32_t cred[3]) {
	pid_t hp = 0;
	socklen_t pl = sizeof hp;
	cred[0] = cred[1] = cred[2] = 0;
	uint64_t peer = sock_id(h, 1);
	long sp = peer ? lk_sockpid(peer) : 0;
	if (sp > 0) cred[0] = (int32_t)sp;
	else if (!getsockopt(h, SOL_LOCAL, LOCAL_PEERPID, &hp, &pl) && hp > 0)
		cred[0] = hp == getpid() ? (int32_t)lx_getpid() : (int32_t)lk_peerpid(hp);
	if (!cred[0]) cred[0] = (int32_t)lx_getpid();  // unknown: socketpair semantics (the creator, usually us)
	// uid, gid: the peer's effective ids now (Linux: at connect time); dbus policies (own/send by user) use them
	if (cred[0] == (int32_t)lx_getpid()) cred[1] = (int32_t)lx_cred.u[1], cred[2] = (int32_t)lx_cred.g[1];
	else {
		long c = lk_getcred(cred[0]);
		if (c >= 0) cred[1] = (int32_t)(c >> 32), cred[2] = (int32_t)(uint32_t)c;
	}
}

static long getsockopt_(int h, int kind, long level, long name, void *val, uint32_t *lenp) {
	struct opt o = opt_of(level, name);
	if (!lenp) return -14;
	if (level == L_SOL_SOCKET && ((name == 3 && kind == LX_DEV_SEQPACKET) || name == 19)) {  // SO_TYPE; SNDLOWAT is 1
		int iv1 = name == 3 ? 5 : 1;
		memcpy(val, &iv1, *lenp < 4 ? *lenp : 4);
		*lenp = 4;
		return 0;
	}
	int iv = 0;
	socklen_t l = sizeof iv;
	switch (o.kind) {
	case OPT_NONE: return -92;
	case OPT_IGNORE: iv = 0; break;
	case OPT_INT: if (getsockopt(h, o.level, o.name, &iv, &l)) return lx_err(errno); break;
	case OPT_ERROR:
		if (getsockopt(h, SOL_SOCKET, SO_ERROR, &iv, &l)) return lx_err(errno);
		iv = iv ? (int)-lx_err(iv) : 0;
		break;
	case OPT_DOMAIN: case OPT_PROTOCOL: {
		struct sockaddr_storage ss;
		socklen_t sl = sizeof ss;
		int type = 0;
		if (getsockname(h, (struct sockaddr *)&ss, &sl)) return lx_err(errno);
		getsockopt(h, SOL_SOCKET, SO_TYPE, &type, &l);
		int fam = ss.ss_family == AF_INET6 ? L_AF_INET6 : ss.ss_family == AF_INET ? L_AF_INET : L_AF_UNIX;
		if (o.kind == OPT_DOMAIN) iv = fam;
		else iv = fam == L_AF_UNIX ? 0 : type == SOCK_STREAM ? IPPROTO_TCP : type == SOCK_DGRAM ? IPPROTO_UDP : 0;
		break;
	}
	case OPT_TV: {
		struct timeval tv;
		socklen_t tl = sizeof tv;
		if (getsockopt(h, o.level, o.name, &tv, &tl)) return lx_err(errno);
		int64_t out[2] = {tv.tv_sec, tv.tv_usec};
		uint32_t n = *lenp < 16 ? *lenp : 16;
		memcpy(val, out, n);
		*lenp = 16;
		return 0;
	}
	case OPT_LINGER: {
		struct linger lg;
		socklen_t ll = sizeof lg;
		if (getsockopt(h, o.level, o.name, &lg, &ll)) return lx_err(errno);
		uint32_t n = *lenp < 8 ? *lenp : 8;
		memcpy(val, &lg, n);
		*lenp = 8;
		return 0;
	}
	case OPT_PASSCRED: iv = passcred_get(h); break;
	case OPT_PEERCRED: {  // pid: Darwin's LOCAL_PEERPID mapped to the guest pid running there.
		// Like Linux, a socketpair reports its creator (glycin's D-Bus server checks this, pid 0 failed it) [VERIFY on iOS]
		int32_t cred[3];
		peercred_of(h, cred);
		uint32_t n = *lenp < 12 ? *lenp : 12;
		memcpy(val, cred, n);
		*lenp = 12;
		return 0;
	}
	}
	uint32_t n = *lenp < 4 ? *lenp : 4;
	memcpy(val, &iv, n);
	*lenp = 4;
	return 0;
}

// A stream socket with nothing left at the other end: the attempt to connect failed, or the peer reset it. Peeking
// leaves SO_ERROR for the guest.
static int cut_off(int h) {
	struct sockaddr_storage ss;
	socklen_t sl = sizeof ss, tl = sizeof(int);
	int ty = 0;
	char c;
	if (getsockopt(h, SOL_SOCKET, SO_TYPE, &ty, &tl) || ty != SOCK_STREAM || !getpeername(h, (struct sockaddr *)&ss, &sl)) return 0;
	return recv(h, &c, 1, MSG_PEEK | MSG_DONTWAIT) >= 0 || (errno != ENOTCONN && errno != EAGAIN);
}

// Darwin refuses options (EINVAL) on such a socket; Linux takes them, and callers (redis-cli, nginx) want to hear
// about the connection from the next read instead.
static long sso(int h, int level, int name, const void *v, socklen_t n) {
	if (!setsockopt(h, level, name, v, n)) return 0;
	int e = errno;
	return e == EINVAL && cut_off(h) ? 0 : lx_err(e);
}

static long setsockopt_(int h, int kind, long level, long name, const void *val, uint32_t len) {
	struct opt o = opt_of(level, name);
	switch (o.kind) {
	case OPT_NONE: return -92;
	case OPT_IGNORE: return 0;
	case OPT_INT: {
		if (len < 4 && !(level == IPPROTO_IP && len == 1)) return -22;
		int iv = 0;
		memcpy(&iv, val, len < 4 ? len : 4);
		// below the seqpacket mark the host would lower it (and the socket stop being one)
		if (kind == LX_DEV_SEQPACKET && o.level == SOL_SOCKET && o.name == SO_SNDBUF && iv < SEQ_LOWAT * 2) iv = SEQ_LOWAT * 2;
		return sso(h, o.level, o.name, &iv, sizeof iv);
	}
	case OPT_TV: {
		if (len < 16) return -22;
		int64_t in[2];
		memcpy(in, val, 16);
		struct timeval tv = {.tv_sec = in[0], .tv_usec = (int)in[1]};
		return sso(h, o.level, o.name, &tv, sizeof tv);
	}
	case OPT_LINGER: {
		if (len < 8) return -22;
		struct linger lg;
		memcpy(&lg, val, 8);
		return sso(h, o.level, o.name, &lg, sizeof lg);
	}
	case OPT_PASSCRED: {
		if (len < 4) return -22;
		int iv = 0;
		memcpy(&iv, val, 4);
		return passcred_set(h, iv != 0);
	}
	default: return -92;  // read-only: ERROR, DOMAIN, PROTOCOL, PEERCRED
	}
}

// ---- msghdr ----

struct l_msghdr { void *name; uint32_t namelen, pad0; struct iovec *iov; uint64_t iovlen; void *control;
                  uint64_t controllen; int32_t flags, pad1; };
struct l_cmsg { uint64_t len; int32_t level, type; };
#define L_CMSG_ALIGN(n) (((n) + 7) & ~(uint64_t)7)

static long sendmsg_(int h, int kind, const struct l_msghdr *lm, long lflags) {
	struct haddr a;
	struct msghdr m = {0};
	if (lm->name && lm->namelen) {
		long e = sa_in(lm->name, lm->namelen, &a, 0);
		if (e < 0) return e;
		m.msg_name = &a.ss;
		m.msg_namelen = a.len;
	}
	m.msg_iov = lm->iov;
	m.msg_iovlen = (int)lm->iovlen;
	uint8_t cbuf[1024];
	socklen_t cl = 0;
	uint32_t cred[3];
	int have_cred = 0;
	if (lm->control && lm->controllen >= sizeof(struct l_cmsg)) {
		for (uint64_t off = 0; off + sizeof(struct l_cmsg) <= lm->controllen;) {
			struct l_cmsg lc;
			memcpy(&lc, (uint8_t *)lm->control + off, sizeof lc);
			if (lc.len < sizeof lc || off + lc.len > lm->controllen) break;
			const uint8_t *data = (uint8_t *)lm->control + off + sizeof lc;
			size_t dl = lc.len - sizeof lc;
			if (lc.level == L_SOL_SOCKET && lc.type == 1) {  // SCM_RIGHTS
				size_t nfd = dl / 4;
				if (cl + CMSG_SPACE(nfd * 4) > sizeof cbuf) return -105;
				struct cmsghdr *c = (struct cmsghdr *)(cbuf + cl);
				c->cmsg_len = CMSG_LEN(nfd * 4);
				c->cmsg_level = SOL_SOCKET;
				c->cmsg_type = SCM_RIGHTS;
				for (size_t i = 0; i < nfd; i++) {
					int32_t gfd;
					memcpy(&gfd, data + i * 4, 4);
					int hf = lx_fd_host(gfd);
					if (hf < 0) return -9;
					memcpy(CMSG_DATA(c) + i * 4, &hf, 4);
				}
				cl += CMSG_SPACE(nfd * 4);
			}
			if (lc.level == L_SOL_SOCKET && lc.type == 2 && dl >= 12) {  // SCM_CREDENTIALS: our own, root any
				memcpy(cred, data, 12);
				int own_u = cred[1] == lx_cred.u[0] || cred[1] == lx_cred.u[1] || cred[1] == lx_cred.u[2];
				int own_g = cred[2] == lx_cred.g[0] || cred[2] == lx_cred.g[1] || cred[2] == lx_cred.g[2];
				if (lx_cred.u[1] && (cred[0] != (uint32_t)lx_getpid() || !own_u || !own_g)) return -1;
				have_cred = 1;
			}
			// shortcut: other control messages are dropped
			off += L_CMSG_ALIGN(lc.len);
		}
	}
	if (cl) { m.msg_control = cbuf; m.msg_controllen = cl; }
	if (kind == LX_DEV_SEQPACKET) return seq_send(h, &m, lflags, have_cred ? cred : NULL);  // no SIGPIPE, as Linux
	ssize_t v = sendmsg(h, &m, msg_in(lflags));
	long r = v < 0 ? lx_err(errno) : v;
	// what only unix datagrams do: a full or vanished receiver
	if (v < 0 && (errno == ENOBUFS || errno == ECONNRESET || errno == ENOTCONN || errno == EDESTADDRREQ) && unix_dgram(h))
		return dgram_send(h, &m, lflags);
	return pipe_check(r, lflags);
}

static long recvmsg_(int h, int kind, struct l_msghdr *lm, long lflags) {
	union hsa ss;
	struct msghdr m = {0};
	if (lm->name) { m.msg_name = &ss; m.msg_namelen = sizeof ss; }
	m.msg_iov = lm->iov;
	m.msg_iovlen = (int)lm->iovlen;
	uint8_t cbuf[1024];
	if (lm->control && lm->controllen) {
		m.msg_control = cbuf;
		m.msg_controllen = (socklen_t)(lm->controllen < sizeof cbuf ? lm->controllen : sizeof cbuf);
	}
	ssize_t v;
	uint32_t from[3] = {0};
	if (kind == LX_DEV_SEQPACKET) {
		if (lm->name) m.msg_namelen = 0;
		long k = seq_recv(h, &m, lflags, from);
		if (k < 0) return k;
		v = (ssize_t)k;
	} else {
		int full = -1, ty = 0;
		socklen_t tl = sizeof ty, fl2 = sizeof full;
		// MSG_TRUNC on a datagram socket: the datagram's length (Darwin does not take the flag)
		if ((lflags & 0x20) && !getsockopt(h, SOL_SOCKET, SO_TYPE, &ty, &tl) && ty == SOCK_DGRAM) {
			char c;
			if (recv(h, &c, 1, msg_in(lflags) | MSG_PEEK) < 0) return lx_err(errno);
			if (getsockopt(h, SOL_SOCKET, SO_NREAD, &full, &fl2)) full = -1;
		}
		while ((v = recvmsg(h, &m, msg_in(lflags))) < 0) {
			if (errno != ECONNRESET || !unix_dgram(h)) return lx_err(errno);
			set_refused(h);  // a datagram receiver hears nothing of its peer's end on Linux: wait on
		}
		if (full > v) v = full;
	}
	if (v >= 20 && m.msg_iovlen >= 1 && m.msg_iov[0].iov_len >= 20 && ((uint8_t *)m.msg_iov[0].iov_base)[9] == 1 &&
	    is_icmp(h)) {  // drop the IPv4 header
		uint8_t *b = m.msg_iov[0].iov_base;
		size_t hl = (size_t)(b[0] & 0xf) * 4;
		// shortcut: only when the whole datagram sits in the first iovec (recvfrom; ping uses that)
		if (b[0] >> 4 == 4 && b[9] == 1 && hl >= 20 && (size_t)v <= m.msg_iov[0].iov_len && (size_t)v >= hl) {
			memmove(b, b + hl, (size_t)v - hl);
			v -= (ssize_t)hl;
		}
	}
	if (lm->name) {  // a unix sender without a name: length 0, not just the family
		struct sockaddr_un *u = (struct sockaddr_un *)&ss;
		if (!m.msg_namelen || (u->sun_family == AF_UNIX && (m.msg_namelen <= offsetof(struct sockaddr_un, sun_path) || !u->sun_path[0])))
			lm->namelen = 0;
		else sa_out((struct sockaddr *)&ss, m.msg_namelen, lm->name, &lm->namelen);
	}
	int fl = msg_out(m.msg_flags);  // carries MSG_CTRUNC from the host cbuf
	uint64_t used = 0;
	uint64_t cap = lm->control ? (lm->controllen < sizeof cbuf ? lm->controllen : sizeof cbuf) : 0;
	if (passcred_get(h) && (kind != LX_DEV_SEQPACKET || from[0])) {  // SCM_CREDENTIALS, before any SCM_RIGHTS
		int32_t cred[3] = {0};
		int ty = 0;
		socklen_t tl = sizeof ty;
		size_t want = 0;
		for (int i = 0; i < m.msg_iovlen; i++) want += m.msg_iov[i].iov_len;
		getsockopt(h, SOL_SOCKET, SO_TYPE, &ty, &tl);
		// end of a stream: Linux still attaches one, all zero; SOCK_SEQPACKET gets none there, and each message's own
		if (kind == LX_DEV_SEQPACKET) memcpy(cred, from, sizeof cred);
		else if (v || !want || ty != SOCK_STREAM) peercred_of(h, cred);
		uint64_t need = sizeof(struct l_cmsg) + sizeof cred, room = lm->control ? lm->controllen : 0;
		if (room < need) fl |= 0x8;  // MSG_CTRUNC, with as much of it as fits
		if (room >= sizeof(struct l_cmsg)) {
			struct l_cmsg lc = {room < need ? room : need, L_SOL_SOCKET, 2};
			memcpy(lm->control, &lc, sizeof lc);
			memcpy((uint8_t *)lm->control + sizeof lc, cred, lc.len - sizeof lc);
			used = L_CMSG_ALIGN(need) < room ? L_CMSG_ALIGN(need) : room;
		}
	}
	if (m.msg_control && m.msg_controllen) {
		for (struct cmsghdr *c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c)) {
			if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) continue;
			size_t nfd = (c->cmsg_len - CMSG_LEN(0)) / 4;
			int32_t *hfds = (int32_t *)CMSG_DATA(c);
			uint64_t need = sizeof(struct l_cmsg) + nfd * 4;
			size_t fit = nfd;
			if (used + need > cap) {
				fit = cap > used + sizeof(struct l_cmsg) ? (cap - used - sizeof(struct l_cmsg)) / 4 : 0;
				fl |= 0x8;  // MSG_CTRUNC
			}
			uint8_t *out = (uint8_t *)lm->control + used;
			for (size_t i = 0; i < nfd; i++) {
				int32_t hf;
				memcpy(&hf, hfds + i, 4);
				if (i >= fit) { close(hf); continue; }
				long g = lx_fd_install(hf, 0, -1, !!(lflags & L_MSG_CMSG_CLOEXEC), sock_kind(hf));
				if (g < 0) { fit = i; fl |= 0x8; continue; }  // RLIMIT_NOFILE: the rest is dropped
				int32_t gi = (int32_t)g;
				memcpy(out + sizeof(struct l_cmsg) + i * 4, &gi, 4);
			}
			if (fit) {
				struct l_cmsg lc = {sizeof(struct l_cmsg) + fit * 4, L_SOL_SOCKET, 1};
				memcpy(out, &lc, sizeof lc);
				used += L_CMSG_ALIGN(lc.len);
			}
		}
	}
	lm->controllen = used;
	lm->flags = fl;
	return v;
}

// recvmmsg / sendmmsg: one recvmsg / sendmsg per element (through sys_net: netlink sockets too)
struct l_mmsghdr { struct l_msghdr hdr; uint32_t len; };
#define L_MSG_WAITFORONE 0x10000

static uint64_t mono(void) { return clock_gettime_nsec_np(CLOCK_MONOTONIC); }

static long mmsg(int recv_, struct lx_regs *r) {
	struct l_mmsghdr *v = (struct l_mmsghdr *)A(1);
	uint32_t vlen = (uint32_t)A(2) > 1024 ? 1024 : (uint32_t)A(2), flags = (uint32_t)A(3), n = 0;
	struct timespec *to = recv_ ? (struct timespec *)A(4) : NULL;
	uint64_t end = 0;
	if (to) {
		if (to->tv_sec < 0 || to->tv_nsec < 0 || to->tv_nsec >= 1000000000) return -22;
		end = mono() + (to->tv_sec > 1000000000 ? 1000000000ull : (uint64_t)to->tv_sec) * 1000000000u + (uint64_t)to->tv_nsec;
	}
	long e = 0;
	while (n < vlen) {
		struct lx_regs q = {.x = {A(0), (uint64_t)&v[n].hdr, flags & ~L_MSG_WAITFORONE}};
		int h;
		e = sys_net(recv_ ? 212 : 211, &q, &h);
		if (e < 0) break;
		v[n++].len = (uint32_t)e;
		if (flags & L_MSG_WAITFORONE) flags |= 0x40;  // MSG_DONTWAIT
		if (to) {  // as Linux: looked at only after a datagram, and what is left is written back
			uint64_t now = mono(), left = end > now ? end - now : 0;
			to->tv_sec = (time_t)(left / 1000000000u);
			to->tv_nsec = (long)(left % 1000000000u);
			if (!left) break;
		}
	}
	// shortcut: an error after the first message is dropped (Linux reports it at the socket's next call)
	return n ? (long)n : e;
}

// ---- syscalls ----

// Linux socket type (low bits) -> Darwin. AF_UNIX SOCK_SEQPACKET is framed over a stream (above).
static int sock_type(int dom, uint64_t t) {
	int ty = (int)(t & 0xf);
	return dom == AF_UNIX && ty == 5 ? SOCK_STREAM : ty;
}
// Readies a new unix socket -> its lx_file.tty
static int unix_setup(int s, int dom, uint64_t t) {
	if (dom != AF_UNIX) return 0;
	if ((t & 0xf) == 5) { seq_setup(s); return LX_DEV_SEQPACKET; }
	if ((t & 0xf) == 2) big_bufs(s, 212992);  // Darwin's default stops datagrams at 2 KiB
	return 0;
}

// A unix datagram socket connected to itself: what is written to it is read back from it, by any holder of the fd.
int lx_self_dgram(void) {
	static _Atomic unsigned seq;
	struct haddr a = {0};
	struct sockaddr_un *u = (struct sockaddr_un *)&a.ss;
	// the name only lives until connect: the process's own temp dir (an extension may not bind in the app's)
	char path[1200];
	const char *tmp = getenv("TMPDIR");
	snprintf(path, sizeof path, "%s/lxev-%d-%u", tmp && *tmp ? tmp : "/tmp", getpid(), seq++);
	size_t off = offsetof(struct sockaddr_un, sun_path), pl = strlen(path);
	if (off + pl + 1 > sizeof a.big) return -36;
	u->sun_family = AF_UNIX;
	memcpy(u->sun_path, path, pl + 1);
	u->sun_len = (unsigned char)(off + pl + 1);
	int sk = socket(AF_UNIX, SOCK_DGRAM, 0);
	if (sk < 0) return (int)lx_err(errno);
	unlink(path);
	if (bind(sk, (struct sockaddr *)u, u->sun_len) || connect(sk, (struct sockaddr *)u, u->sun_len)) {
		int e = (int)lx_err(errno); close(sk); unlink(path); return e;
	}
	unlink(path);  // the connection stays; the name is not needed
	return sk;
}

// Linux autobind: an abstract name of 5 hex digits
static long bind_auto(int h) {
	for (int i = 0; i < 64; i++) {
		struct { uint16_t fam; char p[7]; } g = {L_AF_UNIX, {0}};
		snprintf(g.p + 1, 6, "%05x", arc4random() & 0xfffff);
		struct haddr a;
		long e = sa_in((const uint8_t *)&g, 8, &a, 1);
		if (e) return e;
		if (!bind(h, (struct sockaddr *)&a.ss, a.len)) return 0;
		if ((errno == EPERM || errno == EACCES) && !lk_is_server()) return lk_sockop(0, h, &a.ss, a.len);
		if (errno == EINVAL) return 0;  // bound already
		if (errno != EADDRINUSE) return lx_err(errno);
	}
	return -28;
}

long sys_net(long nr, struct lx_regs *r, int *handled) {
	*handled = 1;
	int h = -1;
	if ((nr >= 200 && nr <= 212) || nr == 242 || nr == 243 || nr == 269) {
		h = lx_fd_host((int)A(0));
		if (h < 0) return -9;
	}
	int ty = h >= 0 ? lx_fd_tty((int)A(0)) : 0;
	if (nr == 243 || nr == 269) return mmsg(nr == 243, r);
	if (ty == LX_DEV_NETLINK || ty == LX_DEV_NLROUTE || ty == LX_DEV_NLMON) {
		long v = lx_nl_call(nr, r, h, ty == LX_DEV_NLMON ? 2 : ty == LX_DEV_NLROUTE, handled);
		if (*handled) return v;
		*handled = 1;
	}
	switch (nr) {
	case 198: {  // socket(domain, type, protocol)
		int dom = A(0) == L_AF_UNIX ? AF_UNIX : A(0) == L_AF_INET ? AF_INET : A(0) == L_AF_INET6 ? AF_INET6 : -1;
		if (A(0) == 16) return lx_nl_socket((long)A(1), (long)A(2));  // AF_NETLINK
		if (dom < 0) return -97;
		int s = socket(dom, sock_type(dom, A(1)), (int)A(2));
		if (s < 0) return lx_err(errno);
		return install(s, (long)A(1), unix_setup(s, dom, A(1)));
	}
	case 199: {  // socketpair(domain, type, protocol, sv)
		if (A(0) != L_AF_UNIX) return -97;
		int sv[2];
		if (socketpair(AF_UNIX, sock_type(AF_UNIX, A(1)), (int)A(2), sv)) return lx_err(errno);
		int k0 = unix_setup(sv[0], AF_UNIX, A(1)), k1 = unix_setup(sv[1], AF_UNIX, A(1));
		long a = install(sv[0], (long)A(1), k0);
		if (a < 0) { close(sv[1]); return a; }
		long b = install(sv[1], (long)A(1), k1);
		if (b < 0) { lx_fd_close((int)a); return b; }
		((int32_t *)A(3))[0] = (int32_t)a;
		((int32_t *)A(3))[1] = (int32_t)b;
		return 0;
	}
	case 200: case 203: {  // bind, connect
		struct haddr a;
		if (nr == 200 && A(2) == 2 && A(1) && *(const uint16_t *)A(1) == L_AF_UNIX) return bind_auto(h);
		long e = sa_in((const uint8_t *)A(1), (uint32_t)A(2), &a, nr == 200);
		if (e < 0) return e;
		int v = nr == 200 ? bind(h, (struct sockaddr *)&a.ss, a.len) : connect(h, (struct sockaddr *)&a.ss, a.len);
		// an extension's sandbox denies unix sockets in the app's container (the guest root): the kernel server in
		// the app binds/connects the same socket for it
		if (v && (errno == EPERM || errno == EACCES) && a.ss.ss_family == AF_UNIX && !lk_is_server()) {
			long r2 = lk_sockop(nr == 203, h, &a.ss, a.len);
			if (!r2 && nr == 203) sock_register(h);
			if (!r2 && nr == 200) {  // and with its own umask: the caller's, which decides who may connect
				mode_t um = umask(0);
				umask(um);
				chmod((const char *)a.big + offsetof(struct sockaddr_un, sun_path), 0777 & ~um);
				own_socket(&a);
			}
			return r2;
		}
		if (!v && nr == 203 && a.ss.ss_family == AF_UNIX) sock_register(h);
		if (!v && nr == 200 && a.ss.ss_family == AF_UNIX) own_socket(&a);
		// asked again after a non-blocking attempt that failed (hiredis does): Linux answers with the attempt's error
		if (nr == 203 && (a.ss.ss_family == AF_INET || a.ss.ss_family == AF_INET6) &&
		    (v ? errno == EINVAL || errno == EISCONN : fcntl(h, F_GETFL) & O_NONBLOCK)) {
			int e2 = v ? errno : 0, pend = 0;
			socklen_t pl = sizeof pend;
			if (cut_off(h)) return !getsockopt(h, SOL_SOCKET, SO_ERROR, &pend, &pl) && pend ? lx_err(pend) : -103;  // ECONNABORTED
			errno = e2;
		}
		return v ? lx_err(errno) : 0;
	}
	case 201: return listen(h, (int)A(1)) ? lx_err(errno) : 0;
	case 202: case 242: {  // accept, accept4(fd, addr, len, flags)
		union hsa ss;
		socklen_t sl = sizeof ss;
		if (!lx_fd_room(1)) return -24;  // the connection stays queued
		int c = accept(h, (struct sockaddr *)&ss, &sl);
		if (c < 0) return lx_err(errno);
		if (ss.ss.ss_family == AF_UNIX) sock_register(c);
		if (A(1)) sa_out((struct sockaddr *)&ss, sl, (uint8_t *)A(1), (uint32_t *)A(2));
		if (ty == LX_DEV_SEQPACKET) seq_setup(c);
		return install(c, nr == 242 ? (long)A(3) : 0, ty == LX_DEV_SEQPACKET ? ty : 0);
	}
	case 204: case 205: {  // getsockname, getpeername
		union hsa ss;
		socklen_t sl = sizeof ss;
		if ((nr == 204 ? getsockname : getpeername)(h, (struct sockaddr *)&ss, &sl)) return lx_err(errno);
		sa_out((struct sockaddr *)&ss, sl, (uint8_t *)A(1), (uint32_t *)A(2));
		return 0;
	}
	case 206: {  // sendto(fd, buf, len, flags, addr, alen)
		struct iovec iov = {(void *)A(1), A(2)};
		struct l_msghdr lm = {.name = (void *)A(4), .namelen = (uint32_t)A(5), .iov = &iov, .iovlen = 1};
		return sendmsg_(h, ty, &lm, (long)A(3));
	}
	case 207: {  // recvfrom(fd, buf, len, flags, addr, alen)
		struct iovec iov = {(void *)A(1), A(2)};
		struct l_msghdr lm = {.name = (void *)A(4), .namelen = A(5) ? *(uint32_t *)A(5) : 0, .iov = &iov, .iovlen = 1};
		if (!A(5)) lm.name = NULL;
		long v = recvmsg_(h, ty, &lm, (long)A(3));
		if (v >= 0 && A(5)) *(uint32_t *)A(5) = lm.namelen;
		return v;
	}
	case 208: return setsockopt_(h, ty, (long)A(1), (long)A(2), (const void *)A(3), (uint32_t)A(4));
	case 209: return getsockopt_(h, ty, (long)A(1), (long)A(2), (void *)A(3), (uint32_t *)A(4));
	case 210: return shutdown(h, (int)A(1)) ? lx_err(errno) : 0;
	case 211: return sendmsg_(h, ty, (const struct l_msghdr *)A(1), (long)A(2));
	case 212: return recvmsg_(h, ty, (struct l_msghdr *)A(1), (long)A(2));
	}
	*handled = 0;
	return 0;
}

// read, write, readv, writev where sockets differ from files: seqpacket framing, a full unix datagram receiver
long lx_sock_rw(long nr, struct lx_regs *r, int h, int kind) {
	struct iovec one = {(void *)A(1), A(2)}, *iov = nr == 63 || nr == 64 ? &one : (struct iovec *)A(1);
	int cnt = nr == 63 || nr == 64 ? 1 : (int)A(2);
	if (cnt < 0 || cnt > 1024) return -22;
	struct l_msghdr lm = {.iov = iov, .iovlen = (uint64_t)cnt};
	return nr == 63 || nr == 65 ? recvmsg_(h, kind, &lm, 0) : sendmsg_(h, kind, &lm, 0);
}

// /etc/resolv.conf from the host's DNS servers, rewritten at every start like a container runtime does. A file
// the user wrote (first line not lxk's marker) is kept.
void lx_net_resolv_conf(void) {
	char p[1024];
	if (lx_path(-100, "/etc/resolv.conf", p, sizeof p) < 0) return;
	FILE *f = fopen(p, "r");
	if (f) {
		char l[16] = {0};
		int mine = fgets(l, sizeof l, f) && !strncmp(l, "# lxk", 5);
		fclose(f);
		if (!mine) return;
	}
	struct __res_state st;
	memset(&st, 0, sizeof st);
	if (res_ninit(&st)) { LOG("[lxk] dns: no host resolver config"); return; }
	union res_sockaddr_union sv[8];
	int n = res_getservers(&st, sv, 8);
	res_ndestroy(&st);
	char out[1024];
	int k = snprintf(out, sizeof out, "# lxk: host DNS servers, rewritten at start; remove this line to keep your own\n");
	int got = 0;
	for (int i = 0; i < n && k < (int)sizeof out - 64; i++) {
		char a[64];
		if (sv[i].sin.sin_family == AF_INET) inet_ntop(AF_INET, &sv[i].sin.sin_addr, a, sizeof a);
		else if (sv[i].sin6.sin6_family == AF_INET6 && !IN6_IS_ADDR_LINKLOCAL(&sv[i].sin6.sin6_addr))
			inet_ntop(AF_INET6, &sv[i].sin6.sin6_addr, a, sizeof a);
		else continue;  // link-local v6 needs a scope id musl cannot resolve here
		k += snprintf(out + k, sizeof out - (size_t)k, "nameserver %s\n", a);
		got++;
	}
	if (!got) { LOG("[lxk] dns: host resolver lists no usable servers"); return; }
	if ((f = fopen(p, "w"))) { fputs(out, f); fclose(f); }
}

// Sockets: Linux socket syscalls on host (Darwin) sockets. Translated: address families and sockaddr layout
// (Linux has no sa_len; AF_INET6 is 10 vs 30; unix paths live under the guest root), SOCK_* type flags, MSG_*
// flags, msghdr and cmsg layout (SCM_RIGHTS fds go through the guest fd table), and socket option numbers.
#ifndef __APPLE_USE_RFC_3542  // IPV6_RECVPKTINFO and friends (the app's Package.swift sets it)
#define __APPLE_USE_RFC_3542
#endif
#include "lxk.h"
#include <errno.h>
#include <net/if.h>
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
#include <sys/event.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/xattr.h>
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

static void kept_forget(int h);
static int cut_off(int h);

// ---- sockaddr ----

// Darwin takes AF_UNIX addresses longer than struct sockaddr_un (sun_len up to 255): app container paths are
// often past its 104-byte sun_path. [VERIFY] on iOS for bind/connect with ~150-byte paths.
union hsa { struct sockaddr_storage ss; uint8_t big[256]; };  // room for a long AF_UNIX name
struct haddr {
	union { struct sockaddr_storage ss; uint8_t big[256]; };
	socklen_t len;
	int abs;  // an abstract name
};

// Linux abstract unix names (leading NUL) have no Darwin equivalent: they become socket files in one directory,
// named after the name so that it can be told back ('A' + escaped name; 'H' + hash where that is too long for a
// path, then reported as unnamed). A file whose socket is gone is stale: the next bind of the name removes it.
static void abstract_dir(char *out, size_t cap) { snprintf(out, cap, "%s/abstract-sockets", lxk_cfg->cache); }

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

// ---- connections waiting for a unix server ----
// Darwin refuses a connection (ECONNREFUSED) when the server's queue is full; Linux lets a blocking connect wait and
// says EAGAIN to others. Darwin does not tell a full queue from a socket that does not listen, so listen() leaves a
// mark on the socket's file. shortcut: the waiting is polling, up to 10 ms apart.
#define LISTENS "lxk.listens"
static void mark_listening(int h) {
	union hsa u;
	socklen_t l = sizeof u;
	const char *p = (const char *)u.big + offsetof(struct sockaddr_un, sun_path);
	if (getsockname(h, (struct sockaddr *)&u.ss, &l) || u.ss.ss_family != AF_UNIX || l <= offsetof(struct sockaddr_un, sun_path)) return;
	u.big[l < sizeof u ? l : sizeof u - 1] = 0;
	if (*p) setxattr(p, LISTENS, "", 0, 0, XATTR_NOFOLLOW);  // [VERIFY] on iOS from an extension
}

static long unix_connect_once(int h, const struct haddr *a) {
	long r = connect(h, (const struct sockaddr *)&a->ss, a->len) ? lx_err(errno) : 0;
	// an extension's sandbox denies unix sockets in the app's container (the guest root): the kernel server in the
	// app connects the same socket for it
	if ((r == -1 || r == -13) && !lk_is_server()) r = lk_sockop(1, h, &a->ss, a->len);
	return r;
}
// Is the socket file one that no socket holds any more? A datagram connect tells whatever its type: ECONNREFUSED if so,
// EPROTOTYPE if not. -1: no telling
static int unix_dead(const struct haddr *a) {
	int s = socket(AF_UNIX, SOCK_DGRAM, 0);
	if (s < 0) return -1;
	long r = unix_connect_once(s, a);
	close(s);
	return r == -111;
}
static int queue_full(const struct haddr *a) {  // refused: is the server there, and listening?
	return getxattr((const char *)a->big + offsetof(struct sockaddr_un, sun_path), LISTENS, NULL, 0, 0, XATTR_NOFOLLOW) >= 0 && !unix_dead(a);
}
static long unix_connect(int h, const struct haddr *a) {
	struct timeval to = {0};
	socklen_t tl = sizeof to;
	uint64_t end = 0;
	for (useconds_t us = 100;; us = us < 10000 ? us * 2 : us) {
		long r = unix_connect_once(h, a);
		if (r != -111 || !queue_full(a)) return r;
		if (fcntl(h, F_GETFL) & O_NONBLOCK) return -11;
		uint64_t now = clock_gettime_nsec_np(CLOCK_MONOTONIC);
		if (!end) {
			getsockopt(h, SOL_SOCKET, SO_SNDTIMEO, &to, &tl);
			end = to.tv_sec || to.tv_usec ? now + (uint64_t)to.tv_sec * 1000000000u + (uint64_t)to.tv_usec * 1000u : ~0ull;
		}
		if (now >= end) return -11;
		if (atomic_load(&lx_exiting) || lx_signal_deliverable(lx_self())) return -4;
		usleep(us);
	}
}

static long sa_in(const uint8_t *g, uint32_t glen, struct haddr *h, int for_bind) {
	memset(h, 0, sizeof *h);
	if (!g || glen < 2 || glen > 128) return -22;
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
		h->abs = abs_;
		if (abs_ && for_bind) {
			abstract_dir(host, sizeof host);
			mkdir(host, 0700);
			if (unix_dead(h) == 1) unlink((const char *)h->big + off);  // a name nobody holds any more
		}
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
// The guest's buffer g of *glen bytes gets the address, *glen its length: 0, -14 or -22
static long sa_out(const struct sockaddr *h, socklen_t hl, uint8_t *g, uint32_t *glen) {
	uint32_t room;
	if (lx_copy(&room, glen, sizeof room)) return -14;
	if ((int32_t)room < 0) return -22;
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
	return lx_copy(g, tmp, room < n ? room : n) || lx_copy(glen, &n, sizeof n) ? -14 : 0;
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
// libwayland sends with MSG_DONTWAIT on blocking sockets: a compositor would hang on one client that does not read
static int send_in(long f) { return msg_in(f) | (f & 0x40 ? LX_SEND_NOW : 0); }
static int is_unix(int h);
// sendmsg on a stream. Darwin says EMSGSIZE when the control data do not fit now (a unix socket's limit shrinks as its
// peer's queue fills): Linux waits for room, or says EAGAIN
static ssize_t stream_sendmsg(int h, const struct msghdr *m, int flags) {
	for (;;) {
		ssize_t v = sendmsg(h, m, flags);
		int full = 0;
		socklen_t l = sizeof full;
		if (v >= 0 || errno != EMSGSIZE || !m->msg_controllen) return v;
		if (!is_unix(h) || getsockopt(h, SOL_SOCKET, SO_SNDBUF, &full, &l) || m->msg_controllen > (socklen_t)full) return errno = EMSGSIZE, -1;  // (tells the whole size)
		if (flags & MSG_DONTWAIT || fcntl(h, F_GETFL) & O_NONBLOCK) return errno = EAGAIN, -1;
		if (atomic_load(&lx_exiting) || lx_signal_deliverable(lx_self())) return errno = EINTR, -1;
		struct pollfd p = {.fd = h, .events = POLLOUT};
		poll(&p, 1, 100);
	}
}
static int msg_out(int f) {
	int o = f & 7;
	if (f & MSG_TRUNC) o |= 0x20;
	if (f & MSG_CTRUNC) o |= 0x8;
	if (f & MSG_EOR) o |= 0x80;
	return o;
}

// A send refused with ENOTCONN. A TCP socket on Linux: EAGAIN while a connect is under way (shortcut: a blocking socket gets it
// too, when another thread connects it), else a broken pipe
long lx_send_unconnected(int h) {
	struct tcp_connection_info ti;
	socklen_t l = sizeof ti;
	if (getsockopt(h, IPPROTO_TCP, TCP_CONNECTION_INFO, &ti, &l)) return -107;
	return ti.tcpi_state == 2 || ti.tcpi_state == 3 ? -11 : -32;  // TCPS_SYN_SENT, SYN_RECEIVED
}

// A send with an address on a connected socket (EISCONN). On Linux TCP does not look at it and UDP goes there. shortcut: for a
// moment the UDP socket is connected to that one, and what its own peer sends just then is lost
static ssize_t send_elsewhere(int h, struct msghdr *m, int flags) {
	union hsa was;
	socklen_t wl = sizeof was, tl = sizeof(int);
	int ty = 0;
	struct sockaddr *to = m->msg_name;
	socklen_t tol = m->msg_namelen;
	if (getpeername(h, (struct sockaddr *)&was, &wl) || getsockopt(h, SOL_SOCKET, SO_TYPE, &ty, &tl) || was.ss.ss_family == AF_UNIX) { errno = EISCONN; return -1; }
	m->msg_name = NULL, m->msg_namelen = 0;
	int same = ty == SOCK_STREAM || (wl == tol && !memcmp(&was, to, wl));
	if (!same && connect(h, to, tol)) return -1;
	ssize_t v = sendmsg(h, m, flags);
	int e = errno;
	if (!same) connect(h, (struct sockaddr *)&was, wl);
	errno = e;
	return v;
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
	kept_forget(h);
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
// room POLLOUT means: a message up to that size sent after it is never cut. A larger one that finds no room raises the
// mark until it is sent, by multiples of 64 KiB (the low 16 bits are what is looked for).
#define SEQ_LOWAT 32771
#define SEQ_MARK(low) (((low) & 0xffff) == SEQ_LOWAT)
#define SEQ_SNDBUF (256 << 10)
struct seq_hdr { uint32_t len, pid, uid, gid; };

static int big_bufs(int h, int snd) {
	int r = 1 << 20;
	setsockopt(h, SOL_SOCKET, SO_SNDBUF, &snd, sizeof snd);
	return setsockopt(h, SOL_SOCKET, SO_RCVBUF, &r, sizeof r);
}
static int is_unix(int h) {
	struct sockaddr_storage ss;
	socklen_t sl = sizeof ss;
	return !getsockname(h, (struct sockaddr *)&ss, &sl) && ss.ss_family == AF_UNIX;
}
static void seq_setup(int h) {
	int low = SEQ_LOWAT;
	big_bufs(h, SEQ_SNDBUF);
	setsockopt(h, SOL_SOCKET, SO_SNDLOWAT, &low, sizeof low);
}
// lx_file.tty of an fd received from another process
static int sock_kind(int h) {
	int ty = 0, low = 0;
	socklen_t tl = sizeof ty, l = sizeof low;
	if (getsockopt(h, SOL_SOCKET, SO_TYPE, &ty, &tl)) return 0;  // no socket: the usual case (shared memory, dma-bufs)
	if (ty == SOCK_STREAM && !getsockopt(h, SOL_SOCKET, SO_SNDLOWAT, &low, &l) && SEQ_MARK(low)) return LX_DEV_SEQPACKET;
	int k = lx_events_kind(h);
	return k || ty != SOCK_DGRAM || !is_unix(h) ? k : LX_DEV_DGRAM;
}

// One thread at a time reads a socket's messages, and one writes them: another's must not get in between a header and
// its bytes. shortcut: two processes at one end could do that (reading at once, or sending messages over SEQ_LOWAT).
static pthread_mutex_t seq_l = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t seq_c = PTHREAD_COND_INITIALIZER;
static int seq_busy[64];  // host fd * 2 + 1, + 1 for writing; 0: free
static int seq_raised[64];  // host fd + 1: its mark was raised
// lflags: MSG_DONTWAIT or not. -> 0, -EAGAIN, -EINTR
static long seq_take(int h, int out, long lflags) {
	int me = h * 2 + 1 + out;
	long e = 0;
	pthread_mutex_lock(&seq_l);
	for (;;) {
		int at = -1, busy = 0;
		for (int i = 0; i < 64; i++) {
			busy |= seq_busy[i] == me;
			if (!seq_busy[i]) at = i;
		}
		if (!busy && at >= 0) { seq_busy[at] = me; break; }
		if ((lflags & 0x40) || (fcntl(h, F_GETFL) & O_NONBLOCK)) e = -11;
		else if (atomic_load(&lx_exiting) || lx_signal_deliverable(lx_self())) e = -4;
		if (e) break;
		struct timespec ts = {0, 20000000};
		pthread_cond_timedwait_relative_np(&seq_c, &seq_l, &ts);
	}
	pthread_mutex_unlock(&seq_l);
	return e;
}
static void seq_give(int h, int out) {
	pthread_mutex_lock(&seq_l);
	for (int i = 0; i < 64; i++) if (seq_busy[i] == h * 2 + 1 + out) seq_busy[i] = 0;
	pthread_cond_broadcast(&seq_c);
	pthread_mutex_unlock(&seq_l);
}

static int seq_room(int h) {  // bytes that a send would take now
	int kq = kqueue(), room = 0;
	struct kevent k;
	static const struct timespec zero;
	if (kq < 0) return 0;
	EV_SET(&k, h, EVFILT_WRITE, EV_ADD, 0, 0, NULL);
	if (kevent(kq, &k, 1, &k, 1, &zero) == 1) room = k.flags & EV_EOF ? INT32_MAX : (int)k.data;
	close(kq);
	return room;
}
// The mark for a message that must wait for `need` bytes of room; 0: the usual one again
static void seq_mark(int h, size_t need) {
	int low = SEQ_LOWAT, at = -1, was = 0;
	while ((size_t)low < need) low += 65536;
	pthread_mutex_lock(&seq_l);
	for (int i = 0; i < 64; i++) {
		if (seq_raised[i] == h + 1) seq_raised[i] = 0, was = 1;
		if (!seq_raised[i]) at = i;
	}
	if (need && at >= 0) seq_raised[at] = h + 1;
	pthread_mutex_unlock(&seq_l);
	if (need ? at >= 0 : was) setsockopt(h, SOL_SOCKET, SO_SNDLOWAT, &low, sizeof low);
}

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

// Is the guest's memory there (w: to write)? A framed message must not end halfway. shortcut: another thread may still
// unmap it meanwhile
static int iov_touch(const struct iovec *v, int cnt, int w) {
	for (int i = 0; i < cnt; i++)
		for (uint64_t a = (uint64_t)v[i].iov_base, e; v[i].iov_len; a = (a | 16383) + 1) {
			if (__builtin_add_overflow((uint64_t)v[i].iov_base, v[i].iov_len, &e)) return 1;
			if (a >= e) break;
			char c;
			int prot = w ? lx_vm_prot(a) : -1;
			if (lx_copy(&c, (void *)a, 1) || (prot >= 0 && !(prot & 2))) return 1;
		}
	return 0;
}

// Moves the rest of a message that has been started: signals wait, only the guest's end stops it (or one that is it)
static long seq_rest(int h, struct iovec *v, int cnt, int out) {
	while (cnt) {
		struct msghdr m = {.msg_iov = v, .msg_iovlen = cnt};
		ssize_t k = out ? sendmsg(h, &m, 0) : recvmsg(h, &m, 0);
		if (k > 0) { iov_skip(&v, &cnt, (size_t)k); continue; }
		if (!k && !out) return -104;
		if (k < 0 && errno != EAGAIN && errno != EINTR) return lx_err(errno);
		if (atomic_load(&lx_exiting) || lx_signal_fatal()) return -4;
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
	struct iovec v[1024], *vp = v;
	if (cnt < 0 || cnt > 1023) return -90;
	if (lx_copy(v + 1, m->msg_iov, (size_t)cnt * sizeof *v)) return -14;
	for (int i = 1; i <= cnt; i++) total += v[i].iov_len;
	if (iov_touch(v + 1, cnt, 0)) return -14;
	socklen_t bl = sizeof buf;
	if (getsockopt(h, SOL_SOCKET, SO_SNDBUF, &buf, &bl)) return lx_err(errno);
	if (total + 32 > (size_t)buf) return -90;  // EMSGSIZE
	// (one up to SEQ_LOWAT goes in whole or not at all, though the socket may not be "writable" any more: sosendcheck)
	int now = (lflags & 0x40) || (fcntl(h, F_GETFL) & O_NONBLOCK);
	long e = seq_take(h, 1, lflags);
	if (e) return e;
	size_t need = sizeof hd + total + m->msg_controllen;
	if (now && need > SEQ_LOWAT && (size_t)seq_room(h) < need) {  // it must not be cut: not writable
		seq_mark(h, need);
		seq_give(h, 1);
		return -11;
	}
	hd.len = (uint32_t)total;
	v[0] = (struct iovec){&hd, sizeof hd};
	cnt++;
	struct msghdr o = {.msg_iov = vp, .msg_iovlen = cnt, .msg_control = m->msg_control, .msg_controllen = m->msg_controllen};
	ssize_t k = stream_sendmsg(h, &o, now ? LX_SEND_NOW : 0);
	if (k < 0) e = lx_err(errno);
	else {
		iov_skip(&vp, &cnt, (size_t)k);
		e = seq_rest(h, vp, cnt, 1);
		if (need > SEQ_LOWAT) seq_mark(h, 0);
	}
	seq_give(h, 1);
	return e ? e : (long)total;
}

// -> bytes (with MSG_TRUNC in lflags: the message's), m->msg_flags, the control buffer filled; cred[0] 0: no message
static long seq_recv(int h, struct msghdr *m, long lflags, uint32_t cred[3]) {
	struct seq_hdr hd;
	long e = 0;
	cred[0] = cred[1] = cred[2] = 0;
	socklen_t cl = m->msg_controllen;
	m->msg_controllen = 0;
	m->msg_flags = 0;
	struct iovec g[1024], v[1024];
	int gn = m->msg_iovlen < 0 || m->msg_iovlen > 1024 ? 1024 : (int)m->msg_iovlen;
	if (lx_copy(g, m->msg_iov, (size_t)gn * sizeof *g) || iov_touch(g, gn, 1)) return -14;
	for (;;) {
		ssize_t k = recv(h, &hd, sizeof hd, MSG_PEEK | (lflags & 0x40 ? MSG_DONTWAIT : 0));
		if (k < 0) return lx_err(errno);
		if (!k) return 0;
		if (k < (ssize_t)sizeof hd) { usleep(100); continue; }
		if ((e = seq_take(h, 0, lflags))) return e;
		if (lflags & 2) break;  // MSG_PEEK
		struct iovec hv = {&hd, sizeof hd};
		struct msghdr r = {.msg_iov = &hv, .msg_iovlen = 1, .msg_control = m->msg_control, .msg_controllen = m->msg_control ? cl : 0};
		k = recvmsg(h, &r, MSG_DONTWAIT);
		if (k != (ssize_t)sizeof hd) e = k < 0 ? lx_err(errno) : -104;
		if (e) seq_give(h, 0);
		if (e == -11) continue;  // another thread took it
		if (e) return e;
		m->msg_controllen = r.msg_controllen;
		m->msg_flags = r.msg_flags;
		break;
	}
	cred[0] = hd.pid, cred[1] = hd.uid, cred[2] = hd.gid;
	size_t room = 0;
	for (int i = 0; i < gn; i++) room += g[i].iov_len;
	size_t want = hd.len < room ? hd.len : room;
	int cnt = iov_copy(v, g, gn, want);
	uint8_t *t = NULL;
	if (lflags & 2) {  // the whole message has to be there to look past the header. shortcut: PEEK passes no fds
		size_t all = sizeof hd + hd.len;
		ssize_t k = 0;
		t = malloc(all);
		while (t && (k = recv(h, t, all, MSG_PEEK)) >= 0 && (size_t)k < all && !atomic_load(&lx_exiting) && !lx_signal_fatal()) usleep(1000);
		if (!t || k < (ssize_t)all) e = -12;
	} else {
		e = seq_rest(h, v, cnt, 0);
		for (size_t left = hd.len - want; !e && left;) {  // the rest of a truncated message goes
			char sink[4096];
			struct iovec s1 = {sink, left < sizeof sink ? left : sizeof sink};
			left -= s1.iov_len;
			e = seq_rest(h, &s1, 1, 0);
		}
	}
	seq_give(h, 0);
	for (size_t i = 0, at = sizeof hd; t && !e && i < (size_t)cnt; at += v[i++].iov_len) memcpy(v[i].iov_base, t + at, v[i].iov_len);
	free(t);
	if (e) return e;
	if (hd.len > want) m->msg_flags |= MSG_TRUNC;
	return (long)(lflags & 0x20 ? hd.len : want);
}

int lx_msg_next(int h, int kind) {
	struct seq_hdr hd;
	int n = 0;
	socklen_t nl = sizeof n;
	if (kind == LX_DEV_DGRAM) return getsockopt(h, SOL_SOCKET, SO_NREAD, &n, &nl) ? 0 : n;
	return recv(h, &hd, sizeof hd, MSG_PEEK | MSG_DONTWAIT) == (ssize_t)sizeof hd ? (int)hd.len : 0;
}

// ---- AF_UNIX SOCK_DGRAM ----
// Darwin's default stops datagrams at 2 KiB. Its POLLOUT compares the receiver's free room with the sender's low-water
// mark: with that at the largest datagram, a socket that polls writable takes whatever may be sent.
#define DGRAM_SNDBUF 212992  // net.core.wmem_default
static void dgram_setup(int h) {
	int low = DGRAM_SNDBUF;
	if (!big_bufs(h, DGRAM_SNDBUF)) setsockopt(h, SOL_SOCKET, SO_SNDLOWAT, &low, sizeof low);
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

void lx_dgram_reset(int h) {
	int e;
	socklen_t l = sizeof e;
	getsockopt(h, SOL_SOCKET, SO_ERROR, &e, &l);  // a MSG_PEEK leaves the error there
	set_refused(h);
}

// sendmsg on a unix datagram socket. On Linux a full receiver takes nothing more, however small, and a blocking sender
// waits; Darwin takes what still fits and says ENOBUFS to the rest. So "full" is what poll says (dgram_setup).
static long dgram_send(int h, const struct msghdr *m, long lflags) {
	uint64_t end = 0;
	useconds_t us = 0;
	for (;;) {
		struct pollfd p = {.fd = h, .events = POLLOUT};
		int full = !m->msg_name && poll(&p, 1, 0) == 0;  // (with an address, poll does not know the receiver)
		if (!full) {
			ssize_t v = sendmsg(h, m, send_in(lflags));
			if (v >= 0) return v;
			if (errno == ECONNRESET) return -111;
			if (errno == ENOTCONN || errno == EDESTADDRREQ) return take_refused(h) ? -111 : -107;
			if (errno != ENOBUFS) return lx_err(errno);
		}
		if ((lflags & 0x40) || (fcntl(h, F_GETFL) & O_NONBLOCK)) return -11;
		uint64_t now = clock_gettime_nsec_np(CLOCK_MONOTONIC);
		if (!us) {
			struct timeval to = {0};
			socklen_t tl = sizeof to;
			if (!getsockopt(h, SOL_SOCKET, SO_SNDTIMEO, &to, &tl) && (to.tv_sec || to.tv_usec))
				end = now + (uint64_t)to.tv_sec * 1000000000u + (uint64_t)to.tv_usec * 1000u;
			us = 50;
		}
		if (end && now >= end) return -11;
		if (atomic_load(&lx_exiting) || lx_signal_deliverable(lx_self())) return -4;
		// the receiver's next read makes it writable; slices, as a signal sent just before is not seen here
		if (full) poll(&p, 1, end && end - now < 100000000 ? (int)((end - now + 999999) / 1000000) : 100);
		else {  // shortcut: polls (up to 10 ms apart) until the addressed receiver has room
			usleep(us);
			if (us < 10000) us *= 2;
		}
	}
}

// ---- socket options ----
// Real where Darwin has the thing; kept (set succeeds and is told back, nothing changes) where it only tunes; else
// ENOPROTOOPT, as a kernel without the feature. Darwin answers booleans with the option's bit, Linux with 1.

enum { OPT_NONE, OPT_INT, OPT_BOOL, OPT_TV, OPT_LINGER, OPT_ERROR, OPT_KEPT, OPT_DOMAIN, OPT_LISTENS, OPT_PROTOCOL, OPT_PEERCRED,
       OPT_PASSCRED };
struct opt { int level, name, kind, def; };

static struct opt opt_of(long level, long name) {
#define O(l, n, k) return (struct opt){l, n, k, 0}
#define KEPT(d) return (struct opt){0, 0, OPT_KEPT, d}
	switch (level) {
	case L_SOL_SOCKET:
		switch (name) {
		case 1: O(SOL_SOCKET, SO_DEBUG, OPT_BOOL);
		case 2: O(SOL_SOCKET, SO_REUSEADDR, OPT_BOOL);
		case 3: O(SOL_SOCKET, SO_TYPE, OPT_INT);
		case 4: O(SOL_SOCKET, SO_ERROR, OPT_ERROR);
		case 5: O(SOL_SOCKET, SO_DONTROUTE, OPT_BOOL);
		case 6: O(SOL_SOCKET, SO_BROADCAST, OPT_BOOL);
		case 7: case 32: O(SOL_SOCKET, SO_SNDBUF, OPT_INT);
		case 8: case 33: O(SOL_SOCKET, SO_RCVBUF, OPT_INT);
		case 9: O(SOL_SOCKET, SO_KEEPALIVE, OPT_BOOL);
		case 10: O(SOL_SOCKET, SO_OOBINLINE, OPT_BOOL);
		case 13: O(SOL_SOCKET, SO_LINGER_SEC, OPT_LINGER);
		case 15: O(SOL_SOCKET, SO_REUSEPORT, OPT_BOOL);
		case 16: O(0, 0, OPT_PASSCRED);
		case 17: O(0, 0, OPT_PEERCRED);
		case 18: O(SOL_SOCKET, SO_RCVLOWAT, OPT_INT);
		case 20: O(SOL_SOCKET, SO_RCVTIMEO, OPT_TV);
		case 21: O(SOL_SOCKET, SO_SNDTIMEO, OPT_TV);
		case 30: O(0, 0, OPT_LISTENS);
		case 38: O(0, 0, OPT_PROTOCOL);
		case 39: O(0, 0, OPT_DOMAIN);
		case 49: KEPT(-1);  // INCOMING_CPU: unknown
		case 11: case 12: case 14: case 36: case 40: KEPT(0);  // NO_CHECK PRIORITY BSDCOMPAT MARK RXQ_OVFL
		}
		break;
	case IPPROTO_IP:
		switch (name) {
		case 1: O(IPPROTO_IP, IP_TOS, OPT_INT);
		case 2: O(IPPROTO_IP, IP_TTL, OPT_INT);
		case 3: O(IPPROTO_IP, IP_HDRINCL, OPT_BOOL);
		case 8: O(IPPROTO_IP, IP_PKTINFO, OPT_BOOL);
		case 12: O(IPPROTO_IP, IP_RECVTTL, OPT_BOOL);
		case 13: O(IPPROTO_IP, IP_RECVTOS, OPT_BOOL);
		case 33: O(IPPROTO_IP, IP_MULTICAST_TTL, OPT_INT);
		case 34: O(IPPROTO_IP, IP_MULTICAST_LOOP, OPT_BOOL);
		case 49: KEPT(1);  // MULTICAST_ALL
		// shortcut: RECVERR keeps no error queue (MSG_ERRQUEUE finds it empty); errors come as SO_ERROR
		case 6: case 7: case 11: case 15: KEPT(0);  // RECVOPTS RETOPTS RECVERR FREEBIND
		}
		break;
	case IPPROTO_IPV6:
		switch (name) {
		case 26: O(IPPROTO_IPV6, IPV6_V6ONLY, OPT_BOOL);
		case 16: O(IPPROTO_IPV6, IPV6_UNICAST_HOPS, OPT_INT);
		case 17: O(IPPROTO_IPV6, IPV6_MULTICAST_IF, OPT_INT);
		case 18: O(IPPROTO_IPV6, IPV6_MULTICAST_HOPS, OPT_INT);
		case 19: O(IPPROTO_IPV6, IPV6_MULTICAST_LOOP, OPT_BOOL);
		case 49: O(IPPROTO_IPV6, IPV6_RECVPKTINFO, OPT_BOOL);
		case 51: O(IPPROTO_IPV6, IPV6_RECVHOPLIMIT, OPT_BOOL);
		case 66: O(IPPROTO_IPV6, IPV6_RECVTCLASS, OPT_BOOL);
		case 67: O(IPPROTO_IPV6, IPV6_TCLASS, OPT_INT);
		case 25: case 29: KEPT(0);  // RECVERR MULTICAST_ALL
		}
		break;
	case IPPROTO_TCP:
		switch (name) {
		case 1: O(IPPROTO_TCP, TCP_NODELAY, OPT_BOOL);
		case 2: O(IPPROTO_TCP, TCP_MAXSEG, OPT_INT);
		case 3: O(IPPROTO_TCP, TCP_NOPUSH, OPT_BOOL);  // TCP_CORK
		case 4: O(IPPROTO_TCP, TCP_KEEPALIVE, OPT_INT);  // TCP_KEEPIDLE
		case 5: O(IPPROTO_TCP, TCP_KEEPINTVL, OPT_INT);
		case 6: O(IPPROTO_TCP, TCP_KEEPCNT, OPT_INT);
		case 25: O(IPPROTO_TCP, TCP_NOTSENT_LOWAT, OPT_INT);
		case 12: KEPT(1);  // QUICKACK
		case 7: case 8: case 9: case 10: KEPT(0);  // SYNCNT LINGER2 DEFER_ACCEPT WINDOW_CLAMP
		}
		break;
	}
	return (struct opt){0, 0, OPT_NONE, 0};
#undef O
#undef KEPT
}

// shortcut: kept options are this process's (a fork child or a received socket reads the default)
static struct { int h, level, name, val; } kept[64];
static pthread_mutex_t kept_lock = PTHREAD_MUTEX_INITIALIZER;
static void keep(int h, int level, int name, int val) {
	static unsigned next;
	pthread_mutex_lock(&kept_lock);
	int i = 0;
	while (i < 64 && !(kept[i].h == h + 1 && kept[i].level == level && kept[i].name == name)) i++;
	if (i == 64) i = (int)(next++ % 64);
	kept[i].h = h + 1, kept[i].level = level, kept[i].name = name, kept[i].val = val;
	pthread_mutex_unlock(&kept_lock);
}
static int kept_of(int h, int level, int name, int def) {
	pthread_mutex_lock(&kept_lock);
	for (int i = 0; i < 64; i++) if (kept[i].h == h + 1 && kept[i].level == level && kept[i].name == name) def = kept[i].val;
	pthread_mutex_unlock(&kept_lock);
	return def;
}
static void kept_forget(int h) {  // a new socket got this host fd
	pthread_mutex_lock(&kept_lock);
	for (int i = 0; i < 64; i++) if (kept[i].h == h + 1) kept[i].h = 0;
	pthread_mutex_unlock(&kept_lock);
}

static int put_opt(void *val, uint32_t *lenp, const void *v, uint32_t n) {
	memcpy(val, v, *lenp < n ? *lenp : n);
	*lenp = *lenp < n ? *lenp : n;
	return 0;
}
static int is_v6(int h) {
	struct sockaddr_storage ss;
	socklen_t sl = sizeof ss;
	return !getsockname(h, (struct sockaddr *)&ss, &sl) && ss.ss_family == AF_INET6;
}

// struct tcp_info (its first 104 bytes) from Darwin's tcp_connection_info
static long tcp_info_(int h, void *val, uint32_t *lenp) {
	struct tcp_connection_info ci;
	socklen_t l = sizeof ci;
	if (getsockopt(h, IPPROTO_TCP, TCP_CONNECTION_INFO, &ci, &l)) return lx_err(errno);
	static const uint8_t state[] = {7, 10, 2, 3, 1, 8, 4, 11, 9, 5, 6};  // TCPS_* -> TCP_*
	struct { uint8_t state, ca, retrans_, probes, backoff, options, wscale, flags; uint32_t v[24]; } t = {0};
	t.state = ci.tcpi_state < sizeof state ? state[ci.tcpi_state] : 0;
	t.wscale = (uint8_t)((ci.tcpi_snd_wscale & 15) | ci.tcpi_rcv_wscale << 4);
	t.v[0] = ci.tcpi_rto * 1000;              // rto, us
	t.v[2] = t.v[3] = ci.tcpi_maxseg;         // snd_mss, rcv_mss
	t.v[13] = 1500;                           // pmtu
	t.v[15] = ci.tcpi_srtt * 1000;            // rtt, us
	t.v[16] = ci.tcpi_rttvar * 1000;
	t.v[17] = ci.tcpi_snd_ssthresh;
	t.v[18] = ci.tcpi_maxseg ? ci.tcpi_snd_cwnd / ci.tcpi_maxseg : 0;  // segments
	t.v[19] = ci.tcpi_maxseg;                 // advmss
	t.v[20] = 3;                              // reordering
	t.v[22] = ci.tcpi_rcv_wnd;                // rcv_space
	t.v[23] = (uint32_t)ci.tcpi_txretransmitpackets;
	_Static_assert(sizeof t == 104, "tcp_info");
	return put_opt(val, lenp, &t, sizeof t);
}

// Linux's struct group_req / group_source_req and ip_mreqn, to Darwin's
static long multicast(int h, long level, long name, const uint8_t *v, uint32_t len) {
	if (level == IPPROTO_IPV6 && (name == 20 || name == 21)) {  // struct ipv6_mreq: the same
		if (len < 20) return -22;
		return setsockopt(h, IPPROTO_IPV6, name == 20 ? IPV6_JOIN_GROUP : IPV6_LEAVE_GROUP, v, 20) ? lx_err(errno) : 0;
	}
	if (name == 42 || name == 45) {  // MCAST_JOIN_GROUP, LEAVE: {u32 interface, pad, sockaddr_storage}
		struct group_req g = {0};
		struct haddr a;
		if (len < 8 + 128) return -22;
		memcpy(&g.gr_interface, v, 4);
		long e = sa_in(v + 8, 128, &a, 0);
		if (e) return e;
		memcpy(&g.gr_group, &a.ss, a.len);
		return setsockopt(h, (int)level, name == 42 ? MCAST_JOIN_GROUP : MCAST_LEAVE_GROUP, &g, sizeof g) ? lx_err(errno) : 0;
	}
	if (name == 46 || name == 47) {  // ..._SOURCE_GROUP: the source after the group
		struct group_source_req g = {0};
		struct haddr a, src;
		if (len < 8 + 256) return -22;
		memcpy(&g.gsr_interface, v, 4);
		long e = sa_in(v + 8, 128, &a, 0);
		if (!e) e = sa_in(v + 136, 128, &src, 0);
		if (e) return e;
		memcpy(&g.gsr_group, &a.ss, a.len);
		memcpy(&g.gsr_source, &src.ss, src.len);
		return setsockopt(h, (int)level, name == 46 ? MCAST_JOIN_SOURCE_GROUP : MCAST_LEAVE_SOURCE_GROUP, &g, sizeof g) ? lx_err(errno) : 0;
	}
	if (level != IPPROTO_IP) return -92;
	uint32_t w[3] = {0};
	if (len < 4) return -22;
	memcpy(w, v, len < 12 ? len : 12);
	if (name == 32) {  // IP_MULTICAST_IF: in_addr, ip_mreq or ip_mreqn
		if (len >= 12 && w[2]) return setsockopt(h, IPPROTO_IP, IP_MULTICAST_IFINDEX, &w[2], 4) ? lx_err(errno) : 0;
		struct in_addr ia = {w[len >= 8]};
		return setsockopt(h, IPPROTO_IP, IP_MULTICAST_IF, &ia, sizeof ia) ? lx_err(errno) : 0;
	}
	if (len < 8) return -22;
	if (name == 39 || name == 40) {  // ADD/DROP_SOURCE_MEMBERSHIP: {group, interface, source}; Darwin swaps the last two
		struct ip_mreq_source m = {.imr_multiaddr = {w[0]}, .imr_interface = {w[1]}, .imr_sourceaddr = {w[2]}};
		if (len < 12) return -22;
		return setsockopt(h, IPPROTO_IP, name == 39 ? IP_ADD_SOURCE_MEMBERSHIP : IP_DROP_SOURCE_MEMBERSHIP, &m, sizeof m) ? lx_err(errno) : 0;
	}
	if (len >= 12 && w[2]) {  // by interface index
		struct group_req g = {.gr_interface = w[2]};
		struct sockaddr_in *s = (struct sockaddr_in *)&g.gr_group;
		s->sin_len = sizeof *s, s->sin_family = AF_INET, s->sin_addr.s_addr = w[0];
		return setsockopt(h, IPPROTO_IP, name == 35 ? MCAST_JOIN_GROUP : MCAST_LEAVE_GROUP, &g, sizeof g) ? lx_err(errno) : 0;
	}
	return setsockopt(h, IPPROTO_IP, name == 35 ? IP_ADD_MEMBERSHIP : IP_DROP_MEMBERSHIP, w, 8) ? lx_err(errno) : 0;
}

static int is_multicast_opt(long level, long name) {
	if (level == IPPROTO_IPV6) return name == 20 || name == 21 || (name >= 42 && name <= 47);
	return level == IPPROTO_IP && (name == 32 || name == 35 || name == 36 || name == 39 || name == 40 || name == 42 ||
	                               name == 45 || name == 46 || name == 47);
}

// Options that are not one Darwin option with the same value. -> 1: handled, *r is the result
static int opt_special(int set, int h, long level, long name, void *val, uint32_t *lenp, long *r) {
	uint32_t len = *lenp;
	int iv = 0;
	socklen_t il = sizeof iv;
	if (set) memcpy(&iv, val, len < 4 ? len : 4);
	*r = 0;
#define GET_INT(x) do { int x_ = (x); *r = put_opt(val, lenp, &x_, 4); } while (0)
	if (level == L_SOL_SOCKET && (name == 29 || name == 35)) {  // SO_TIMESTAMP, SO_TIMESTAMPNS
		// the host's monotonic timestamp, dropped on receive, marks a socket that wants nanoseconds
		int ts = 0, mono = 0;
		if (set) {
			ts = iv != 0, mono = ts && name == 35;
			if (setsockopt(h, SOL_SOCKET, SO_TIMESTAMP, &ts, sizeof ts) || setsockopt(h, SOL_SOCKET, SO_TIMESTAMP_MONOTONIC, &mono, sizeof mono))
				*r = lx_err(errno);
		} else {
			socklen_t ml = sizeof mono;
			if (getsockopt(h, SOL_SOCKET, SO_TIMESTAMP, &ts, &il) || getsockopt(h, SOL_SOCKET, SO_TIMESTAMP_MONOTONIC, &mono, &ml)) *r = lx_err(errno);
			else GET_INT(ts && (name == 35) == !!mono);
		}
		return 1;
	}
	if (level == L_SOL_SOCKET && (name == 25 || name == 62)) {  // SO_BINDTODEVICE, SO_BINDTOIFINDEX
		int v6 = is_v6(h), lv = v6 ? IPPROTO_IPV6 : IPPROTO_IP, on = v6 ? IPV6_BOUND_IF : IP_BOUND_IF;
		unsigned idx = 0;
		il = sizeof idx;
		getsockopt(h, lv, on, &idx, &il);
		char n[IF_NAMESIZE] = {0};
		if (!set) {
			if (name == 62) GET_INT((int)idx);
			else if (!idx || !if_indextoname(idx, n)) *lenp = 0;
			else if (len < IF_NAMESIZE) *r = -22;
			else {
				if (!strcmp(n, "lo0")) n[2] = 0;  // Linux's name, as in netif.c
				*r = put_opt(val, lenp, n, (uint32_t)strlen(n) + 1);
			}
			return 1;
		}
		if (idx && !lx_privileged()) { *r = -1; return 1; }
		if (name == 62) idx = (unsigned)iv;
		else {
			memcpy(n, val, len < IF_NAMESIZE - 1 ? len : IF_NAMESIZE - 1);
			idx = !*n ? 0 : if_nametoindex(strcmp(n, "lo") ? n : "lo0");
			if (*n && !idx) { *r = -19; return 1; }
		}
		if (setsockopt(h, lv, on, &idx, sizeof idx)) *r = lx_err(errno);
		if (v6) setsockopt(h, IPPROTO_IP, IP_BOUND_IF, &idx, sizeof idx);  // its mapped IPv4 too, if it takes it
		return 1;
	}
	if ((level == IPPROTO_IP && name == 10) || (level == IPPROTO_IPV6 && name == 23)) {  // MTU_DISCOVER
		if (set) {
			int df = iv == 2 || iv == 3;  // DO, PROBE
			if (iv < 0 || iv > 5) *r = -22;
			else if (setsockopt(h, (int)level, level == IPPROTO_IP ? IP_DONTFRAG : IPV6_DONTFRAG, &df, sizeof df)) *r = lx_err(errno);
			else keep(h, (int)level, (int)name, iv);
		} else GET_INT(kept_of(h, (int)level, (int)name, 1));
		return 1;
	}
	if (level == IPPROTO_TCP && name == 18) {  // TCP_USER_TIMEOUT, ms. Darwin's is in seconds
		if (set) {
			int s = iv / 1000 + (iv % 1000 != 0);
			if (iv < 0) *r = -22;
			else if (setsockopt(h, IPPROTO_TCP, TCP_RXT_CONNDROPTIME, &s, sizeof s) && !cut_off(h)) *r = lx_err(errno);
			else keep(h, IPPROTO_TCP, 18, iv);
		} else GET_INT(kept_of(h, IPPROTO_TCP, 18, 0));
		return 1;
	}
	if (level == IPPROTO_TCP && name == 13) {  // TCP_CONGESTION: there is the host's, under Linux's usual name
		if (!set) *r = put_opt(val, lenp, "cubic\0\0\0\0\0\0\0\0\0\0\0", 16);
		else if (!((len >= 5 && !strncmp(val, "cubic", len)) || (len >= 4 && !strncmp(val, "reno", len)))) *r = -2;
		return 1;
	}
	if (level == IPPROTO_TCP && name == 11 && !set) { *r = tcp_info_(h, val, lenp); return 1; }
	if (set && is_multicast_opt(level, name)) { *r = multicast(h, level, name, val, len); return 1; }
	return 0;
#undef GET_INT
}

// The kernel id of a unix socket (own: 0, the connected peer's: 1), from Darwin's PROC_PIDFDSOCKETINFO. On iOS
// LOCAL_PEERPID names the app for every extension's socket, so SO_PEERCRED finds the peer process by this id:
// each process registers the sockets it connects or accepts with the kernel server (lk_regsock).
// struct socket_fdinfo offsets (MacOSX.sdk sys/proc_info.h; iPhoneOS.sdk has no header): size 792, psi.soi_so 160,
// psi.soi_family 184, psi.soi_proto.pri_un.unsi_conn_so 264. [VERIFY] the opaque ids match across processes on iOS
int proc_pidfdinfo(int pid, int fd, int flavor, void *buffer, int buffersize);
uint64_t lx_sock_so(int h) {
	uint8_t b[792];
	uint64_t id;
	if (proc_pidfdinfo(getpid(), h, 3 /* PROC_PIDFDSOCKETINFO */, b, sizeof b) != (int)sizeof b) return 0;
	memcpy(&id, b + 160, 8);
	return id;
}
// SO_ACCEPTCONN, which Darwin's getsockopt does not know (sd-bus asks before it sends a descriptor): psi.soi_options, 188
static int lx_sock_listens(int h) {
	uint8_t b[792];
	return proc_pidfdinfo(getpid(), h, 3 /* PROC_PIDFDSOCKETINFO */, b, sizeof b) == (int)sizeof b && b[188] & SO_ACCEPTCONN;
}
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

static int has_name(int h) {  // connected through a listener: either end knows its path
	struct sockaddr_un a = {0}, b = {0};
	socklen_t al = sizeof a, bl = sizeof b;
	return (!getsockname(h, (struct sockaddr *)&a, &al) && a.sun_path[0]) || (!getpeername(h, (struct sockaddr *)&b, &bl) && b.sun_path[0]);
}
static void peercred_of(int h, int32_t cred[3]) {
	pid_t hp = 0;
	socklen_t pl = sizeof hp;
	cred[0] = cred[1] = cred[2] = 0;
	// (a socketpair was never registered: its id could only match that of a socket that is gone)
	uint64_t peer = has_name(h) ? sock_id(h, 1) : 0;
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
	long sr;
	if (!lenp) return -14;
	if (level == L_SOL_SOCKET && ((name == 3 && kind == LX_DEV_SEQPACKET) || name == 19)) {  // SO_TYPE; SNDLOWAT is 1
		int iv1 = name == 3 ? 5 : 1;
		memcpy(val, &iv1, *lenp < 4 ? *lenp : 4);
		*lenp = 4;
		return 0;
	}
	int iv = 0;
	socklen_t l = sizeof iv;
	if (opt_special(0, h, level, name, val, lenp, &sr)) return sr;
	switch (o.kind) {
	case OPT_NONE: return -92;
	case OPT_KEPT: iv = kept_of(h, (int)level, (int)name, o.def); break;
	case OPT_INT: case OPT_BOOL:
		if (getsockopt(h, o.level, o.name, &iv, &l)) return lx_err(errno);
		if (o.kind == OPT_BOOL) iv = iv != 0;
		break;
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
	case OPT_LISTENS: iv = lx_sock_listens(h); break;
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
	long sr;
	uint32_t sl = len;
	if (!val && len) return -14;
	if (opt_special(1, h, level, name, (void *)val, &sl, &sr)) return sr;
	switch (o.kind) {
	case OPT_NONE: return -92;
	case OPT_KEPT: {
		int iv = 0;
		if (len < 4) return -22;
		memcpy(&iv, val, 4);
		if (level == L_SOL_SOCKET && name == 36 && !lx_capable(CAP_NET_ADMIN)) return -1;  // SO_MARK
		keep(h, (int)level, (int)name, iv);
		return 0;
	}
	case OPT_INT: case OPT_BOOL: {
		if (len < 4 && !(level == IPPROTO_IP && len == 1)) return -22;
		int iv = 0;
		memcpy(&iv, val, len < 4 ? len : 4);
		// below the seqpacket mark the host would lower it (and the socket stop being one)
		if (kind == LX_DEV_SEQPACKET && o.level == SOL_SOCKET && o.name == SO_SNDBUF && iv < SEQ_LOWAT * 2) iv = SEQ_LOWAT * 2;
		// a receiver smaller than the senders' mark would never be writable to them (Linux does not look at it here)
		if (kind == LX_DEV_DGRAM && o.level == SOL_SOCKET && o.name == SO_RCVBUF && iv < DGRAM_SNDBUF * 2) iv = DGRAM_SNDBUF * 2;
		long e = sso(h, o.level, o.name, &iv, sizeof iv);
		// Darwin keeps what TCP_NOPUSH held back until its persist timer (5 s); Linux sends it on uncorking. An empty
		// send runs its output (not with nothing queued: it would take the guest's SO_ERROR)
		if (!e && level == IPPROTO_TCP && name == 3 && !iv) {
			int q = 0;
			socklen_t ql = sizeof q;
			if (!getsockopt(h, SOL_SOCKET, SO_NWRITE, &q, &ql) && q > 0) (void)!send(h, "", 0, LX_SEND_NOW);
		}
		int ty = 0;
		socklen_t tl = sizeof ty;
		// Linux: enough for two UDP sockets on one port (mDNS responders). Darwin wants the other option for that
		if (!e && o.level == SOL_SOCKET && o.name == SO_REUSEADDR && !getsockopt(h, SOL_SOCKET, SO_TYPE, &ty, &tl) && ty == SOCK_DGRAM)
			setsockopt(h, SOL_SOCKET, SO_REUSEPORT, &iv, sizeof iv);
		return e;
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
	int have_cred = 0, nheld = 0;
	uint64_t held[256];  // the sockets in the message (lk_hold): as many fds as cbuf has room for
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
				if ((cred[0] != (uint32_t)lx_getpid() && !lx_capable(CAP_SYS_ADMIN)) || (!own_u && !lx_capable(CAP_SETUID)) ||
				    (!own_g && !lx_capable(CAP_SETGID))) return -1;
				have_cred = 1;
			}
			// IP_PKTINFO, IP_TOS; IPV6_PKTINFO, HOPLIMIT, TCLASS. shortcut: others (IP_TTL: no Darwin one) are dropped
			int hl = -1, ht = 0;
			if (lc.level == IPPROTO_IP && lc.type == 8) hl = IPPROTO_IP, ht = IP_PKTINFO;
			if (lc.level == IPPROTO_IP && lc.type == 1) hl = IPPROTO_IP, ht = IP_TOS;
			if (lc.level == IPPROTO_IPV6 && lc.type == 50) hl = IPPROTO_IPV6, ht = IPV6_PKTINFO;
			if (lc.level == IPPROTO_IPV6 && lc.type == 52) hl = IPPROTO_IPV6, ht = IPV6_HOPLIMIT;
			if (lc.level == IPPROTO_IPV6 && lc.type == 67) hl = IPPROTO_IPV6, ht = IPV6_TCLASS;
			if (hl >= 0 && dl <= 64) {
				int iv = dl ? data[0] : 0;  // IP_TOS may come as one byte; Darwin wants an int
				const void *src = data;
				size_t n = dl;
				if (ht == IP_TOS && hl == IPPROTO_IP && dl < 4) src = &iv, n = 4;
				if (cl + CMSG_SPACE(n) > sizeof cbuf) return -105;
				struct cmsghdr *c = (struct cmsghdr *)(cbuf + cl);
				c->cmsg_len = (socklen_t)CMSG_LEN(n);
				c->cmsg_level = hl;
				c->cmsg_type = ht;
				memcpy(CMSG_DATA(c), src, n);
				cl += (socklen_t)CMSG_SPACE(n);
			}
			off += L_CMSG_ALIGN(lc.len);
		}
	}
	if (cl) { m.msg_control = cbuf; m.msg_controllen = cl; }
	for (struct cmsghdr *c = cl ? CMSG_FIRSTHDR(&m) : NULL; c; c = CMSG_NXTHDR(&m, c)) {
		if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) continue;
		for (size_t i = 0; i < (c->cmsg_len - CMSG_LEN(0)) / 4; i++) {
			int hf;
			memcpy(&hf, CMSG_DATA(c) + i * 4, 4);
			uint64_t so = lx_sock_so(hf);
			if (so && nheld < 256 && !lk_hold(hf, so)) held[nheld++] = so;
		}
	}
	long r;
	if (kind == LX_DEV_SEQPACKET) r = seq_send(h, &m, lflags, have_cred ? cred : NULL);  // no SIGPIPE, as Linux
	else if (kind == LX_DEV_DGRAM) {
		r = dgram_send(h, &m, lflags);
		if (r == -2 && m.msg_name && a.abs) r = -111;  // a name nobody has bound yet: refused, not ENOENT
	} else {
		ssize_t v = stream_sendmsg(h, &m, send_in(lflags));
		if (v < 0 && errno == EISCONN && m.msg_name) v = send_elsewhere(h, &m, send_in(lflags));
		r = v < 0 ? lx_err(errno) : v;
		r = pipe_check(r == -107 ? lx_send_unconnected(h) : r, lflags);
	}
	while (r < 0 && nheld) lk_unhold(held[--nheld]);
	return r;
}

// Appends host control message c, translated, to the guest's buffer -> bytes used
static uint64_t put_cmsg(struct l_msghdr *lm, uint64_t used, uint64_t cap, const struct cmsghdr *c, int *fl,
                         const void *all, socklen_t all_len) {
	uint8_t d[64];
	size_t n = c->cmsg_len - CMSG_LEN(0);
	int level = 0, type = 0;
	if (n > 32) return used;
	memcpy(d, CMSG_DATA(c), n);
	if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_PKTINFO) level = IPPROTO_IP, type = 8;
	else if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_RECVTTL) {  // one byte; Linux: IP_TTL, an int
		int v = d[0];
		level = IPPROTO_IP, type = 2;
		memcpy(d, &v, n = 4);
	} else if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_RECVTOS) level = IPPROTO_IP, type = 1, n = 1;
	else if (c->cmsg_level == IPPROTO_IPV6 && c->cmsg_type == IPV6_PKTINFO) level = IPPROTO_IPV6, type = 50;
	else if (c->cmsg_level == IPPROTO_IPV6 && c->cmsg_type == IPV6_HOPLIMIT) level = IPPROTO_IPV6, type = 52;
	else if (c->cmsg_level == IPPROTO_IPV6 && c->cmsg_type == IPV6_TCLASS) level = IPPROTO_IPV6, type = 67;
	else if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_TIMESTAMP) {
		struct timeval tv;
		memcpy(&tv, d, sizeof tv);
		int64_t out[2] = {tv.tv_sec, tv.tv_usec};
		level = L_SOL_SOCKET, type = 29;
		struct msghdr m = {.msg_control = (void *)all, .msg_controllen = all_len};
		for (struct cmsghdr *o = CMSG_FIRSTHDR(&m); o; o = CMSG_NXTHDR(&m, o))  // wants nanoseconds (opt_special)
			if (o->cmsg_level == SOL_SOCKET && o->cmsg_type == SCM_TIMESTAMP_MONOTONIC) type = 35, out[1] *= 1000;
		memcpy(d, out, n = 16);
	} else return used;
	if (cap < used + sizeof(struct l_cmsg)) { *fl |= 0x8; return used; }
	if (cap < used + sizeof(struct l_cmsg) + n) *fl |= 0x8, n = cap - used - sizeof(struct l_cmsg);
	struct l_cmsg lc = {sizeof lc + n, level, type};
	lx_copy((uint8_t *)lm->control + used, &lc, sizeof lc);
	lx_copy((uint8_t *)lm->control + used + sizeof lc, d, n);
	used += L_CMSG_ALIGN(lc.len);
	return used < cap ? used : cap;
}

static long recvmsg_(int h, int kind, struct l_msghdr *glm, long lflags) {
	union hsa ss;
	struct msghdr m = {0};
	struct l_msghdr lmk, *lm = &lmk;
	if (lx_copy(lm, glm, sizeof *lm)) return -14;
	if (lm->name && (int32_t)lm->namelen < 0) return -22;
	if (lm->name) { m.msg_name = &ss; m.msg_namelen = sizeof ss; }
	m.msg_iov = lm->iov;
	m.msg_iovlen = (int)lm->iovlen;
	uint8_t cbuf[1024];
	if (lflags & 0x2000) return -11;  // MSG_ERRQUEUE: there is no error queue, so it is empty
	if (lm->control && lm->controllen) {
		m.msg_control = cbuf;  // all of it: host messages are cut to the guest's room below
		m.msg_controllen = sizeof cbuf;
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
			while (recv(h, &c, 1, msg_in(lflags) | MSG_PEEK) < 0) {
				if (errno != ECONNRESET || kind != LX_DEV_DGRAM) return lx_err(errno);
				lx_dgram_reset(h);
			}
			if (getsockopt(h, SOL_SOCKET, SO_NREAD, &full, &fl2)) full = -1;
		}
		while ((v = recvmsg(h, &m, msg_in(lflags))) < 0) {
			if (errno != ECONNRESET || kind != LX_DEV_DGRAM) return lx_err(errno);
			lx_dgram_reset(h);  // a datagram receiver hears nothing of its peer's end on Linux: wait on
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
	long e = 0;
	if (lm->name) {  // a unix sender without a name: length 0, not just the family
		struct sockaddr_un *u = (struct sockaddr_un *)&ss;
		if (!m.msg_namelen || (u->sun_family == AF_UNIX && (m.msg_namelen <= offsetof(struct sockaddr_un, sun_path) || !u->sun_path[0])))
			lm->namelen = 0;
		else e = sa_out((struct sockaddr *)&ss, m.msg_namelen, lm->name, &lm->namelen);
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
			lx_copy(lm->control, &lc, sizeof lc);  // (a bad address for these: Linux says nothing either)
			lx_copy((uint8_t *)lm->control + sizeof lc, cred, lc.len - sizeof lc);
			used = L_CMSG_ALIGN(need) < room ? L_CMSG_ALIGN(need) : room;
		}
	}
	if (m.msg_control && m.msg_controllen) {
		for (struct cmsghdr *c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c)) {
			if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) {
				used = put_cmsg(lm, used, cap, c, &fl, m.msg_control, m.msg_controllen);
				continue;
			}
			if (lflags & 2) { fl |= 0x8; continue; }  // MSG_PEEK: Darwin puts zeros for the fds. shortcut: Linux gives copies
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
				uint64_t so = lx_sock_so(hf);
				if (so) lk_unhold(so);  // the sender's lk_hold
				if (i >= fit) { close(hf); continue; }
				long g = lx_fd_install(hf, 0, -1, !!(lflags & L_MSG_CMSG_CLOEXEC), sock_kind(hf));
				if (g < 0) { fit = i; fl |= 0x8; continue; }  // RLIMIT_NOFILE: the rest is dropped
				int32_t gi = (int32_t)g;
				if (lx_copy(out + sizeof(struct l_cmsg) + i * 4, &gi, 4)) { lx_fd_close(gi); fit = i; fl |= 0x8; }
			}
			if (fit) {
				struct l_cmsg lc = {sizeof(struct l_cmsg) + fit * 4, L_SOL_SOCKET, 1};
				lx_copy(out, &lc, sizeof lc);
				used += L_CMSG_ALIGN(lc.len);
			}
		}
	}
	lm->controllen = used;
	lm->flags = fl;
	return e ? e : lx_copy(glm, lm, sizeof *lm) ? -14 : v;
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
	if ((t & 0xf) == 2) { dgram_setup(s); return LX_DEV_DGRAM; }
	int snd = 212992;  // Linux's default, not Darwin's 8 KiB: a writer would wait for its reader where Linux takes it all
	setsockopt(s, SOL_SOCKET, SO_SNDBUF, &snd, sizeof snd);  // (what limits a unix stream; a listener's goes to its connections)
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
		if ((A(1) & 0xf) > 10 || A(1) & ~(uint64_t)(0xf | L_SOCK_NONBLOCK | L_SOCK_CLOEXEC)) return -22;
		int s = socket(dom, sock_type(dom, A(1)), (int)A(2));
		// Darwin's EPROTOTYPE, and a raw socket of no protocol before the EPERM: EPROTONOSUPPORT
		if (s < 0) return errno == EPROTOTYPE || (dom != AF_UNIX && (A(1) & 0xf) == 3 && !A(2)) ? -93 : lx_err(errno);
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
		int32_t two[2] = {(int32_t)a, (int32_t)b};
		if (!lx_copy((void *)A(3), two, sizeof two)) return 0;
		lx_fd_close(two[0]), lx_fd_close(two[1]);
		return -14;
	}
	case 200: case 203: {  // bind, connect
		struct haddr a;
		if (nr == 200 && A(2) == 2 && A(1) && *(const uint16_t *)A(1) == L_AF_UNIX) return bind_auto(h);
		long e = sa_in((const uint8_t *)A(1), (uint32_t)A(2), &a, nr == 200);
		if (e < 0) return e;
		if (nr == 203 && a.ss.ss_family == AF_UNIX) {
			long r2 = unix_connect(h, &a);
			if (!r2) sock_register(h);
			return r2 == -2 && a.abs ? -111 : r2;  // (as sendmsg_)
		}
		int v = nr == 200 ? bind(h, (struct sockaddr *)&a.ss, a.len) : connect(h, (struct sockaddr *)&a.ss, a.len);
		if (v && (errno == EPERM || errno == EACCES) && a.ss.ss_family == AF_UNIX && !lk_is_server()) {  // as unix_connect_once
			long r2 = lk_sockop(0, h, &a.ss, a.len);
			if (!r2) {  // and with its own umask: the caller's, which decides who may connect
				mode_t um = umask(0);
				umask(um);
				chmod((const char *)a.big + offsetof(struct sockaddr_un, sun_path), 0777 & ~um);
				own_socket(&a);
			}
			return r2;
		}
		if (nr == 203) {
			// Darwin does not wait in a connect made again (a restart after a signal, or the guest's own): Linux does
			static __thread int interrupted;
			int err = v ? errno : 0;
			if (v && (err == EALREADY || (err == EISCONN && interrupted == h + 1)) && !(fcntl(h, F_GETFL) & O_NONBLOCK)) {
				struct pollfd p = {.fd = h, .events = POLLOUT};
				while (err == EALREADY && poll(&p, 1, 100) <= 0)
					if (lx_signal_deliverable(lx_self()) || atomic_load(&lx_exiting)) return -4;
				int pend = 0;
				socklen_t pl = sizeof pend;
				interrupted = 0;
				return !getsockopt(h, SOL_SOCKET, SO_ERROR, &pend, &pl) && pend ? lx_err(pend) : 0;
			}
			interrupted = err == EINTR ? h + 1 : 0;
			errno = err;
		}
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
	case 201: {
		int n = (int)A(1);  // Linux lets one connection more wait than asked for (Darwin: just as many, and its maximum for 0)
		if (listen(h, n >= 0 && n < SOMAXCONN ? n + 1 : n)) return lx_err(errno);
		mark_listening(h);
		return 0;
	}
	case 202: case 242: {  // accept, accept4(fd, addr, len, flags)
		union hsa ss;
		socklen_t sl = sizeof ss;
		if (!lx_fd_room(1)) return -24;  // the connection stays queued
		int c = accept(h, (struct sockaddr *)&ss, &sl);
		if (c < 0) return lx_err(errno);
		if (fcntl(c, F_GETFL) & O_NONBLOCK) fcntl(c, F_SETFL, 0);  // Darwin hands the listener's on, Linux does not
		if (ss.ss.ss_family == AF_UNIX) sock_register(c);
		long ae = A(1) ? sa_out((struct sockaddr *)&ss, sl, (uint8_t *)A(1), (uint32_t *)A(2)) : 0;
		if (ae) { close(c); return ae; }  // as Linux: the connection is lost
		if (ty == LX_DEV_SEQPACKET) seq_setup(c);
		return install(c, nr == 242 ? (long)A(3) : 0, ty == LX_DEV_SEQPACKET ? ty : 0);
	}
	case 204: case 205: {  // getsockname, getpeername
		union hsa ss;
		socklen_t sl = sizeof ss;
		if ((nr == 204 ? getsockname : getpeername)(h, (struct sockaddr *)&ss, &sl)) return lx_err(errno);
		return sa_out((struct sockaddr *)&ss, sl, (uint8_t *)A(1), (uint32_t *)A(2));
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
		if (lm.name && (int32_t)lm.namelen < 0) return -22;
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

void lx_net_recycle(void) {  // no socket of the last guest's is left
	memset(seq_busy, 0, sizeof seq_busy), memset(seq_raised, 0, sizeof seq_raised);
	memset(kept, 0, sizeof kept);
	memset(passcred_ids, 0, sizeof passcred_ids), passcred_n = 0;
	for (int i = 0; i < 8; i++) atomic_store(&refused[i], 0);
}

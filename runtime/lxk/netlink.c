// AF_NETLINK sockets: NETLINK_KOBJECT_UEVENT (udev monitors) and NETLINK_ROUTE dumps of links, addresses and the
// default routes from the host's getifaddrs: musl's getifaddrs and if_nameindex, GLib's GNetworkMonitor,
// iproute2's `ip addr`. A route socket is a datagram socket connected to itself (lx_self_dgram): a request's reply
// is queued at send time. A uevent socket is one end of a pair whose other end the kernel server keeps and writes
// events to (as input.c does). Either way poll/epoll work, and fork and dup need nothing extra.
// shortcut: no route change notifications (RTMGRP_*), only dumps (no single-object gets), and nothing can be
// configured; events need a host path monitor when a guest must follow Wi-Fi going away.
#include "lxk.h"
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#define NLMAX 4096  // one datagram, either way (musl reads with 8 KiB)
#define A(i) (r->x[i])

struct l_msghdr { void *name; uint32_t namelen, pad0; struct iovec *iov; uint64_t iovlen; void *control;
                  uint64_t controllen; int32_t flags, pad1; };
struct nlh { uint32_t len; uint16_t type, flags; uint32_t seq, pid; };

struct out { int h; uint32_t seq; size_t n, msg; long err; uint8_t b[NLMAX]; };

static void flush(struct out *o) {
	if (o->n && !o->err && send(o->h, o->b, o->n, MSG_DONTWAIT) < 0) o->err = -105;  // ENOBUFS: reader too slow
	o->n = 0;
}
static void begin(struct out *o, int type, int flags, const void *body, size_t len) {
	if (o->n + 512 > sizeof o->b) flush(o);  // every message here is far below 512 bytes
	struct nlh h = {(uint32_t)(sizeof h + len), (uint16_t)type, (uint16_t)flags, o->seq, (uint32_t)lx_getpid()};
	o->msg = o->n;
	memcpy(o->b + o->n, &h, sizeof h);
	memcpy(o->b + o->n + sizeof h, body, len);
	o->n += sizeof h + len;  // all bodies are multiples of 4
}
static void attr(struct out *o, int type, const void *v, size_t len) {
	uint16_t h[2] = {(uint16_t)(4 + len), (uint16_t)type};
	size_t all = (4 + len + 3) & ~(size_t)3;
	memset(o->b + o->n, 0, all);
	memcpy(o->b + o->n, h, 4);
	memcpy(o->b + o->n + 4, v, len);
	o->n += all;
	uint32_t ml = (uint32_t)(o->n - o->msg);
	memcpy(o->b + o->msg, &ml, 4);
}

// ---- host interfaces ----
struct nif { char name[IFNAMSIZ]; uint32_t idx, flags, mtu; int hw, v4, v6; uint8_t mac[6]; };

static int is_global(const struct sockaddr *sa) {
	if (sa->sa_family == AF_INET) {
		uint32_t a = ntohl(((const struct sockaddr_in *)(const void *)sa)->sin_addr.s_addr);
		return a >> 24 != 127 && a >> 16 != 0xa9fe;
	}
	const struct in6_addr *a = &((const struct sockaddr_in6 *)(const void *)sa)->sin6_addr;
	return !IN6_IS_ADDR_LINKLOCAL(a) && !IN6_IS_ADDR_LOOPBACK(a);
}

// Loopback and the interfaces with a usable address; Darwin's idle ones (awdl0, anpi0, ...) would only confuse.
static int links(const struct ifaddrs *l, struct nif *out, int max) {
	int n = 0;
	for (const struct ifaddrs *i = l; i && n < max; i = i->ifa_next) {
		if (!i->ifa_addr || i->ifa_addr->sa_family != AF_LINK || !(i->ifa_flags & IFF_UP)) continue;
		const struct sockaddr_dl *dl = (const void *)i->ifa_addr;
		struct nif f = {.idx = dl->sdl_index, .hw = 65534, .mtu = 1500};  // ARPHRD_NONE
		int lo = !!(i->ifa_flags & IFF_LOOPBACK);
		strlcpy(f.name, lo ? "lo" : i->ifa_name, sizeof f.name);
		if (i->ifa_data) f.mtu = ((const struct if_data *)i->ifa_data)->ifi_mtu;
		if (lo) f.hw = 772;
		else if (dl->sdl_alen == 6) { f.hw = 1; memcpy(f.mac, LLADDR(dl), 6); }
		f.flags = (i->ifa_flags & 0x5b) | (i->ifa_flags & IFF_MULTICAST ? 0x1000 : 0) |  // UP BROADCAST LOOPBACK P2P RUNNING
		          (i->ifa_flags & IFF_RUNNING ? 0x10000 : 0);                            // LOWER_UP
		for (const struct ifaddrs *a = l; a; a = a->ifa_next) {
			if (!a->ifa_addr || strcmp(a->ifa_name, i->ifa_name)) continue;
			int fam = a->ifa_addr->sa_family;
			if ((fam != AF_INET && fam != AF_INET6) || !is_global(a->ifa_addr)) continue;
			if (fam == AF_INET) f.v4 = 1; else f.v6 = 1;
		}
		if (lo || f.v4 || f.v6) out[n++] = f;
	}
	return n;
}

static void dump_links(struct out *o, const struct nif *f, int n) {
	for (int i = 0; i < n; i++, f++) {
		struct { uint8_t fam, pad; uint16_t type; int32_t idx; uint32_t flags, change; } m =
		    {0, 0, (uint16_t)f->hw, (int32_t)f->idx, f->flags, 0};
		begin(o, 16, 2, &m, sizeof m);  // RTM_NEWLINK, NLM_F_MULTI
		uint32_t q = 1000;
		uint8_t oper = f->hw == 772 ? 0 : 6;  // IF_OPER_UNKNOWN / UP
		attr(o, 3, f->name, strlen(f->name) + 1);
		attr(o, 13, &q, 4);
		attr(o, 16, &oper, 1);
		attr(o, 4, &f->mtu, 4);
		if (f->hw != 65534) {
			attr(o, 1, f->mac, 6);
			attr(o, 2, f->hw == 1 ? (const void *)"\xff\xff\xff\xff\xff\xff" : f->mac, 6);
		}
	}
}

static void dump_addrs(struct out *o, const struct ifaddrs *l, const struct nif *f, int n, int want) {
	for (; l; l = l->ifa_next) {
		if (!l->ifa_addr) continue;
		int fam = l->ifa_addr->sa_family, v6 = fam == AF_INET6, k = 0;
		if ((fam != AF_INET && !v6) || (want && want != (v6 ? 10 : 2))) continue;
		uint32_t idx = if_nametoindex(l->ifa_name);
		while (k < n && f[k].idx != idx) k++;
		if (k == n) continue;
		uint8_t a[16], pl = 0;
		size_t al = v6 ? 16 : 4;
		memcpy(a, v6 ? (const void *)&((const struct sockaddr_in6 *)(const void *)l->ifa_addr)->sin6_addr
		             : (const void *)&((const struct sockaddr_in *)(const void *)l->ifa_addr)->sin_addr, al);
		if (l->ifa_netmask) {
			const uint8_t *m = v6 ? (const void *)&((const struct sockaddr_in6 *)(const void *)l->ifa_netmask)->sin6_addr
			                      : (const void *)&((const struct sockaddr_in *)(const void *)l->ifa_netmask)->sin_addr;
			for (size_t i = 0; i < al; i++) pl += (uint8_t)__builtin_popcount(m[i]);
		}
		int ll = v6 && a[0] == 0xfe && (a[1] & 0xc0) == 0x80;
		if (ll) a[2] = a[3] = 0;  // Darwin keeps the scope id in there
		struct { uint8_t fam, plen, flags, scope; uint32_t idx; } m =
		    {v6 ? 10 : 2, pl, 0x80, f[k].hw == 772 ? 254 : ll ? 253 : 0, idx};  // IFA_F_PERMANENT
		begin(o, 20, 2, &m, sizeof m);  // RTM_NEWADDR
		attr(o, 1, a, al);
		if (v6) continue;
		attr(o, 2, a, 4);
		attr(o, 3, f[k].name, strlen(f[k].name) + 1);
		if ((l->ifa_flags & IFF_BROADCAST) && l->ifa_broadaddr)
			attr(o, 4, &((const struct sockaddr_in *)(const void *)l->ifa_broadaddr)->sin_addr, 4);
	}
}

// One default route per family, without a gateway (the host's is not readable from a sandboxed app). Always there,
// on lo when no interface qualifies: GNetworkMonitor calls a system without one offline, and as no change is ever
// reported here a guest started without Wi-Fi would stay offline for good.
static void dump_routes(struct out *o, const struct nif *f, int n, int want) {
	for (int v6 = 0; v6 < 2; v6++) {
		if (want && want != (v6 ? 10 : 2)) continue;
		uint32_t oif = 1;
		for (int i = n - 1; i >= 0; i--) if (v6 ? f[i].v6 : f[i].v4) oif = f[i].idx;
		struct { uint8_t fam, dst, src, tos, table, proto, scope, type; uint32_t flags; } m =
		    {v6 ? 10 : 2, 0, 0, 0, 254, 3, 0, 1, 0};  // RT_TABLE_MAIN, RTPROT_BOOT, RTN_UNICAST
		begin(o, 24, 2, &m, sizeof m);  // RTM_NEWROUTE
		attr(o, 4, &oif, 4);
	}
}

static long route_request(int h, const uint8_t *b, size_t n) {
	struct out o = {.h = h};
	for (size_t off = 0; n - off >= sizeof(struct nlh);) {
		struct nlh q;
		memcpy(&q, b + off, sizeof q);
		if (q.len < sizeof q || q.len > n - off) break;
		int want = q.len > sizeof q ? b[off + sizeof q] : 0;  // every rtnetlink body starts with the family
		o.seq = q.seq;
		if (q.type >= 16) {  // below: NOOP, ERROR, DONE
			int32_t e = (q.type & 3) != 2 ? -1 : -95;  // changes: EPERM; gets not known here: EOPNOTSUPP
			int known = q.type == 18 || q.type == 22 || q.type == 26;  // RTM_GETLINK, GETADDR, GETROUTE
			if (known && (q.flags & 0x300) == 0x300) {                  // NLM_F_DUMP
				struct ifaddrs *l = NULL;
				struct nif f[32];
				if (getifaddrs(&l)) l = NULL;
				int k = links(l, f, 32);
				if (q.type == 18) dump_links(&o, f, k);
				else if (q.type == 22) dump_addrs(&o, l, f, k, want);
				else dump_routes(&o, f, k, want);
				if (l) freeifaddrs(l);
				e = 0;
				begin(&o, 3, 2, &e, 4);  // NLMSG_DONE
			} else {
				struct { int32_t e; struct nlh q; } m = {e, q};
				begin(&o, 2, 0, &m, sizeof m);  // NLMSG_ERROR
			}
		}
		size_t step = ((size_t)q.len + 3) & ~(size_t)3;
		if (step > n - off) break;
		off += step;
	}
	flush(&o);
	return o.err ? o.err : (long)n;
}

// ---- uevents, server side ----
// Each uevent socket in any guest process is a subscriber. Its bind() sends the group mask down the socket itself,
// read here before the next event: no id to match sockets by, and a fork child's inherited fd is the same socket.
#define NUE 256
static struct { int fd; uint32_t groups; } ue[NUE];  // fd 0: free
static pthread_mutex_t ue_lock = PTHREAD_MUTEX_INITIALIZER;

// 0: its socket is closed everywhere (the slot is freed). Darwin reports no EOF on a datagram pair, but drops the
// connection when the peer goes [VERIFY] on iOS.
static int ue_alive(int i) {
	struct sockaddr_storage ss;
	socklen_t sl = sizeof ss;
	uint32_t g;
	ssize_t n = 0;
	for (int k = 0; k < 64 && (n = recv(ue[i].fd, &g, sizeof g, MSG_DONTWAIT)) >= 0; k++)  // bounded: never spins
		if (n == sizeof g) ue[i].groups = g;
	if ((n >= 0 || errno == EAGAIN || errno == EINTR) && !getpeername(ue[i].fd, (struct sockaddr *)&ss, &sl)) return 1;
	close(ue[i].fd);
	ue[i].fd = 0;
	return 0;
}

long lx_uevent_local(int *fd_out) {
	*fd_out = -1;
	int sv[2], sz = 65536;
	if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv)) return lx_err(errno);
	fcntl(sv[0], F_SETFD, FD_CLOEXEC);
	fcntl(sv[1], F_SETFD, FD_CLOEXEC);
	fcntl(sv[1], F_SETFL, O_NONBLOCK);  // a listener that does not read loses events, never blocks the server
	setsockopt(sv[0], SOL_SOCKET, SO_RCVBUF, &sz, sizeof sz);  // Darwin's default holds only a few events [VERIFY]
	setsockopt(sv[1], SOL_SOCKET, SO_SNDBUF, &sz, sizeof sz);
	pthread_mutex_lock(&ue_lock);
	int at = -1;
	for (int i = 0; i < NUE; i++)  // closed ones leave here too, so they do not pile up between events
		if ((!ue[i].fd || !ue_alive(i)) && at < 0) at = i;
	if (at >= 0) { ue[at].fd = sv[1]; ue[at].groups = 0; }
	pthread_mutex_unlock(&ue_lock);
	if (at < 0) { close(sv[0]); close(sv[1]); return -24; }
	*fd_out = sv[0];
	return 0;
}

static uint32_t murmur2(const char *s) {  // libudev's util_string_hash32
	const uint32_t m = 0x5bd1e995;
	size_t len = strlen(s);
	uint32_t h = (uint32_t)len, k;
	for (; len >= 4; s += 4, len -= 4) {
		memcpy(&k, s, 4);
		k *= m;
		k ^= k >> 24;
		h = h * m ^ k * m;
	}
	if (len == 3) h ^= (uint32_t)(uint8_t)s[2] << 16;
	if (len >= 2) h ^= (uint32_t)(uint8_t)s[1] << 8;
	if (len >= 1) h = (h ^ (uint8_t)s[0]) * m;
	h ^= h >> 13;
	h *= m;
	return h ^ h >> 15;
}

// A "change" event of the device at /sys<devpath>. props: its uevent file (KEY=value lines).
// Group 1 (kernel) and 4 (libudev-zero's "udev") get "change@devpath" + properties; group 2 (udev monitor of eudev's
// and systemd's libudev) gets the libudev header. shortcut: no tags, devtype or udev db properties.
void lx_uevent_change(const char *devpath, const char *subsystem, const char *props) {
	static uint64_t seq;
	struct { char prefix[8]; uint32_t magic, size, off, len, subsys, devtype, bloom_hi, bloom_lo; } h = {
	    "libudev", htonl(0xfeedcafe), sizeof h, sizeof h, 0, htonl(murmur2(subsystem)), 0, 0, 0};
	uint8_t raw[1024], udev[sizeof h + 1024];
	pthread_mutex_lock(&ue_lock);
	int n = snprintf((char *)raw, sizeof raw, "change@%s", devpath) + 1, start = n;
	n += snprintf((char *)raw + n, sizeof raw - (size_t)n, "ACTION=change%cDEVPATH=%s%cSUBSYSTEM=%s%cSEQNUM=%llu%c%s", 0,
	              devpath, 0, subsystem, 0, (unsigned long long)++seq, 0, props);  // all callers are far below the size
	for (int i = start; i < n; i++) if (raw[i] == '\n') raw[i] = 0;
	h.len = (uint32_t)(n - start);
	memcpy(udev, &h, sizeof h);
	memcpy(udev + sizeof h, raw + start, h.len);
	for (int i = 0; i < NUE; i++) {
		if (!ue[i].fd || !ue_alive(i)) continue;
		if (ue[i].groups & 5) (void)!send(ue[i].fd, raw, (size_t)n, MSG_DONTWAIT);
		if (ue[i].groups & 2) (void)!send(ue[i].fd, udev, sizeof h + h.len, MSG_DONTWAIT);
	}
	pthread_mutex_unlock(&ue_lock);
}

static long nl_send(int h, int route, const struct iovec *iov, uint64_t cnt) {
	uint8_t b[NLMAX];
	size_t n = 0;
	for (uint64_t i = 0; i < cnt; i++) {
		if (iov[i].iov_len > sizeof b - n) return -90;  // EMSGSIZE
		memcpy(b + n, iov[i].iov_base, iov[i].iov_len);
		n += iov[i].iov_len;
	}
	return route ? route_request(h, b, n) : (long)n;  // uevent: nobody else listens (and h carries only bind's mask)
}

static long nl_recv(int h, int route, struct l_msghdr *m, long fl) {
	uint8_t b[NLMAX];
	ssize_t n = recv(h, b, sizeof b, (fl & 2 ? MSG_PEEK : 0) | (fl & 0x40 ? MSG_DONTWAIT : 0));
	if (n < 0) return lx_err(errno);
	size_t done = 0;
	for (uint64_t i = 0; i < m->iovlen && done < (size_t)n; i++) {
		size_t c = m->iov[i].iov_len < (size_t)n - done ? m->iov[i].iov_len : (size_t)n - done;
		memcpy(m->iov[i].iov_base, b + done, c);
		done += c;
	}
	if (m->name) {  // the kernel: sockaddr_nl with pid 0; an event says which group it is for (libudev checks)
		uint8_t nl[12] = {16};
		if (!route) nl[8] = n >= 8 && !memcmp(b, "libudev", 8) ? 2 : 1;  // libudev-zero's 4 takes 1 with pid 0
		memcpy(m->name, nl, m->namelen < 12 ? m->namelen : 12);
		m->namelen = 12;
	}
	m->flags = done < (size_t)n ? 0x20 : 0;  // MSG_TRUNC
	// SCM_CREDENTIALS of the kernel (pid, uid, gid 0): libudev drops events without them.
	// shortcut: attached without asking for SO_PASSCRED (a fork child would lose a per-process flag)
	struct { uint64_t len; int32_t level, type, cred[3], pad; } c = {28, 1, 2, {0, 0, 0}, 0};
	if (!route && m->control && m->controllen >= 28) {
		if (m->controllen > sizeof c) m->controllen = sizeof c;
		memcpy(m->control, &c, m->controllen);
	} else {
		if (!route && m->control) m->flags |= 0x8;  // MSG_CTRUNC
		m->controllen = 0;
	}
	return fl & 0x20 ? n : (long)done;        // with it as a flag: the full length (GLib sizes its buffer so)
}

long lx_nl_socket(long type, long proto) {
	int ty = (int)(type & 0xf);
	if (ty != 2 && ty != 3) return -94;               // ESOCKTNOSUPPORT
	if (proto != 0 && proto != 15) return -93;         // EPROTONOSUPPORT: audit, generic, ... as on a kernel without
	int h = -1;
	if (proto) {
		long r = lk_uevent(&h);
		if (r < 0 || h < 0) return r < 0 ? r : -24;
	} else if ((h = lx_self_dgram()) < 0) return h;
	int sz = 65536;  // Darwin's default holds only one or two datagrams [VERIFY] on iOS
	setsockopt(h, SOL_SOCKET, SO_SNDBUF, &sz, sizeof sz);
	setsockopt(h, SOL_SOCKET, SO_RCVBUF, &sz, sizeof sz);
	if (type & 04000) fcntl(h, F_SETFL, fcntl(h, F_GETFL) | O_NONBLOCK);
	return lx_fd_install(h, 0, -1, (type & 02000000) != 0, proto ? LX_DEV_NETLINK : LX_DEV_NLROUTE);
}

// Socket calls on a netlink fd (host fd h). *handled = 0: the generic code does it.
long lx_nl_call(long nr, struct lx_regs *r, int h, int route, int *handled) {
	*handled = 1;
	switch (nr) {
	case 200:  // bind: a uevent socket tells the server its groups (struct sockaddr_nl)
		if (!route && A(2) >= 12) (void)!send(h, (const uint8_t *)A(1) + 8, 4, MSG_DONTWAIT);
		return 0;
	case 203: case 208: return 0;  // connect, setsockopt (SO_PASSCRED, buffer sizes)
	case 204: {                              // getsockname: struct sockaddr_nl {family, pad, pid, groups}
		uint8_t nl[12] = {16, 0};
		uint32_t pid = (uint32_t)lx_getpid(), *len = (uint32_t *)A(2);
		memcpy(nl + 4, &pid, 4);
		memcpy((void *)A(1), nl, *len < 12 ? *len : 12);
		*len = 12;
		return 0;
	}
	case 206: {  // sendto
		struct iovec iov = {(void *)A(1), A(2)};
		return nl_send(h, route, &iov, 1);
	}
	case 207: {  // recvfrom
		struct iovec iov = {(void *)A(1), A(2)};
		struct l_msghdr m = {.iov = &iov, .iovlen = 1};
		if (A(4) && A(5)) { m.name = (void *)A(4); m.namelen = *(uint32_t *)A(5); }
		long v = nl_recv(h, route, &m, (long)A(3));
		if (v >= 0 && m.name) *(uint32_t *)A(5) = m.namelen;
		return v;
	}
	case 211: { const struct l_msghdr *m = (const void *)A(1); return nl_send(h, route, m->iov, m->iovlen); }
	case 212: return nl_recv(h, route, (struct l_msghdr *)A(1), (long)A(2));
	}
	*handled = 0;
	return 0;
}

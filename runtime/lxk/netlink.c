// AF_NETLINK sockets: NETLINK_KOBJECT_UEVENT (udev monitors; devices are static, so no event ever comes) and
// NETLINK_ROUTE dumps of links, addresses and the default routes (interfaces: netif.c), and gets of one link or of
// the route to a destination: musl's getifaddrs and if_nameindex, GLib's GNetworkMonitor, iproute2. Either is a
// datagram socket connected to itself (lx_self_dgram): a request's reply is queued at send time, poll/epoll work,
// and fork and dup need nothing extra.
// shortcut: no change notifications (RTMGRP_*) and nothing can be configured;
// events need a host path monitor when a guest must follow Wi-Fi going away.
#include "lxk.h"
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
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

static void put_link(struct out *o, const struct lx_netif *f, int flags) {
	struct { uint8_t fam, pad; uint16_t type; int32_t idx; uint32_t flags, change; } m =
	    {0, 0, (uint16_t)f->hw, (int32_t)f->idx, f->flags, 0};
	begin(o, 16, flags, &m, sizeof m);  // RTM_NEWLINK
	uint32_t q = LX_TXQLEN;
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

static void dump_addrs(struct out *o, const struct lx_netlist *l, int want) {
	for (int i = 0; i < l->na; i++) {
		const struct lx_ifaddr *g = &l->a[i];
		const struct lx_netif *f = &l->f[g->ifc];
		int v6 = g->fam == 10, ll = v6 && g->addr[0] == 0xfe && (g->addr[1] & 0xc0) == 0x80;
		if (want && want != g->fam) continue;
		struct { uint8_t fam, plen, flags, scope; uint32_t idx; } m =
		    {g->fam, g->plen, 0x80, f->hw == 772 ? 254 : ll ? 253 : 0, f->idx};  // IFA_F_PERMANENT
		begin(o, 20, 2, &m, sizeof m);  // RTM_NEWADDR
		attr(o, 1, g->addr, v6 ? 16 : 4);
		if (v6) continue;
		attr(o, 2, g->addr, 4);
		attr(o, 3, f->name, strlen(f->name) + 1);
		if (g->has_brd) attr(o, 4, g->brd, 4);
	}
}

// Attribute `type` in b[0..n) with its payload length, or NULL.
static const uint8_t *find_attr(const uint8_t *b, size_t n, int type, size_t *len) {
	for (size_t off = 0; off + 4 <= n;) {
		uint16_t h[2];
		memcpy(h, b + off, 4);
		if (h[0] < 4 || h[0] > n - off) break;
		if ((h[1] & 0x3fff) == type) { *len = h[0] - 4u; return b + off + 4; }
		off += (h[0] + 3u) & ~3u;
	}
	return NULL;
}

// RTM_GETLINK of one link (`ip link show dev X`): by ifi_index, else by IFLA_IFNAME.
static int get_link(struct out *o, const struct lx_netlist *l, const uint8_t *body, size_t n) {
	if (n < 16) return -22;
	int32_t idx;
	memcpy(&idx, body + 4, 4);
	size_t nl = 0;
	const char *name = (const char *)find_attr(body + 16, n - 16, 3, &nl);
	if (idx <= 0 && !name) return -22;
	for (int i = 0; i < l->n; i++) {
		const struct lx_netif *f = &l->f[i];
		if (idx > 0 ? f->idx != (uint32_t)idx : strnlen(name, nl) != strlen(f->name) || memcmp(name, f->name, strlen(f->name)))
			continue;
		put_link(o, f, 0);
		return 0;
	}
	return -19;  // ENODEV
}

// RTM_GETROUTE of one destination (`ip route get`): the host's own choice, asked by connecting a UDP socket (which
// sends nothing) and finding the interface that has the source address it got.
// shortcut: no gateway (see dump_routes); RTA_OIF only scopes a link-local destination
static int get_route(struct out *o, const struct lx_netlist *l, const uint8_t *body, size_t n) {
	if (n < 12) return -22;
	int fam = body[0], v6 = fam == 10;
	if (fam != 2 && !v6) return -95;
	size_t al = v6 ? 16 : 4, len = 0, ol = 0;
	const uint8_t *dst = find_attr(body + 12, n - 12, 1, &len), *oif = find_attr(body + 12, n - 12, 4, &ol);
	if (!dst || len != al) return -22;
	union { struct sockaddr sa; struct sockaddr_in in; struct sockaddr_in6 in6; } a = {0};
	socklen_t sl = v6 ? sizeof a.in6 : sizeof a.in;
	a.sa.sa_family = v6 ? AF_INET6 : AF_INET;
	a.sa.sa_len = (uint8_t)sl;
	if (v6) {
		memcpy(&a.in6.sin6_addr, dst, 16);
		a.in6.sin6_port = htons(9);
		if (oif && ol == 4 && IN6_IS_ADDR_LINKLOCAL(&a.in6.sin6_addr)) memcpy(&a.in6.sin6_scope_id, oif, 4);
	} else {
		memcpy(&a.in.sin_addr, dst, 4);
		a.in.sin_port = htons(9);
	}
	int s = socket(a.sa.sa_family, SOCK_DGRAM, 0);
	if (s < 0) return (int)lx_err(errno);
	if (connect(s, &a.sa, sl) || getsockname(s, &a.sa, &sl)) {
		int e = (int)lx_err(errno);
		close(s);
		return e;
	}
	close(s);
	uint8_t src[16] = {0};
	memcpy(src, v6 ? (const void *)&a.in6.sin6_addr : (const void *)&a.in.sin_addr, al);
	if (v6 && src[0] == 0xfe && (src[1] & 0xc0) == 0x80) src[2] = src[3] = 0;
	int k = -1, local = !v6 && dst[0] == 127, lo = -1;
	for (int i = 0; i < l->na; i++) {
		if (l->a[i].fam != fam) continue;
		if (k < 0 && !memcmp(l->a[i].addr, src, al)) k = l->a[i].ifc;
		local |= !memcmp(l->a[i].addr, dst, al);
	}
	for (int i = 0; i < l->n; i++) if (l->f[i].hw == 772) lo = i;
	if (local && lo >= 0) k = lo;  // the host's own addresses are reached over loopback
	if (k < 0) return -101;        // ENETUNREACH
	struct { uint8_t fam, dst, src, tos, table, proto, scope, type; uint32_t flags; } m =
	    {(uint8_t)fam, (uint8_t)(al * 8), 0, 0, local ? 255 : 254, 0, local ? 254 : 0, local ? 2 : 1, 0x200};  // cloned
	begin(o, 24, 0, &m, sizeof m);  // RTM_NEWROUTE
	uint32_t table = m.table;
	attr(o, 15, &table, 4);
	attr(o, 1, dst, al);
	attr(o, 4, &l->f[k].idx, 4);
	attr(o, 7, src, al);  // RTA_PREFSRC
	return 0;
}

// One default route per family, without a gateway (the host's is not readable from a sandboxed app). Always there,
// on lo when no interface qualifies: GNetworkMonitor calls a system without one offline, and as no change is ever
// reported here a guest started without Wi-Fi would stay offline for good.
static void dump_routes(struct out *o, const struct lx_netif *f, int n, int want) {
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
				struct lx_netlist l;
				lx_netlist(&l);
				if (q.type == 18) for (int i = 0; i < l.n; i++) put_link(&o, &l.f[i], 2);  // NLM_F_MULTI
				else if (q.type == 22) dump_addrs(&o, &l, want);
				else dump_routes(&o, l.f, l.n, want);
				e = 0;
				begin(&o, 3, 2, &e, 4);  // NLMSG_DONE
			} else {
				if (q.type == 18 || q.type == 26) {  // one link, one route
					struct lx_netlist l;
					lx_netlist(&l);
					e = (q.type == 18 ? get_link : get_route)(&o, &l, b + off + sizeof q, q.len - sizeof q);
				}
				if (e || (q.flags & 4)) {  // NLM_F_ACK
					struct { int32_t e; struct nlh q; } m = {e, q};
					begin(&o, 2, 0, &m, sizeof m);  // NLMSG_ERROR
				}
			}
		}
		size_t step = ((size_t)q.len + 3) & ~(size_t)3;
		if (step > n - off) break;
		off += step;
	}
	flush(&o);
	return o.err ? o.err : (long)n;
}

static long nl_send(int h, int route, const struct iovec *iov, uint64_t cnt) {
	uint8_t b[NLMAX];
	size_t n = 0;
	for (uint64_t i = 0; i < cnt; i++) {
		if (iov[i].iov_len > sizeof b - n) return -90;  // EMSGSIZE
		memcpy(b + n, iov[i].iov_base, iov[i].iov_len);
		n += iov[i].iov_len;
	}
	return route ? route_request(h, b, n) : (long)n;  // uevent: nobody else listens
}

static long nl_recv(int h, struct l_msghdr *m, long fl) {
	uint8_t b[NLMAX];
	ssize_t n = recv(h, b, sizeof b, (fl & 2 ? MSG_PEEK : 0) | (fl & 0x40 ? MSG_DONTWAIT : 0));
	if (n < 0) return lx_err(errno);
	size_t done = 0;
	for (uint64_t i = 0; i < m->iovlen && done < (size_t)n; i++) {
		size_t c = m->iov[i].iov_len < (size_t)n - done ? m->iov[i].iov_len : (size_t)n - done;
		memcpy(m->iov[i].iov_base, b + done, c);
		done += c;
	}
	if (m->name) {  // the kernel: sockaddr_nl with pid 0
		uint8_t nl[12] = {16};
		memcpy(m->name, nl, m->namelen < 12 ? m->namelen : 12);
		m->namelen = 12;
	}
	m->controllen = 0;
	m->flags = done < (size_t)n ? 0x20 : 0;  // MSG_TRUNC
	return fl & 0x20 ? n : (long)done;        // with it as a flag: the full length (GLib sizes its buffer so)
}

long lx_nl_socket(long type, long proto) {
	int ty = (int)(type & 0xf);
	if (ty != 2 && ty != 3) return -94;               // ESOCKTNOSUPPORT
	if (proto != 0 && proto != 15) return -93;         // EPROTONOSUPPORT: audit, generic, ... as on a kernel without
	int h = lx_self_dgram();
	if (h < 0) return h;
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
	case 200: case 203: case 208: return 0;  // bind (groups), connect, setsockopt (SO_PASSCRED, buffer sizes)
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
		long v = nl_recv(h, &m, (long)A(3));
		if (v >= 0 && m.name) *(uint32_t *)A(5) = m.namelen;
		return v;
	}
	case 211: { const struct l_msghdr *m = (const void *)A(1); return nl_send(h, route, m->iov, m->iovlen); }
	case 212: return nl_recv(h, (struct l_msghdr *)A(1), (long)A(2));
	}
	*handled = 0;
	return 0;
}

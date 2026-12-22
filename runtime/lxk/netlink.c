// AF_NETLINK sockets: NETLINK_KOBJECT_UEVENT (udev monitors) and NETLINK_ROUTE dumps and change events of links,
// addresses and the default routes (interfaces: netif.c), and gets of one link or of the route to a destination: musl's getifaddrs and
// if_nameindex, GLib's GNetworkMonitor, iproute2. A route socket is a datagram socket connected to itself
// (lx_self_dgram): a request's reply is queued at send time. A uevent socket is one end of a pair whose other end the
// kernel server keeps and writes events to (as input.c does). Either way poll/epoll work, and fork and dup need
// nothing extra. A route socket that subscribes to multicast groups (RTMGRP_*) is turned into such a pair end too: the
// server sends it the changes netif.c finds and, as only the server can queue on it now, answers its requests.
// shortcut: nothing can be configured.
#include "lxk.h"
#include <errno.h>
#include <fcntl.h>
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

struct out { int h; uint32_t seq, pid; size_t n, msg; long err; uint8_t b[NLMAX]; };

static void flush(struct out *o) {
	if (o->n && !o->err && send(o->h, o->b, o->n, MSG_DONTWAIT) < 0) o->err = -105;  // ENOBUFS: reader too slow
	o->n = 0;
}
static void begin(struct out *o, int type, int flags, const void *body, size_t len) {
	if (o->n + 512 > sizeof o->b) flush(o);  // every message here is far below 512 bytes
	struct nlh h = {(uint32_t)(sizeof h + len), (uint16_t)type, (uint16_t)flags, o->seq, o->pid};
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

static void put_link(struct out *o, const struct lx_netif *f, int type, int flags) {
	struct { uint8_t fam, pad; uint16_t type; int32_t idx; uint32_t flags, change; } m =
	    {0, 0, (uint16_t)f->hw, (int32_t)f->idx, f->flags, 0};
	begin(o, type, flags, &m, sizeof m);  // RTM_NEWLINK, DELLINK
	uint32_t q = LX_TXQLEN;
	uint8_t oper = f->hw == 772 ? 0 : 6;  // IF_OPER_UNKNOWN / UP
	attr(o, 3, f->name, strlen(f->name) + 1);
	attr(o, 13, &q, 4);
	attr(o, 16, &oper, 1);
	attr(o, 4, &f->mtu, 4);
	uint64_t st[23] = {f->rx_packets, f->tx_packets, f->rx_bytes, f->tx_bytes, f->rx_errs, f->tx_errs, f->rx_drop, 0,
	                   f->rx_mcast, f->tx_colls};
	attr(o, 23, st, sizeof st);  // IFLA_STATS64
	if (f->hw != 65534) {
		attr(o, 1, f->mac, 6);
		attr(o, 2, f->hw == 1 ? (const void *)"\xff\xff\xff\xff\xff\xff" : f->mac, 6);
	}
}

static void put_addr(struct out *o, const struct lx_netlist *l, int i, int type, int flags) {
	const struct lx_ifaddr *g = &l->a[i];
	const struct lx_netif *f = &l->f[g->ifc];
	int v6 = g->fam == 10, ll = v6 && g->addr[0] == 0xfe && (g->addr[1] & 0xc0) == 0x80;
	struct { uint8_t fam, plen, flags, scope; uint32_t idx; } m =
	    {g->fam, g->plen, 0x80, f->hw == 772 ? 254 : ll ? 253 : 0, f->idx};  // IFA_F_PERMANENT
	begin(o, type, flags, &m, sizeof m);  // RTM_NEWADDR, DELADDR
	attr(o, 1, g->addr, v6 ? 16 : 4);
	if (v6) return;
	attr(o, 2, g->addr, 4);
	attr(o, 3, f->name, strlen(f->name) + 1);
	if (g->has_brd) attr(o, 4, g->brd, 4);
}

static void put_route(struct out *o, const struct lx_route *rt, int v6, int type, int flags) {
	struct { uint8_t fam, dst, src, tos, table, proto, scope, type; uint32_t flags; } m =
	    {v6 ? 10 : 2, 0, 0, 0, 254, 3, 0, 1, 0};  // RT_TABLE_MAIN, RTPROT_BOOT, RTN_UNICAST
	begin(o, type, flags, &m, sizeof m);  // RTM_NEWROUTE, DELROUTE
	uint32_t table = m.table;
	attr(o, 15, &table, 4);
	attr(o, 4, &rt->oif, 4);
	if (rt->has_gw) attr(o, 5, rt->gw, v6 ? 16 : 4);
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
		put_link(o, f, 16, 0);
		return 0;
	}
	return -19;  // ENODEV
}

// RTM_GETROUTE of one destination (`ip route get`): the host's own choice, asked by connecting a UDP socket (which
// sends nothing) and finding the interface that has the source address it got.
// shortcut: RTA_OIF only scopes a link-local destination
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
	struct lx_route rt[2];
	lx_default_routes(l, rt);
	int onlink = local || dst[0] >= (v6 ? 0xfe : 224);  // link-local, multicast
	for (int i = 0; i < l->na && !onlink; i++) {  // or in a subnet of the interface
		const struct lx_ifaddr *g = &l->a[i];
		if (g->ifc != k || g->fam != fam) continue;
		int bits = g->plen, j = 0;
		while (j < bits / 8 && g->addr[j] == dst[j]) j++;
		onlink = bits && j == bits / 8 && !(bits % 8 && (g->addr[j] ^ dst[j]) >> (8 - bits % 8));
	}
	if (!onlink && rt[v6].has_gw && rt[v6].oif == l->f[k].idx) attr(o, 5, rt[v6].gw, al);  // RTA_GATEWAY
	return 0;
}

static void dump_routes(struct out *o, const struct lx_netlist *l, int want) {
	struct lx_route rt[2];
	lx_default_routes(l, rt);
	for (int v6 = 0; v6 < 2; v6++)
		if (rt[v6].up && (!want || want == (v6 ? 10 : 2))) put_route(o, &rt[v6], v6, 24, 2);
}

static long route_request(int h, const uint8_t *b, size_t n, uint32_t pid) {
	struct out o = {.h = h, .pid = pid};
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
				if (q.type == 18) for (int i = 0; i < l.n; i++) put_link(&o, &l.f[i], 16, 2);  // NLM_F_MULTI
				else if (q.type == 22) for (int i = 0; i < l.na; i++) { if (!want || want == l.a[i].fam) put_addr(&o, &l, i, 20, 2); }
				else dump_routes(&o, &l, want);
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

// ---- uevents and route monitors, server side ----
// Each uevent socket (and subscribed route socket) in any guest process is a subscriber. Its bind() sends the group mask down the socket itself,
// read here before the next event: no id to match sockets by, and a fork child's inherited fd is the same socket.
#define NUE 256
static struct { int fd, route; uint32_t groups; } ue[NUE];  // fd 0: free
static pthread_mutex_t ue_lock = PTHREAD_MUTEX_INITIALIZER;

// Reads what the subscriber sent: its groups (4 bytes; a route socket adds to them), and a route socket's requests
// (the sender's pid, then netlink messages), answered here.
// 0: its socket is closed everywhere (the slot is freed). Darwin reports no EOF on a datagram pair, but drops the
// connection when the peer goes [VERIFY] on iOS.
static int ue_alive(int i) {
	struct sockaddr_storage ss;
	socklen_t sl = sizeof ss;
	static uint8_t b[4 + NLMAX];  // under ue_lock
	uint32_t g;
	ssize_t n = 0;
	for (int k = 0; k < 64 && (n = recv(ue[i].fd, b, sizeof b, MSG_DONTWAIT)) >= 0; k++) {  // bounded: never spins
		if (n < 4) continue;
		memcpy(&g, b, 4);
		if (n == 4) ue[i].groups = ue[i].route ? ue[i].groups | g : g;
		else if (ue[i].route) route_request(ue[i].fd, b + 4, (size_t)n - 4, g);
	}
	if ((n >= 0 || errno == EAGAIN || errno == EINTR) && !getpeername(ue[i].fd, (struct sockaddr *)&ss, &sl)) return 1;
	close(ue[i].fd);
	ue[i].fd = 0;
	return 0;
}

long lx_uevent_local(int route, int *fd_out) {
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
	if (at >= 0) { ue[at].fd = sv[1]; ue[at].route = route; ue[at].groups = 0; }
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
		if (!ue[i].fd || !ue_alive(i) || ue[i].route) continue;
		if (ue[i].groups & 5) (void)!send(ue[i].fd, raw, (size_t)n, MSG_DONTWAIT);
		if (ue[i].groups & 2) (void)!send(ue[i].fd, udev, sizeof h + h.len, MSG_DONTWAIT);
	}
	pthread_mutex_unlock(&ue_lock);
}

void lx_nl_kick(void) {  // K_NLKICK: a route monitor sent a request
	pthread_mutex_lock(&ue_lock);
	for (int i = 0; i < NUE; i++) if (ue[i].fd && ue[i].route) ue_alive(i);
	pthread_mutex_unlock(&ue_lock);
}

// Sends the event in o to the members of group (RTMGRP_* bit). Caller holds ue_lock.
static void emit(struct out *o, uint32_t group) {
	for (int i = 0; i < NUE; i++)  // one that does not read loses events, as on Linux (no ENOBUFS note, though)
		if (ue[i].fd && ue[i].route && ue_alive(i) && ue[i].groups & group) (void)!send(ue[i].fd, o->b, o->n, MSG_DONTWAIT);
	o->n = 0;
}

static int has_link(const struct lx_netlist *l, const struct lx_netif *f, int same) {  // same: and unchanged
	for (int i = 0; i < l->n; i++) {
		const struct lx_netif *g = &l->f[i];
		if (g->idx == f->idx && !strcmp(g->name, f->name))
			return !same || (g->flags == f->flags && g->mtu == f->mtu && g->hw == f->hw && !memcmp(g->mac, f->mac, 6));
	}
	return 0;
}
static int has_addr(const struct lx_netlist *l, const struct lx_netlist *of, int k) {
	const struct lx_ifaddr *a = &of->a[k];
	for (int i = 0; i < l->na; i++) {
		const struct lx_ifaddr *g = &l->a[i];
		if (g->fam == a->fam && g->plen == a->plen && l->f[g->ifc].idx == of->f[a->ifc].idx && !memcmp(g->addr, a->addr, 16)) return 1;
	}
	return 0;
}

// The host's interfaces went from a to b (default routes ra, rb): the events Linux would send, teardown first.
void lx_nl_changes(const struct lx_netlist *a, const struct lx_netlist *b, const struct lx_route ra[2],
                   const struct lx_route rb[2]) {
	struct out o = {.h = -1};
	pthread_mutex_lock(&ue_lock);
	for (int v6 = 0; v6 < 2; v6++)
		if (ra[v6].up && memcmp(&ra[v6], &rb[v6], sizeof ra[v6])) {
			put_route(&o, &ra[v6], v6, 25, 0);
			emit(&o, v6 ? 0x400 : 0x40);  // RTMGRP_IPV6_ROUTE, IPV4_ROUTE
		}
	for (int i = 0; i < a->na; i++)
		if (!has_addr(b, a, i)) {
			put_addr(&o, a, i, 21, 0);
			emit(&o, a->a[i].fam == 10 ? 0x100 : 0x10);  // RTMGRP_IPV6_IFADDR, IPV4_IFADDR
		}
	for (int i = 0; i < a->n; i++)
		if (!has_link(b, &a->f[i], 0)) {
			put_link(&o, &a->f[i], 17, 0);
			emit(&o, 1);  // RTMGRP_LINK
		}
	for (int i = 0; i < b->n; i++)
		if (!has_link(a, &b->f[i], 1)) {
			put_link(&o, &b->f[i], 16, 0);
			emit(&o, 1);
		}
	for (int i = 0; i < b->na; i++)
		if (!has_addr(a, b, i)) {
			put_addr(&o, b, i, 20, 0);
			emit(&o, b->a[i].fam == 10 ? 0x100 : 0x10);
		}
	for (int v6 = 0; v6 < 2; v6++)
		if (rb[v6].up && memcmp(&ra[v6], &rb[v6], sizeof ra[v6])) {
			put_route(&o, &rb[v6], v6, 24, 0);
			emit(&o, v6 ? 0x400 : 0x40);
		}
	pthread_mutex_unlock(&ue_lock);
}

static long nl_send(int h, int route, const struct iovec *iov, uint64_t cnt) {
	uint8_t d[4 + NLMAX], *b = d + 4;
	size_t n = 0;
	for (uint64_t i = 0; i < cnt; i++) {
		if (iov[i].iov_len > NLMAX - n) return -90;  // EMSGSIZE
		memcpy(b + n, iov[i].iov_base, iov[i].iov_len);
		n += iov[i].iov_len;
	}
	if (route == 2) {  // subscribed: h's other end is the server's
		uint32_t pid = (uint32_t)lx_getpid();
		memcpy(d, &pid, 4);
		if (n && send(h, d, 4 + n, 0) < 0) return lx_err(errno);
		lk_nl_kick();
		return (long)n;
	}
	return route ? route_request(h, b, n, (uint32_t)lx_getpid()) : (long)n;  // uevent: nobody else listens
}

// Route socket fd g (host h) joins groups. The first time, h becomes a pair end whose other end the server keeps,
// under the same number. shortcut: a dup made before stays the old socket (nobody dups before bind).
static long nl_subscribe(int g, int h, uint32_t groups) {
	if (lx_fd_tty(g) != LX_DEV_NLMON) {
		int nh = -1;
		long r = lk_uevent(1, &nh);
		if (r < 0 || nh < 0) return r < 0 ? r : -24;
		int fl = fcntl(h, F_GETFL), fd = fcntl(h, F_GETFD);
		if (dup2(nh, h) < 0) { r = lx_err(errno); close(nh); return r; }
		close(nh);
		fcntl(h, F_SETFL, fl);
		fcntl(h, F_SETFD, fd);
		lx_files[g].tty = LX_DEV_NLMON;
	}
	return send(h, &groups, 4, 0) < 0 ? lx_err(errno) : 0;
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
		long r = lk_uevent(0, &h);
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
	case 200: {  // bind: the groups (struct sockaddr_nl) go to the server
		uint32_t groups = 0;
		if (A(2) >= 12) memcpy(&groups, (const uint8_t *)A(1) + 8, 4);
		if (!route) (void)!send(h, &groups, 4, MSG_DONTWAIT);
		else if (groups) return nl_subscribe((int)A(0), h, groups);
		return 0;
	}
	case 208:  // setsockopt: SOL_NETLINK NETLINK_ADD_MEMBERSHIP; the rest (SO_PASSCRED, buffer sizes) is accepted
		if (route && (int)A(1) == 270 && (int)A(2) == 1 && A(3) && A(4) >= 4) {
			uint32_t g = *(const uint32_t *)A(3);
			return g < 1 || g > 32 ? -22 : nl_subscribe((int)A(0), h, 1u << (g - 1));
		}
		return 0;
	case 203: return 0;  // connect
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

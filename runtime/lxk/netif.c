// The host's network interfaces as Linux would show them, one enumeration for netlink dumps (netlink.c), the
// SIOCGIF* ioctls and /sys/class/net, so the three agree. Nothing can be configured.
#include "lxk.h"
#include <errno.h>
#include <ftw.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <netinet/in.h>
#include <notify.h>
#include <poll.h>
#include <pthread.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>

// Address bytes of a host sockaddr. Darwin cuts netmasks short (sa_len), the rest of them is zero.
static void sa_addr(const struct sockaddr *sa, int v6, uint8_t out[16]) {
	size_t off = v6 ? offsetof(struct sockaddr_in6, sin6_addr) : offsetof(struct sockaddr_in, sin_addr);
	size_t n = sa && sa->sa_len > off ? sa->sa_len - off : 0, al = v6 ? 16 : 4;
	memset(out, 0, 16);
	if (n) memcpy(out, (const uint8_t *)sa + off, n < al ? n : al);
}

static int is_global(const struct sockaddr *sa) {
	if (sa->sa_family == AF_INET) {
		uint32_t a = ntohl(((const struct sockaddr_in *)(const void *)sa)->sin_addr.s_addr);
		return a >> 24 != 127 && a >> 16 != 0xa9fe;
	}
	const struct in6_addr *a = &((const struct sockaddr_in6 *)(const void *)sa)->sin6_addr;
	return !IN6_IS_ADDR_LINKLOCAL(a) && !IN6_IS_ADDR_LOOPBACK(a);
}

// Loopback and the interfaces with a usable address; Darwin's idle ones (awdl0, anpi0, ...) would only confuse.
void lx_netlist(struct lx_netlist *out) {
	struct ifaddrs *l = NULL;
	if (getifaddrs(&l)) l = NULL;
	out->n = out->na = 0;
	int have_lo = 0;
	for (const struct ifaddrs *i = l; i && out->n < LX_NETIF_MAX; i = i->ifa_next) {
		if (!i->ifa_addr || i->ifa_addr->sa_family != AF_LINK || !(i->ifa_flags & IFF_UP)) continue;
		const struct sockaddr_dl *dl = (const void *)i->ifa_addr;
		struct lx_netif f = {.idx = dl->sdl_index, .hw = 65534, .mtu = 1500};  // ARPHRD_NONE
		int lo = !!(i->ifa_flags & IFF_LOOPBACK), usable = lo;
		strlcpy(f.name, lo ? "lo" : i->ifa_name, sizeof f.name);
		if (i->ifa_data) {
			const struct if_data *d = i->ifa_data;
			f.mtu = d->ifi_mtu;
			f.rx_bytes = d->ifi_ibytes, f.rx_packets = d->ifi_ipackets, f.rx_errs = d->ifi_ierrors;
			f.rx_drop = d->ifi_iqdrops, f.rx_mcast = d->ifi_imcasts, f.tx_bytes = d->ifi_obytes;
			f.tx_packets = d->ifi_opackets, f.tx_errs = d->ifi_oerrors, f.tx_colls = d->ifi_collisions;
		}
		if (lo) f.hw = 772;
		else if (dl->sdl_alen == 6) { f.hw = 1; memcpy(f.mac, LLADDR(dl), 6); }
		f.flags = (i->ifa_flags & 0x5b) | (i->ifa_flags & IFF_MULTICAST ? 0x1000 : 0) |  // UP BROADCAST LOOPBACK P2P RUNNING
		          (i->ifa_flags & IFF_RUNNING ? 0x10000 : 0);                            // LOWER_UP
		for (const struct ifaddrs *a = l; a; a = a->ifa_next) {
			if (!a->ifa_addr || strcmp(a->ifa_name, i->ifa_name)) continue;
			int fam = a->ifa_addr->sa_family;
			if (fam != AF_INET && fam != AF_INET6) continue;
			if (is_global(a->ifa_addr)) usable = 1, *(fam == AF_INET ? &f.v4 : &f.v6) = 1;
		}
		if (!usable) continue;
		have_lo |= lo;
		for (const struct ifaddrs *a = l; a && out->na < LX_IFADDR_MAX; a = a->ifa_next) {
			if (!a->ifa_addr || strcmp(a->ifa_name, i->ifa_name)) continue;
			int fam = a->ifa_addr->sa_family, v6 = fam == AF_INET6;
			if (fam != AF_INET && !v6) continue;
			struct lx_ifaddr *g = &out->a[out->na++];
			*g = (struct lx_ifaddr){.ifc = out->n, .fam = v6 ? 10 : 2};
			sa_addr(a->ifa_addr, v6, g->addr);
			uint8_t m[16];
			sa_addr(a->ifa_netmask, v6, m);
			for (int k = 0; k < 16; k++) g->plen += (uint8_t)__builtin_popcount(m[k]);
			if (v6 && g->addr[0] == 0xfe && (g->addr[1] & 0xc0) == 0x80) g->addr[2] = g->addr[3] = 0;  // scope id
			memcpy(g->peer, g->addr, 16);
			if ((a->ifa_flags & IFF_POINTOPOINT) && a->ifa_dstaddr) sa_addr(a->ifa_dstaddr, v6, g->peer);
			if (!v6 && (a->ifa_flags & IFF_BROADCAST) && a->ifa_broadaddr) {
				uint8_t b[16];
				sa_addr(a->ifa_broadaddr, 0, b);
				memcpy(g->brd, b, 4);
				g->has_brd = 1;
			}
		}
		out->f[out->n++] = f;
	}
	if (l) freeifaddrs(l);
	if (!have_lo && out->n < LX_NETIF_MAX)  // every Linux has one
		out->f[out->n++] = (struct lx_netif){.name = "lo", .idx = 1, .flags = 0x10049, .mtu = 65536, .hw = 772};
}

// ---- default routes ----
// Darwin's routing socket message header (net/route.h is not in the iOS SDK)
struct rtmsg_hdr { uint16_t len; uint8_t version, type; uint16_t index; int32_t flags, addrs, pid, seq, err, use;
                   uint32_t inits, metrics[14]; };
_Static_assert(sizeof(struct rtmsg_hdr) == 92, "rt_msghdr");

// The host's default gateway of one family, from its routing table. An unscoped route wins over the per-interface
// ones. [VERIFY] on iOS: the sandbox may refuse the sysctl; routes have no gateway then.
static void gateway(const struct lx_netlist *l, int v6, struct lx_route *out) {
	int mib[6] = {CTL_NET, PF_ROUTE, 0, v6 ? AF_INET6 : AF_INET, 2 /* NET_RT_FLAGS */, 2 /* RTF_GATEWAY */};
	size_t n = 0;
	if (sysctl(mib, 6, NULL, &n, NULL, 0) || !n || n > 1 << 20) return;
	uint8_t *b = malloc(n += 4096);  // the table may grow in between
	if (!b || sysctl(mib, 6, b, &n, NULL, 0)) { free(b); return; }
	size_t off = v6 ? offsetof(struct sockaddr_in6, sin6_addr) : offsetof(struct sockaddr_in, sin_addr), al = v6 ? 16 : 4;
	for (size_t at = 0; at + sizeof(struct rtmsg_hdr) <= n;) {
		struct rtmsg_hdr h;
		memcpy(&h, b + at, sizeof h);
		if (h.len < sizeof h || h.len > n - at) break;
		const uint8_t *p = b + at + sizeof h, *end = b + at + h.len;
		at += h.len;
		uint8_t dst[16] = {1}, gw[16] = {0}, mask = 0;
		int has_gw = 0;
		for (int i = 0; i < 8 && p < end; i++) {  // RTAX_DST, GATEWAY, NETMASK, ...
			if (!(h.addrs >> i & 1)) continue;
			size_t len = p[0], step = len ? (len + 3) & ~(size_t)3 : 4;
			if (len > (size_t)(end - p)) break;
			if (i == 0 && len >= off + al) memcpy(dst, p + off, al);
			if (i == 1 && len >= off + al && p[1] == mib[3]) memcpy(gw, p + off, al), has_gw = 1;
			if (i == 2) for (size_t k = off; k < len && k < off + al; k++) mask |= p[k];
			p += step;
		}
		int zero = !mask;
		for (size_t k = 0; k < al; k++) zero &= !dst[k];
		if (!(h.flags & 1) || !has_gw || !zero) continue;  // RTF_UP
		int k = 0;
		while (k < l->n && !(l->f[k].idx == h.index && (v6 ? l->f[k].v6 : l->f[k].v4))) k++;
		if (k == l->n || (out->has_gw && h.flags & 0x1000000)) continue;  // RTF_IFSCOPE
		if (v6 && gw[0] == 0xfe && (gw[1] & 0xc0) == 0x80) gw[2] = gw[3] = 0;  // scope id
		*out = (struct lx_route){.up = 1, .oif = h.index, .has_gw = 1};
		memcpy(out->gw, gw, al);
		if (!(h.flags & 0x1000000)) break;
	}
	free(b);
}

// One default route per family that has an interface with a usable address (the first, unless the host's gateway
// says another one): without one GNetworkMonitor calls the system offline.
void lx_default_routes(const struct lx_netlist *l, struct lx_route out[2]) {
	for (int v6 = 0; v6 < 2; v6++) {
		memset(&out[v6], 0, sizeof out[v6]);
		for (int i = l->n - 1; i >= 0; i--)
			if (v6 ? l->f[i].v6 : l->f[i].v4) out[v6].up = 1, out[v6].oif = l->f[i].idx;
		if (out[v6].up) gateway(l, v6, &out[v6]);
	}
}

// ---- /proc/net ----
static void net_dev(const struct lx_netlist *l, FILE *f) {
	fputs("Inter-|   Receive                                                |  Transmit\n"
	      " face |bytes    packets errs drop fifo frame compressed multicast|bytes    packets errs drop fifo colls"
	      " carrier compressed\n", f);
	for (int i = 0; i < l->n; i++) {
		const struct lx_netif *n = &l->f[i];
		fprintf(f, "%6s: %7u %7u %4u %4u    0     0          0 %9u %8u %7u %4u    0    0 %5u       0          0\n",
		        n->name, n->rx_bytes, n->rx_packets, n->rx_errs, n->rx_drop, n->rx_mcast, n->tx_bytes, n->tx_packets,
		        n->tx_errs, n->tx_colls);
	}
}

// One line of /proc/net/route. Addresses are the network-order words as this (little-endian) machine reads them.
static void route_line(FILE *f, const char *name, const uint8_t *dst, const uint8_t *gw, int plen) {
	uint32_t d = 0, g = 0, m = htonl(plen ? ~0u << (32 - plen) : 0);
	if (dst) memcpy(&d, dst, 4);
	if (gw) memcpy(&g, gw, 4);
	fprintf(f, "%s\t%08X\t%08X\t%04X\t0\t0\t0\t%08X\t0\t0\t0\n", name, d & m, g, gw ? 3 : 1, m);  // RTF_UP, RTF_GATEWAY
}

// The default route and each interface's subnets (loopback's are not in Linux's main table)
static void net_route(const struct lx_netlist *l, FILE *f) {
	fputs("Iface\tDestination\tGateway \tFlags\tRefCnt\tUse\tMetric\tMask\t\tMTU\tWindow\tIRTT\n", f);
	struct lx_route r[2];
	lx_default_routes(l, r);
	for (int i = 0; i < l->n && r[0].up; i++)
		if (l->f[i].idx == r[0].oif) route_line(f, l->f[i].name, NULL, r[0].has_gw ? r[0].gw : NULL, 0);
	for (int i = 0; i < l->na; i++) {
		const struct lx_ifaddr *a = &l->a[i];
		const struct lx_netif *n = &l->f[a->ifc];
		if (a->fam != 2 || n->hw == 772) continue;
		if (n->flags & 0x10) route_line(f, n->name, a->peer, NULL, 32);  // IFF_POINTOPOINT
		else route_line(f, n->name, a->addr, NULL, a->plen);
	}
}

static void if_inet6(const struct lx_netlist *l, FILE *f) {
	for (int i = 0; i < l->na; i++) {
		const struct lx_ifaddr *a = &l->a[i];
		if (a->fam != 10) continue;
		const struct lx_netif *n = &l->f[a->ifc];
		int ll = a->addr[0] == 0xfe && (a->addr[1] & 0xc0) == 0x80;
		for (int k = 0; k < 16; k++) fprintf(f, "%02x", a->addr[k]);
		fprintf(f, " %02x %02x %02x 80 %8s\n", n->idx, a->plen, n->hw == 772 ? 0x10 : ll ? 0x20 : 0, n->name);
	}
}

int lx_proc_net(const char *name, FILE *f) {
	static const struct { const char *name; void (*gen)(const struct lx_netlist *, FILE *); } t[] = {
	    {"dev", net_dev}, {"route", net_route}, {"if_inet6", if_inet6}};
	for (int i = 0; i < 3; i++) {
		if (strcmp(name, t[i].name)) continue;
		if (!f) return 1;
		struct lx_netlist l;
		lx_netlist(&l);
		t[i].gen(&l, f);
		return 1;
	}
	return 0;
}

// ---- SIOCGIF* (Linux numbers and layouts) ----
struct l_ifreq {
	char name[16];
	union { struct { uint16_t fam; uint8_t data[14]; } sa; int32_t i; int16_t flags; uint8_t size[24]; } u;
};
struct l_ifconf { int32_t len, pad; struct l_ifreq *req; };
_Static_assert(sizeof(struct l_ifreq) == 40 && sizeof(struct l_ifconf) == 16, "linux ifreq");

static void put_in(struct l_ifreq *q, const uint8_t a[4]) {  // a Linux sockaddr_in
	memset(&q->u, 0, sizeof q->u);
	q->u.sa.fam = 2;
	memcpy(q->u.sa.data + 2, a, 4);
}

static long if_conf(struct l_ifconf *c) {  // one entry per IPv4 address
	struct lx_netlist l;
	lx_netlist(&l);
	if (c->req && c->len < 0) return -22;
	int n = 0;
	for (int i = 0; i < l.na; i++) {
		if (l.a[i].fam != 2) continue;
		if (c->req) {
			if ((size_t)c->len < (n + 1) * sizeof *c->req) break;
			struct l_ifreq q = {0};
			memcpy(q.name, l.f[l.a[i].ifc].name, sizeof q.name);
			put_in(&q, l.a[i].addr);
			c->req[n] = q;
		}
		n++;
	}
	c->len = n * (int)sizeof *c->req;
	return 0;
}

long lx_if_ioctl(int h, unsigned long req, void *arg) {
	struct stat st;
	if (fstat(h, &st) || !S_ISSOCK(st.st_mode)) return -25;
	switch (req) {
	case 0x890b: case 0x890c:                                                   // SIOCADDRT DELRT
	case 0x8914: case 0x8916: case 0x8918: case 0x891a: case 0x891c: case 0x891e:  // SIFFLAGS ADDR DSTADDR BRDADDR NETMASK METRIC
	case 0x8922: case 0x8923: case 0x8924: case 0x8936: case 0x8937: case 0x8943: {  // SIFMTU NAME HWADDR DIFADDR HWBROADCAST TXQLEN
		struct l_ifreq q;
		return lx_copy(&q, arg, sizeof q) ? -14 : -1;  // EPERM
	}
	case 0x8905: {  // SIOCATMARK
		int v, ty = 0;
		socklen_t l = sizeof ty;
		if (getsockopt(h, SOL_SOCKET, SO_TYPE, &ty, &l) || ty != SOCK_STREAM) return -25;
		if (ioctl(h, SIOCATMARK, &v)) return lx_err(errno);
		return lx_copy(arg, &v, sizeof v);
	}
	case 0x8912: return if_conf(arg);
	case 0x8910: case 0x8913: case 0x8915: case 0x8917: case 0x8919: case 0x891b: case 0x8921: case 0x8927:
	case 0x8933: case 0x8942: break;
	default: return -25;
	}
	struct l_ifreq *q = arg;
	struct lx_netlist l;
	lx_netlist(&l);
	int k = 0;
	if (req == 0x8910) {  // SIOCGIFNAME: by index
		while (k < l.n && l.f[k].idx != (uint32_t)q->u.i) k++;
		if (k == l.n) return -19;  // ENODEV
		memcpy(q->name, l.f[k].name, sizeof q->name);
		return 0;
	}
	while (k < l.n && strncmp(q->name, l.f[k].name, sizeof q->name)) k++;
	if (k == l.n) return -19;
	const struct lx_netif *f = &l.f[k];
	switch (req) {
	case 0x8913: q->u.flags = (int16_t)f->flags; return 0;  // SIOCGIFFLAGS
	case 0x8921: q->u.i = (int32_t)f->mtu; return 0;        // SIOCGIFMTU
	case 0x8933: q->u.i = (int32_t)f->idx; return 0;        // SIOCGIFINDEX
	case 0x8942: q->u.i = LX_TXQLEN; return 0;              // SIOCGIFTXQLEN
	case 0x8927:                                            // SIOCGIFHWADDR
		memset(&q->u, 0, sizeof q->u);
		q->u.sa.fam = (uint16_t)f->hw;
		memcpy(q->u.sa.data, f->mac, 6);
		return 0;
	}
	for (int i = 0; i < l.na; i++) {  // the interface's first IPv4 address
		const struct lx_ifaddr *a = &l.a[i];
		if (a->ifc != k || a->fam != 2) continue;
		if (req == 0x891b) {  // SIOCGIFNETMASK
			uint32_t m = htonl(a->plen ? ~0u << (32 - a->plen) : 0);
			put_in(q, (const uint8_t *)&m);
		} else put_in(q, req == 0x8915 ? a->addr : req == 0x8917 ? a->peer : a->brd);
		return 0;
	}
	return -99;  // EADDRNOTAVAIL
}

// ---- /sys/class/net ----
static int rm(const char *p, const struct stat *st, int type, struct FTW *f) {
	(void)st, (void)type, (void)f;
	if (remove(p)) LOG("[lxk] sysfs %s: %s", p, strerror(errno));
	return 0;
}

static void sysfs_put_if(const struct lx_netif *f) {
	char p[128], d[96], t[96], v[64];
	snprintf(d, sizeof d, "/sys/devices/virtual/net/%s", f->name);
#define F(name, ...) do { snprintf(p, sizeof p, "%s/" name, d); snprintf(v, sizeof v, __VA_ARGS__); lx_sysfs_put(p, v); } while (0)
	const uint8_t *m = f->mac;
	if (f->hw == 65534) { F("address", "\n"); F("broadcast", "\n"); F("addr_len", "0\n"); }
	else {
		F("address", "%02x:%02x:%02x:%02x:%02x:%02x\n", m[0], m[1], m[2], m[3], m[4], m[5]);
		F("broadcast", "%s\n", f->hw == 1 ? "ff:ff:ff:ff:ff:ff" : "00:00:00:00:00:00");
		F("addr_len", "6\n");
	}
	F("mtu", "%u\n", f->mtu);
	F("type", "%d\n", f->hw);
	F("flags", "0x%x\n", f->flags & ~0x10040u);  // Linux keeps RUNNING and LOWER_UP out of this file
	F("ifindex", "%u\n", f->idx);
	F("iflink", "%u\n", f->idx);
	F("tx_queue_len", "%d\n", LX_TXQLEN);
	F("operstate", "%s\n", f->hw == 772 ? "unknown" : "up");
	F("carrier", "%d\n", !!(f->flags & 0x10000));
	F("uevent", "INTERFACE=%s\nIFINDEX=%u\n", f->name, f->idx);
#undef F
	snprintf(p, sizeof p, "%s/subsystem", d);
	lx_sysfs_link(p, "../../../../class/net");
	snprintf(p, sizeof p, "/sys/class/net/%s", f->name);
	snprintf(t, sizeof t, "../../devices/virtual/net/%s", f->name);
	lx_sysfs_link(p, t);
}

static const char *sys_root;
static void sysfs_drop(const char *sub) {
	char p[1300];
	snprintf(p, sizeof p, "%s%s", sys_root, sub);
	struct stat st;
	if (!lstat(p, &st)) nftw(p, rm, 8, FTW_PHYS | FTW_DEPTH);
}

// ---- changes ----
// The server watches the host: woken by configd's notification ([VERIFY] delivered to a sandboxed iOS app), and
// every 5 s in case it is not. A change rewrites /sys/class/net and becomes rtnetlink events (netlink.c).
static struct { struct lx_netlist l; struct lx_route r[2]; } seen;
static pthread_mutex_t seen_lock = PTHREAD_MUTEX_INITIALIZER;  // over seen and /sys/class/net

static void check(void) {
	static struct lx_netlist now;  // the watcher's
	struct lx_route r[2];
	lx_netlist(&now);
	lx_default_routes(&now, r);
	pthread_mutex_lock(&seen_lock);
	lx_nl_changes(&seen.l, &now, seen.r, r);
	for (int pass = 0; pass < 2; pass++) {  // gone ones leave, new and changed ones are written
		const struct lx_netlist *a = pass ? &now : &seen.l, *b = pass ? &seen.l : &now;
		for (int i = 0; i < a->n; i++) {
			const struct lx_netif *f = &a->f[i];
			int k = 0;
			while (k < b->n && strcmp(b->f[k].name, f->name)) k++;
			const struct lx_netif *g = k < b->n ? &b->f[k] : NULL;
			if (pass) {
				if (!g || g->idx != f->idx || g->flags != f->flags || g->mtu != f->mtu || memcmp(g->mac, f->mac, 6)) sysfs_put_if(f);
			} else if (!g) {
				char p[96];
				snprintf(p, sizeof p, "/sys/class/net/%s", f->name);
				sysfs_drop(p);
				snprintf(p, sizeof p, "/sys/devices/virtual/net/%s", f->name);
				sysfs_drop(p);
			}
		}
	}
	seen.l = now;
	memcpy(seen.r, r, sizeof r);
	pthread_mutex_unlock(&seen_lock);
}

static void *watch(void *arg) {
	(void)arg;
	int fd = -1, token;
	if (notify_register_file_descriptor("com.apple.system.config.network_change", &fd, 0, &token) != NOTIFY_STATUS_OK) fd = -1;
	for (;;) {
		struct pollfd p = {.fd = fd, .events = POLLIN};
		if (poll(&p, fd >= 0, 5000) > 0) {
			int t;
			(void)!read(fd, &t, sizeof t);
			usleep(200000);  // addresses and routes follow the link
		}
		check();
	}
	return NULL;
}

void lx_sysfs_net_init(const char *root) {
	pthread_mutex_lock(&seen_lock);
	static int watching;
	free((char *)sys_root);
	sys_root = strdup(root);
	sysfs_drop("/sys/class/net");  // an earlier run's
	sysfs_drop("/sys/devices/virtual/net");
	lx_netlist(&seen.l);
	lx_default_routes(&seen.l, seen.r);
	for (int i = 0; i < seen.l.n; i++) sysfs_put_if(&seen.l.f[i]);
	if (!watching) {
		pthread_t th;
		pthread_attr_t at;
		pthread_attr_init(&at);
		pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
		watching = !pthread_create(&th, &at, watch, NULL);
		pthread_attr_destroy(&at);
	}
	pthread_mutex_unlock(&seen_lock);
}

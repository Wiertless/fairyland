// The host's network interfaces as Linux would show them, one enumeration for netlink dumps (netlink.c), the
// SIOCGIF* ioctls and /sys/class/net, so the three agree. Nothing can be configured.
#include "lxk.h"
#include <errno.h>
#include <ftw.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <netinet/in.h>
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
		if (i->ifa_data) f.mtu = ((const struct if_data *)i->ifa_data)->ifi_mtu;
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
	case 0x8922: case 0x8923: case 0x8924: case 0x8936: case 0x8937: case 0x8943:  // SIFMTU NAME HWADDR DIFADDR HWBROADCAST TXQLEN
		return -1;  // EPERM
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

// shortcut: written once at start (netlink and the ioctls are live): an interface that comes up later is missing
// here until the next start; rewrite on open once there are change events
void lx_sysfs_net_init(const char *root) {
	char p[1300];
	const char *const old[] = {"/sys/class/net", "/sys/devices/virtual/net"};  // an earlier run's
	for (int i = 0; i < 2; i++) {
		snprintf(p, sizeof p, "%s%s", root, old[i]);
		nftw(p, rm, 8, FTW_PHYS | FTW_DEPTH);
	}
	struct lx_netlist l;
	lx_netlist(&l);
	for (int i = 0; i < l.n; i++) {
		const struct lx_netif *f = &l.f[i];
		char d[96], t[96], v[64];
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
}

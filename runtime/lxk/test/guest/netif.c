// Interfaces seen three ways must agree: SIOCGIF* ioctls, single-object rtnetlink gets and /sys/class/net. Also
// errors for unknown interfaces and changes, and `ip route get` to loopback. LXTEST_LINUX=1 on a real kernel.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <net/if.h>
#include <net/if_arp.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { printf("netif: FAIL %s (line %d, errno %d)\n", #c, __LINE__, errno); exit(1); } } while (0)
struct nlh { uint32_t len; uint16_t type, flags; uint32_t seq, pid; };
static union { struct nlh h; uint8_t b[8192]; } rep;
static int nl;

// One get request with one attribute; -> 0 with the reply in rep, or the negative error.
static int get(int type, const void *body, size_t bl, int at, const void *v, size_t vl) {
	static uint32_t seq;
	uint8_t q[128] = {0};
	struct nlh h = {(uint32_t)(16 + bl), (uint16_t)type, 1, ++seq, 0};  // NLM_F_REQUEST
	memcpy(q + 16, body, bl);
	if (v) {
		uint16_t a[2] = {(uint16_t)(4 + vl), (uint16_t)at};
		memcpy(q + h.len, a, 4);
		memcpy(q + h.len + 4, v, vl);
		h.len += (4 + vl + 3) & ~3u;
	}
	memcpy(q, &h, 16);
	CHECK(send(nl, q, h.len, 0) == (ssize_t)h.len);
	ssize_t n = recv(nl, &rep, sizeof rep, 0);
	CHECK(n >= 20 && rep.h.seq == seq && rep.h.len <= (size_t)n);
	if (rep.h.type != 2) return 0;
	int32_t e;
	memcpy(&e, rep.b + 16, 4);
	return e;
}

static const uint8_t *attr(size_t body, int type) {
	for (size_t o = 16 + body; o + 4 <= rep.h.len;) {
		uint16_t a[2];
		memcpy(a, rep.b + o, 4);
		CHECK(a[0] >= 4);
		if (a[1] == type) return rep.b + o + 4;
		o += (a[0] + 3) & ~3u;
	}
	return NULL;
}
static uint32_t u32(const uint8_t *p) { uint32_t v; CHECK(p); memcpy(&v, p, 4); return v; }

static long sys_num(const char *name, const char *file) {
	char p[128], v[64];
	snprintf(p, sizeof p, "/sys/class/net/%s/%s", name, file);
	FILE *f = fopen(p, "r");
	CHECK(f && fgets(v, sizeof v, f));
	fclose(f);
	return strtol(v, NULL, 0);
}

int main(void) {
	nl = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, 0);
	CHECK(nl >= 0);
	int in = socket(AF_INET, SOCK_DGRAM, 0), un = socket(AF_UNIX, SOCK_DGRAM, 0);
	CHECK(in >= 0 && un >= 0);

	struct ifconf c = {0};
	CHECK(!ioctl(in, SIOCGIFCONF, &c) && c.ifc_len >= (int)sizeof(struct ifreq) && !(c.ifc_len % sizeof(struct ifreq)));
	int need = c.ifc_len;
	c.ifc_buf = malloc((size_t)need);
	CHECK(!ioctl(in, SIOCGIFCONF, &c) && c.ifc_len == need);
	int lo = 0;
	for (size_t i = 0; i < c.ifc_len / sizeof(struct ifreq); i++) {
		struct ifreq *r = &c.ifc_req[i];
		CHECK(r->ifr_addr.sa_family == AF_INET && if_nametoindex(r->ifr_name));
		lo |= !strcmp(r->ifr_name, "lo");
	}
	CHECK(lo);
	free(c.ifc_buf);

	struct ifreq r = {0};
	strcpy(r.ifr_name, "lo");
	CHECK(!ioctl(in, SIOCGIFADDR, &r) && ((struct sockaddr_in *)&r.ifr_addr)->sin_addr.s_addr == htonl(INADDR_LOOPBACK));
	CHECK(!ioctl(in, SIOCGIFNETMASK, &r) && ((struct sockaddr_in *)&r.ifr_addr)->sin_addr.s_addr == htonl(0xff000000));
	CHECK(!ioctl(in, SIOCGIFBRDADDR, &r) && !((struct sockaddr_in *)&r.ifr_addr)->sin_addr.s_addr);
	CHECK(!ioctl(in, SIOCGIFDSTADDR, &r) && r.ifr_addr.sa_family == AF_INET);
	CHECK(!ioctl(un, SIOCGIFHWADDR, &r) && r.ifr_hwaddr.sa_family == ARPHRD_LOOPBACK);
	CHECK(!ioctl(un, SIOCGIFTXQLEN, &r) && r.ifr_qlen >= 0);
	CHECK(!ioctl(un, SIOCGIFFLAGS, &r) && (r.ifr_flags & (IFF_UP | IFF_LOOPBACK)) == (IFF_UP | IFF_LOOPBACK));
	// a change: refused (root on a real kernel may set the flags it has)
	int rc = ioctl(in, SIOCSIFFLAGS, &r);
	CHECK((rc == -1 && errno == EPERM) || (!rc && getenv("LXTEST_LINUX")));

	strcpy(r.ifr_name, "nosuch0");
	CHECK(ioctl(in, SIOCGIFINDEX, &r) == -1 && errno == ENODEV);
	r.ifr_ifindex = 0x7ffffff;
	CHECK(ioctl(un, SIOCGIFNAME, &r) == -1 && errno == ENODEV);

	struct if_nameindex *ni = if_nameindex();
	CHECK(ni && ni[0].if_index);
	for (int i = 0; ni[i].if_index; i++) {
		const char *name = ni[i].if_name;
		unsigned idx = ni[i].if_index;
		char buf[IF_NAMESIZE];
		CHECK(if_nametoindex(name) == idx && if_indextoname(idx, buf) && !strcmp(buf, name));
		struct ifreq q = {0};
		strncpy(q.ifr_name, name, IFNAMSIZ - 1);
		CHECK(!ioctl(un, SIOCGIFFLAGS, &q));
		unsigned flags = (uint16_t)q.ifr_flags;
		CHECK(!ioctl(un, SIOCGIFMTU, &q));
		int mtu = q.ifr_mtu;

		struct { uint8_t fam, pad; uint16_t type; int32_t idx; uint32_t flags, change; } m = {0};
		m.idx = (int)idx;
		CHECK(!get(18, &m, sizeof m, 0, NULL, 0) && rep.h.type == 16);  // RTM_GETLINK by index
		CHECK(u32(rep.b + 20) == idx && (u32(rep.b + 24) & 0xffff) == flags && u32(attr(16, 4)) == (uint32_t)mtu);
		CHECK(!strcmp((const char *)attr(16, 3), name));
		m.idx = 0;
		CHECK(!get(18, &m, sizeof m, 3, name, strlen(name) + 1) && u32(rep.b + 20) == idx);  // by name

		CHECK(sys_num(name, "ifindex") == (long)idx && sys_num(name, "mtu") == mtu);
		CHECK((sys_num(name, "flags") & ~0x340) == (long)(flags & ~0x340u));  // RUNNING, PROMISC, ALLMULTI differ
		sys_num(name, "type");
	}
	if_freenameindex(ni);

	struct { uint8_t fam, pad; uint16_t type; int32_t idx; uint32_t flags, change; } m = {0};
	CHECK(get(18, &m, sizeof m, 3, "nosuch0", 8) == -ENODEV);
	m.idx = 0x7ffffff;
	CHECK(get(18, &m, sizeof m, 0, NULL, 0) == -ENODEV);

	struct { uint8_t fam, dst, src, tos, table, proto, scope, type; uint32_t flags; } rt = {.fam = AF_INET, .dst = 32};
	uint32_t a = htonl(INADDR_LOOPBACK);
	CHECK(!get(26, &rt, sizeof rt, 1, &a, 4) && rep.h.type == 24);  // RTM_GETROUTE: `ip route get 127.0.0.1`
	CHECK(rep.b[23] == 2 && u32(attr(12, 4)) == if_nametoindex("lo") && u32(attr(12, 7)) == a);  // RTN_LOCAL
	a = inet_addr("192.0.2.1");  // may be unreachable without a network
	int e = get(26, &rt, sizeof rt, 1, &a, 4);
	CHECK(e == -ENETUNREACH || e == -EHOSTUNREACH || (!e && u32(attr(12, 1)) == a && u32(attr(12, 4))));
	puts("netif ok");
	return 0;
}

// Capability sets (capabilities(7)): what root has, giving some up, keeping one over a change of user as daemons do,
// what an exec makes of them. (root; natively in `unshare -r --map-users=0,0,1` or a container)
#define _GNU_SOURCE
#include <errno.h>
#include <grp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;
#define CHECK(x) do { errno = 0; if (!(x)) { fails++; printf("%d not: %s (errno %d)\n", __LINE__, #x, errno); } } while (0)
struct caps { uint32_t d[2][3]; };  // {effective, permitted, inheritable} x 2
static struct { uint32_t version; int pid; } hd = {0x20080522, 0};
static uint64_t get(int which) {
	struct caps c;
	CHECK(!syscall(SYS_capget, &hd, &c));
	return c.d[0][which] | (uint64_t)c.d[1][which] << 32;
}
static long put(uint64_t e, uint64_t p, uint64_t i) {
	struct caps c = {{{(uint32_t)e, (uint32_t)p, (uint32_t)i}, {(uint32_t)(e >> 32), (uint32_t)(p >> 32), (uint32_t)(i >> 32)}}};
	return syscall(SYS_capset, &hd, &c);
}
#define EPERM_(x) CHECK((x) == -1 && errno == EPERM)
enum { NET_BIND = 1 << 10, SETUID = 1 << 7, NET_RAW = 1 << 13 };

static int child(void (*fn)(void)) {
	int ws = 0;
	fflush(stdout);
	if (!fork()) { fails = 0; fn(); fflush(stdout); _exit(fails != 0); }
	wait(&ws);
	return ws;
}

static void daemon_(void) {  // chrony, avahi, rtkit: one capability kept, the user changed
	CHECK(!prctl(PR_SET_KEEPCAPS, 1) && prctl(PR_GET_KEEPCAPS) == 1);
	CHECK(!setresuid(1, 1, 1));
	CHECK(get(0) == 0 && get(1) & NET_BIND);  // permitted stays, effective goes
	CHECK(!put(NET_BIND, NET_BIND, 0) && get(0) == NET_BIND && get(1) == NET_BIND);
	EPERM_(put(NET_BIND | NET_RAW, NET_BIND | NET_RAW, 0));
	EPERM_(setuid(0));
}
static void plain(void) {  // without that, nothing stays
	CHECK(!setresuid(1, 1, 1) && !get(0) && !get(1));
	EPERM_(put(NET_BIND, NET_BIND, 0));
	CHECK(!put(0, 0, 0));
}
static void back(void) {  // effective ids to and fro
	CHECK(!seteuid(1) && !get(0) && get(1) & SETUID);
	CHECK(!seteuid(0) && get(0) == get(1) && get(0) & SETUID);
	CHECK(!put(get(0) & ~(uint64_t)SETUID, get(1), 0));
	EPERM_(setresuid(5, 5, 5));  // root without CAP_SETUID
}
static void image(void) {  // an exec gives root all of them again
	CHECK(!put(NET_BIND, NET_BIND, 0));
	execl("/proc/self/exe", "keepcaps", "full", (char *)NULL);
	fails++;
}

int main(int argc, char **argv) {
	if (argc > 1) return !(get(0) & NET_RAW && get(0) & SETUID);
	CHECK(!prctl(PR_SET_KEEPCAPS, 1) && !prctl(PR_SET_KEEPCAPS, 0) && !prctl(PR_GET_KEEPCAPS));
	CHECK(prctl(PR_SET_KEEPCAPS, 2) == -1 && errno == EINVAL);
	if (geteuid()) { puts(fails ? "keepcaps FAILED" : "keepcaps ok"); return fails; }
	CHECK(get(0) & NET_BIND && get(0) & SETUID && get(0) == get(1));
	CHECK(!child(daemon_)); CHECK(!child(plain)); CHECK(!child(back)); CHECK(!child(image));
	hd.version = 1;
	struct caps c;
	CHECK(syscall(SYS_capget, &hd, &c) == -1 && errno == EINVAL && hd.version == 0x20080522);
	hd.pid = 1 << 21;
	CHECK(syscall(SYS_capget, &hd, &c) == -1 && errno == ESRCH);
	hd.pid = 0;
	// ambient ones survive the exec of a plain program
	CHECK(!put(get(0), get(1), NET_BIND) && !prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_RAISE, 10, 0, 0));
	CHECK(prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_IS_SET, 10, 0, 0) == 1);
	EPERM_(prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_RAISE, 13, 0, 0));
	char l[200], *want = "CapAmb:\t0000000000000400\n";
	int seen = 0;
	FILE *f = fopen("/proc/self/status", "r");
	while (f && fgets(l, sizeof l, f)) seen |= !strcmp(l, want);
	CHECK(seen);
	puts(fails ? "keepcaps FAILED" : "keepcaps ok");
	return fails != 0;
}

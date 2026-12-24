// /dev/input/eventN: emulated evdev devices fed by the host UI (lxk_input_event, kernel server side).
//   event0  keyboard   EV_KEY (KEY_ESC..KEY_MICMUTE)
//   event1  pointer    absolute EV_ABS (X, Y: 0..32767 over the display, like QEMU's usb-tablet, so the guest
//                      cursor follows the host pointer) + EV_REL (WHEEL, HWHEEL) + BTN_LEFT/RIGHT/MIDDLE
//   event2  touchscreen multitouch protocol B (ABS_MT_SLOT 0..9, TRACKING_ID, POSITION_X/Y over 0..32767) +
//                      BTN_TOUCH, INPUT_PROP_DIRECT (libudev-zero / libinput: a touchscreen)
// Opening one asks the server for a datagram socket subscribed to that device (one struct input_event per
// datagram); EVIOCG* ioctls are answered from the static descriptions here; sysfs entries (capabilities, uevent)
// let libudev-zero / libinput classify the devices.
#include "lxk.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define NDEV 3
#define NSUB 8
#define BITS(n) (((n) + 63) / 64)
enum { EV_SYN = 0, EV_KEY = 1, EV_REL = 2, EV_ABS = 3, EV_MSC = 4 };
enum { ABS_MT_SLOT = 0x2f, ABS_MT_POSITION_X = 0x35, ABS_MT_POSITION_Y = 0x36, ABS_MT_TRACKING_ID = 0x39, NSLOT = 10 };
#define ABS_MAX_VAL 32767

struct dev {
	const char *name;
	uint16_t product;
	uint64_t ev[1], key[BITS(0x300)], rel[1], abs[1], prop[1];
};
static struct dev devs[NDEV] = {{.name = "Fairyland Keyboard", .product = 1}, {.name = "Fairyland Pointer", .product = 2},
                                {.name = "Fairyland Touchscreen", .product = 3}};
static void set(uint64_t *b, int i) { b[i / 64] |= 1ull << (i % 64); }

static int inited;
static void init_devs(void) {  // idempotent, before any use (constant data)
	if (inited) return;
	struct dev *k = &devs[0], *p = &devs[1], *t = &devs[2];
	set(k->ev, EV_SYN); set(k->ev, EV_KEY);
	for (int i = 1; i <= 248; i++) set(k->key, i);  // KEY_ESC .. KEY_MICMUTE
	set(p->ev, EV_SYN); set(p->ev, EV_KEY); set(p->ev, EV_REL); set(p->ev, EV_ABS);
	for (int i = 0x110; i <= 0x112; i++) set(p->key, i);  // BTN_LEFT, RIGHT, MIDDLE
	set(p->rel, 6); set(p->rel, 8);                         // REL_HWHEEL, REL_WHEEL
	set(p->abs, 0); set(p->abs, 1);                         // ABS_X, ABS_Y
	set(t->ev, EV_SYN); set(t->ev, EV_KEY); set(t->ev, EV_ABS);
	set(t->key, 0x14a);                                     // BTN_TOUCH
	set(t->abs, 0); set(t->abs, 1); set(t->abs, ABS_MT_SLOT); set(t->abs, ABS_MT_POSITION_X); set(t->abs, ABS_MT_POSITION_Y);
	set(t->abs, ABS_MT_TRACKING_ID);
	set(t->prop, 1);                                        // INPUT_PROP_DIRECT
	inited = 1;
}

// ---- server: subscribers and the public feed ----
static int subs[NDEV][NSUB];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

long lx_input_local(int n, int *fd_out) {
	*fd_out = -1;
	if (n < 0 || n >= NDEV) return -2;
	int sv[2];
	if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv)) return lx_err(errno);
	fcntl(sv[1], F_SETFD, FD_CLOEXEC);
	fcntl(sv[1], F_SETFL, O_NONBLOCK);
	int big = 256 << 10;  // the default holds a few dozen events, less than a swipe while a compositor starts
	setsockopt(sv[1], SOL_SOCKET, SO_SNDBUF, &big, sizeof big);
	setsockopt(sv[0], SOL_SOCKET, SO_RCVBUF, &big, sizeof big);
	pthread_mutex_lock(&lock);
	int i = 0;
	while (i < NSUB && subs[n][i] > 0 && !lx_peer_gone(subs[n][i])) i++;
	if (i < NSUB && subs[n][i] > 0) close(subs[n][i]);  // its reader has closed it
	if (i == NSUB) { pthread_mutex_unlock(&lock); close(sv[0]); close(sv[1]); return -24; }
	subs[n][i] = sv[1];
	pthread_mutex_unlock(&lock);
	lx_dev_tag(sv[0], LX_DEV_INPUT + n);
	*fd_out = sv[0];
	return 0;
}

_Atomic int lx_screen_off;  // server: the guest has switched its screen off (kernel.c)

// Public (host UI, in the process running lxk_run): one evdev event for device n; a frame ends with
// EV_SYN/SYN_REPORT (type 0, code 0, value 0). Readers that are gone or full are dropped / skip the event
// (shortcut: without SYN_DROPPED).
void lxk_input_event(int n, int type, int code, int value) {
	if (n < 0 || n >= NDEV) return;
	if (n == 2 && lx_screen_off && type == EV_KEY && value) {
		// Tap to wake, as touchscreens that can do it report it. Compositors ignore touches while the screen is off
		// (phones have a power button), and an iPad has no other key.
		for (int down = 1; down >= 0; down--) lxk_input_event(0, EV_KEY, 143 /* KEY_WAKEUP */, down), lxk_input_event(0, 0, 0, 0);
	}
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);  // libinput sets EVIOCSCLOCKID CLOCK_MONOTONIC
	struct { int64_t sec, usec; uint16_t type, code; int32_t value; } ev = {
	    ts.tv_sec, ts.tv_nsec / 1000, (uint16_t)type, (uint16_t)code, value};
	pthread_mutex_lock(&lock);
	for (int i = 0; i < NSUB; i++) {
		if (subs[n][i] <= 0) continue;
		if (send(subs[n][i], &ev, sizeof ev, 0) < 0 && errno != EAGAIN && errno != ENOBUFS) {
			close(subs[n][i]);  // the reader closed its end
			subs[n][i] = 0;
		}
	}
	pthread_mutex_unlock(&lock);
}

// ---- guest side: ioctls ----
static long copy_bits(void *arg, size_t len, const uint64_t *b, size_t bytes) {
	size_t n = len < bytes ? len : bytes;
	memcpy(arg, b, n);
	if (len > n) memset((char *)arg + n, 0, len - n);
	return (long)n;
}

long lx_input_ioctl(int n, unsigned long req, void *arg) {
	init_devs();
	if (n < 0 || n >= NDEV) return -19;
	const struct dev *d = &devs[n];
	unsigned dir = (unsigned)(req >> 30), size = (unsigned)(req >> 16) & 0x3fff, type = (unsigned)(req >> 8) & 0xff,
	         nr = (unsigned)req & 0xff;
	if (type != 'E') return -25;
	static const uint64_t zero[BITS(0x300)];
	if (dir == 2 && nr >= 0x20 && nr < 0x40) {  // EVIOCGBIT(ev, len)
		switch (nr - 0x20) {
		case 0: return copy_bits(arg, size, d->ev, sizeof d->ev);
		case EV_KEY: return copy_bits(arg, size, d->key, sizeof d->key);
		case EV_REL: return copy_bits(arg, size, d->rel, sizeof d->rel);
		case EV_ABS: return copy_bits(arg, size, d->abs, sizeof d->abs);
		default: return copy_bits(arg, size, zero, sizeof zero);
		}
	}
	if (dir == 2 && nr >= 0x40 && nr < 0x80) {  // EVIOCGABS(axis): value, min, max, fuzz, flat, resolution
		int ax = (int)nr - 0x40;
		if (ax > 63 || !(d->abs[0] >> ax & 1)) return -22;
		int32_t a[6] = {0, 0, ABS_MAX_VAL, 0, 0, 0};
		if (ax == ABS_MT_SLOT) a[2] = NSLOT - 1;
		if (ax == ABS_MT_TRACKING_ID) a[2] = 65535;
		memcpy(arg, a, size < sizeof a ? size : sizeof a);
		return 0;
	}
	switch (nr) {
	case 0x01: *(int32_t *)arg = 0x010001; return 0;  // EVIOCGVERSION
	case 0x02: {                                       // EVIOCGID: bustype, vendor, product, version
		uint16_t id[4] = {0x06 /* BUS_VIRTUAL */, 0x1d6b, d->product, 1};
		memcpy(arg, id, sizeof id);
		return 0;
	}
	case 0x06: {  // EVIOCGNAME(len)
		size_t l = strlen(d->name) + 1;
		if (l > size) l = size;
		memcpy(arg, d->name, l);
		if (l) ((char *)arg)[l - 1] = 0;
		return (long)l;
	}
	case 0x07: case 0x08: return -2;  // EVIOCGPHYS, EVIOCGUNIQ: none
	case 0x09: return copy_bits(arg, size, d->prop, sizeof d->prop);  // EVIOCGPROP
	case 0x0a: {  // EVIOCGMTSLOTS(len) {u32 code; s32 values[]}: no finger down (libevdev syncs slots at open)
		if (size < 4) return -22;
		uint32_t code;
		memcpy(&code, arg, 4);
		if (!(d->abs[0] >> ABS_MT_SLOT & 1) || code < 0x30 || code > 0x3d) return -22;  // ABS_MT_FIRST..LAST
		int32_t v = code == ABS_MT_TRACKING_ID ? -1 : 0;
		for (unsigned o = 4; o + 4 <= size; o += 4) memcpy((char *)arg + o, &v, 4);
		return 0;
	}
	case 0x18: case 0x19: case 0x1a: case 0x1b:  // EVIOCGKEY, GLED, GSND, GSW: all zero
		return copy_bits(arg, size, zero, sizeof zero);
	case 0x03: { int32_t rep[2] = {250, 33}; memcpy(arg, rep, sizeof rep); return 0; }  // EVIOCGREP
	case 0x90: case 0xa0: case 0x91: return 0;  // EVIOCGRAB, EVIOCSCLOCKID (always monotonic), EVIOCREVOKE
	case 0x92: case 0x93: return 0;              // EVIOCGMASK / EVIOCSMASK: everything passes
	}
	return -22;
}

// ---- sysfs (root process, at startup): /sys/class/input/{inputN,eventN}, /sys/dev/char/13:(64+N) ----
static void caps(char *out, size_t cap, const uint64_t *b, int words) {  // kernel format: hex longs, high first
	int top = words - 1;
	while (top > 0 && !b[top]) top--;
	size_t o = 0;
	for (int i = top; i >= 0 && o < cap; i--)
		o += (size_t)snprintf(out + o, cap - o, i == top ? "%llx" : " %llx", (unsigned long long)b[i]);
	snprintf(out + (o < cap ? o : cap - 1), cap - (o < cap ? o : cap - 1), "\n");
}

void lx_input_sysfs(void) {
	init_devs();
	for (int n = 0; n < NDEV; n++) {
		const struct dev *d = &devs[n];
		char dir[200], p[300], t[2048], ev[64], key[1024], rel[64], abs[64], prop[64];
		snprintf(dir, sizeof dir, "/sys/devices/virtual/input/input%d", n);
		caps(ev, sizeof ev, d->ev, 1);
		caps(key, sizeof key, d->key, BITS(0x300));
		caps(rel, sizeof rel, d->rel, 1);
		caps(abs, sizeof abs, d->abs, 1);
		caps(prop, sizeof prop, d->prop, 1);
		snprintf(p, sizeof p, "%s/name", dir); snprintf(t, sizeof t, "%s\n", d->name); lx_sysfs_put(p, t);
		snprintf(p, sizeof p, "%s/capabilities/ev", dir); lx_sysfs_put(p, ev);
		snprintf(p, sizeof p, "%s/capabilities/key", dir); lx_sysfs_put(p, key);
		snprintf(p, sizeof p, "%s/capabilities/rel", dir); lx_sysfs_put(p, rel);
		snprintf(p, sizeof p, "%s/capabilities/abs", dir); lx_sysfs_put(p, abs);
		static const char *none[] = {"msc", "sw", "led", "snd", "ff"};
		for (int i = 0; i < 5; i++) { snprintf(p, sizeof p, "%s/capabilities/%s", dir, none[i]); lx_sysfs_put(p, "0\n"); }
		snprintf(p, sizeof p, "%s/properties", dir); lx_sysfs_put(p, prop);
		snprintf(p, sizeof p, "%s/id/bustype", dir); lx_sysfs_put(p, "0006\n");
		snprintf(p, sizeof p, "%s/id/vendor", dir); lx_sysfs_put(p, "1d6b\n");
		snprintf(p, sizeof p, "%s/id/product", dir); snprintf(t, sizeof t, "%04x\n", d->product); lx_sysfs_put(p, t);
		snprintf(p, sizeof p, "%s/id/version", dir); lx_sysfs_put(p, "0001\n");
		ev[strcspn(ev, "\n")] = key[strcspn(key, "\n")] = rel[strcspn(rel, "\n")] = abs[strcspn(abs, "\n")] = 0;
		prop[strcspn(prop, "\n")] = 0;
		snprintf(p, sizeof p, "%s/uevent", dir);
		snprintf(t, sizeof t, "PRODUCT=6/1d6b/%x/1\nNAME=\"%s\"\nPROP=%s\nEV=%s\nKEY=%s\n%s%s%s%s%s%s", d->product, d->name,
		         prop, ev, key, d->rel[0] ? "REL=" : "", d->rel[0] ? rel : "", d->rel[0] ? "\n" : "", d->abs[0] ? "ABS=" : "",
		         d->abs[0] ? abs : "", d->abs[0] ? "\n" : "");
		lx_sysfs_put(p, t);
		snprintf(p, sizeof p, "%s/subsystem", dir); lx_sysfs_link(p, "../../../../class/input");
		snprintf(p, sizeof p, "%s/event%d/uevent", dir, n);
		snprintf(t, sizeof t, "MAJOR=13\nMINOR=%d\nDEVNAME=input/event%d\n", 64 + n, n);
		lx_sysfs_put(p, t);
		snprintf(p, sizeof p, "%s/event%d/dev", dir, n); snprintf(t, sizeof t, "13:%d\n", 64 + n); lx_sysfs_put(p, t);
		snprintf(p, sizeof p, "%s/event%d/subsystem", dir, n); lx_sysfs_link(p, "../../../../../class/input");
		snprintf(p, sizeof p, "%s/event%d/device", dir, n); lx_sysfs_link(p, "..");
		snprintf(p, sizeof p, "/sys/class/input/input%d", n);
		snprintf(t, sizeof t, "../../devices/virtual/input/input%d", n); lx_sysfs_link(p, t);
		snprintf(p, sizeof p, "/sys/class/input/event%d", n);
		snprintf(t, sizeof t, "../../devices/virtual/input/input%d/event%d", n, n); lx_sysfs_link(p, t);
		snprintf(p, sizeof p, "/sys/dev/char/13:%d", 64 + n);
		snprintf(t, sizeof t, "../../devices/virtual/input/input%d/event%d", n, n); lx_sysfs_link(p, t);
		snprintf(p, sizeof p, "/dev/input/event%d", n); lx_sysfs_touch(p);
		// the udev db entry: with eudev's libudev (no udevd runs) libinput ignores a device without one
		static const char *const id[] = {"ID_INPUT_KEY=1\nE:ID_INPUT_KEYBOARD=1", "ID_INPUT_MOUSE=1", "ID_INPUT_TOUCHSCREEN=1"};
		_Static_assert(sizeof id / sizeof *id == NDEV, "one udev class per device");
		snprintf(p, sizeof p, "/run/udev/data/c13:%d", 64 + n);
		snprintf(t, sizeof t, "I:1\nE:ID_INPUT=1\nE:%s\nG:seat\nQ:seat\nV:1\n", id[n]); lx_sysfs_put(p, t);
		// the parent has one too: logind hands out an event node only if its input device belongs to the seat
		snprintf(p, sizeof p, "/run/udev/data/+input:input%d", n); lx_sysfs_put(p, t);
		snprintf(p, sizeof p, "/run/udev/tags/seat/+input:input%d", n); lx_sysfs_touch(p);
	}
}

// "/dev/input/eventN" -> N, else -1.
int lx_input_path(const char *g) {
	if (strncmp(g, "/dev/input/event", 16) || !g[16] || g[17]) return -1;
	int n = g[16] - '0';
	return n >= 0 && n < NDEV ? n : -1;
}

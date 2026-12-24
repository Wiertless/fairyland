// /dev/input/event0 (keyboard), event1 (pointer), event2 (touchscreen): evdev ioctls as libevdev/libinput use them, stat numbers and
// the sysfs entries libudev-zero reads. (Event delivery needs the host UI: checked on device.)
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <unistd.h>

// <linux/input.h> values (the test sysroot has no kernel headers)
struct input_id { unsigned short bustype, vendor, product, version; };
struct input_event { long sec, usec; unsigned short type, code; int value; };
#define EV_VERSION 0x010001
#define EV_KEY 1
#define EV_REL 2
#define KEY_ENTER 28
#define KEY_A 30
#define KEY_MAX 0x2ff
#define BTN_LEFT 0x110
#define EV_ABS 3
#define ABS_X 0
#define ABS_Y 1
#define REL_X 0
#define REL_WHEEL 8
#define BUS_VIRTUAL 6
#define BTN_TOUCH 0x14a
#define ABS_MT_SLOT 0x2f
#define ABS_MT_POSITION_X 0x35
#define ABS_MT_TRACKING_ID 0x39
#define INPUT_PROP_DIRECT 1
#define EVIOCGVERSION _IOR('E', 0x01, int)
#define EVIOCGID _IOR('E', 0x02, struct input_id)
#define EVIOCGNAME(len) _IOC(_IOC_READ, 'E', 0x06, len)
#define EVIOCGBIT(ev, len) _IOC(_IOC_READ, 'E', 0x20 + (ev), len)
#define EVIOCGABS(a) _IOR('E', 0x40 + (a), int[6])
#define EVIOCGPROP(len) _IOC(_IOC_READ, 'E', 0x09, len)
#define EVIOCGMTSLOTS(len) _IOC(_IOC_READ, 'E', 0x0a, len)
#define EVIOCGRAB _IOW('E', 0x90, int)
#define EVIOCSCLOCKID _IOW('E', 0xa0, int)

#define FAIL(...) do { printf("input FAIL: " __VA_ARGS__); printf("\n"); return 1; } while (0)
#define TEST(b, n) ((b)[(n) / 8] >> ((n) % 8) & 1)

// as logind does for a compositor: another process opens the device and sends it
static int sent(const char *path) {
	int sv[2], fd = -1;
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) return -1;
	union { struct cmsghdr h; char b[CMSG_SPACE(sizeof(int))]; } c = {0};
	char x = 0;
	struct iovec io = {&x, 1};
	struct msghdr m = {.msg_iov = &io, .msg_iovlen = 1, .msg_control = &c, .msg_controllen = sizeof c};
	pid_t p = fork();
	if (!p) {
		fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
		c.h.cmsg_level = SOL_SOCKET; c.h.cmsg_type = SCM_RIGHTS; c.h.cmsg_len = CMSG_LEN(sizeof fd);
		memcpy(CMSG_DATA(&c.h), &fd, sizeof fd);
		_exit(fd < 0 || sendmsg(sv[0], &m, 0) != 1);
	}
	close(sv[0]);
	if (recvmsg(sv[1], &m, 0) == 1 && m.msg_controllen >= CMSG_LEN(sizeof fd)) memcpy(&fd, CMSG_DATA(&c.h), sizeof fd);
	close(sv[1]);
	waitpid(p, 0, 0);
	return fd;
}

int main(void) {
	int k = open("/dev/input/event0", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	int p = open("/dev/input/event1", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (k < 0 || p < 0) FAIL("open");
	struct stat st;
	if (fstat(p, &st) || !S_ISCHR(st.st_mode) || major(st.st_rdev) != 13 || minor(st.st_rdev) != 65) FAIL("fstat");
	int v;
	if (ioctl(k, EVIOCGVERSION, &v) || v != EV_VERSION) FAIL("version");
	struct input_id id;
	if (ioctl(k, EVIOCGID, &id) || id.bustype != BUS_VIRTUAL) FAIL("id");
	char name[64] = "";
	if (ioctl(k, EVIOCGNAME(sizeof name), name) < 0 || strcmp(name, "Fairyland Keyboard")) FAIL("name [%s]", name);
	unsigned char ev[8] = {0}, keys[KEY_MAX / 8 + 1] = {0}, rel[8] = {0}, abs[8] = {0};
	if (ioctl(k, EVIOCGBIT(0, sizeof ev), ev) < 0 || !TEST(ev, EV_KEY) || TEST(ev, EV_REL)) FAIL("kbd ev bits");
	if (ioctl(k, EVIOCGBIT(EV_KEY, sizeof keys), keys) < 0 || !TEST(keys, KEY_A) || !TEST(keys, KEY_ENTER)) FAIL("keys");
	memset(ev, 0, sizeof ev);
	if (ioctl(p, EVIOCGBIT(0, sizeof ev), ev) < 0 || !TEST(ev, EV_ABS) || !TEST(ev, EV_KEY)) FAIL("ptr ev bits");
	if (ioctl(p, EVIOCGBIT(EV_REL, sizeof rel), rel) < 0 || TEST(rel, REL_X) || !TEST(rel, REL_WHEEL)) FAIL("rel");
	if (ioctl(p, EVIOCGBIT(EV_ABS, sizeof abs), abs) < 0 || !TEST(abs, ABS_X) || !TEST(abs, ABS_Y)) FAIL("abs");
	int ai[6] = {0};
	if (ioctl(p, EVIOCGABS(ABS_Y), ai) || ai[2] != 32767) FAIL("absinfo max %d", ai[2]);
	memset(keys, 0, sizeof keys);
	if (ioctl(p, EVIOCGBIT(EV_KEY, sizeof keys), keys) < 0 || !TEST(keys, BTN_LEFT) || TEST(keys, KEY_A)) FAIL("btns");
	int clk = 1;  // CLOCK_MONOTONIC
	if (ioctl(p, EVIOCSCLOCKID, &clk) || ioctl(p, EVIOCGRAB, (void *)1)) FAIL("clock/grab");
	struct input_event e;
	if (read(p, &e, sizeof e) != -1) FAIL("read without events");
	char buf[256] = "";
	FILE *f = fopen("/sys/class/input/event1/device/capabilities/rel", "r");
	if (!f || !fgets(buf, sizeof buf, f)) FAIL("sysfs rel");
	fclose(f);
	if (strcmp(buf, "140\n")) FAIL("sysfs rel [%s]", buf);
	f = fopen("/sys/dev/char/13:64/uevent", "r");
	size_t n = f ? fread(buf, 1, sizeof buf - 1, f) : 0;
	if (f) fclose(f);
	buf[n] = 0;
	if (!strstr(buf, "DEVNAME=input/event0")) FAIL("uevent [%s]", buf);
	// touchscreen: what libevdev/libinput read at open, and the sysfs properties libudev-zero classifies by
	int t = open("/dev/input/event2", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (t < 0) FAIL("open touch");
	unsigned char props[8] = {0};
	if (ioctl(t, EVIOCGPROP(sizeof props), props) < 0 || !TEST(props, INPUT_PROP_DIRECT)) FAIL("touch props");
	memset(abs, 0, sizeof abs); memset(keys, 0, sizeof keys);
	if (ioctl(t, EVIOCGBIT(EV_ABS, sizeof abs), abs) < 0 || !TEST(abs, ABS_MT_SLOT) || !TEST(abs, ABS_MT_POSITION_X) ||
	    !TEST(abs, ABS_MT_TRACKING_ID)) FAIL("touch abs");
	if (ioctl(t, EVIOCGBIT(EV_KEY, sizeof keys), keys) < 0 || !TEST(keys, BTN_TOUCH) || TEST(keys, BTN_LEFT)) FAIL("touch keys");
	if (ioctl(t, EVIOCGABS(ABS_MT_SLOT), ai) || ai[2] != 9) FAIL("slots %d", ai[2]);
	struct { unsigned code; int v[10]; } mt = {ABS_MT_TRACKING_ID, {0}};
	if (ioctl(t, EVIOCGMTSLOTS(sizeof mt), &mt) || mt.v[0] != -1 || mt.v[9] != -1) FAIL("mtslots %d", mt.v[0]);
	mt.code = ABS_MT_SLOT;
	if (ioctl(t, EVIOCGMTSLOTS(sizeof mt), &mt) != -1) FAIL("mtslots slot");
	f = fopen("/sys/class/input/event2/device/properties", "r");
	if (!f || !fgets(buf, sizeof buf, f)) FAIL("sysfs props");
	fclose(f);
	if (strcmp(buf, "2\n")) FAIL("sysfs props [%s]", buf);
	// logind gives a compositor only devices whose input device (the parent) has udev's tag "seat"
	FILE *db = fopen("/run/udev/data/+input:input0", "r");
	char line[128];
	int seat = 0;
	while (db && fgets(line, sizeof line, db)) seat |= !strcmp(line, "Q:seat\n");
	if (!seat) FAIL("no seat tag for input0");
	if (db) fclose(db);
	int rk = sent("/dev/input/event0");
	char rn[64] = "";
	struct stat rs;
	if (rk < 0 || fstat(rk, &rs) || !S_ISCHR(rs.st_mode) || major(rs.st_rdev) != 13) FAIL("a keyboard from another process");
	if (ioctl(rk, EVIOCGNAME(sizeof rn), rn) < 0 || strcmp(rn, "Fairyland Keyboard")) FAIL("its name [%s]", rn);
	for (int i = 0; i < 20; i++) {  // closed ones do not use up the readers
		int o = open("/dev/input/event1", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
		if (o < 0) FAIL("open %d", i);
		close(o);
	}
	printf("input ok\n");
	return 0;
}

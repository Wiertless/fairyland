// The sound card through the kernel's ALSA ioctls (no alsa-lib): refine, params, a sine, positions moving at the
// sample rate, poll, xrun, drain, a shared substream, mmap with SYNC_PTR, the slave timer, capture, the mixer and
// its events, fork and SCM_RIGHTS. Prints "snd ok". Expected values are Linux's (sound/core).
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

// <sound/asound.h> (the test sysroot has no kernel headers)
struct interval { unsigned min, max, flags; };  // openmin 1, openmax 2, integer 4, empty 8
struct mask { unsigned bits[8]; };
struct hw_params { unsigned flags; struct mask masks[8]; struct interval iv[21]; unsigned rmask, cmask, info, msbits, rate_num, rate_den; unsigned long fifo_size; unsigned char reserved[64]; };
struct sw_params { int tstamp_mode; unsigned period_step, sleep_min; unsigned long avail_min, xfer_align, start_threshold, stop_threshold, silence_threshold, silence_size, boundary; unsigned proto, tstamp_type; unsigned char reserved[56]; };
struct ts { long sec, nsec; };
struct status { int state, pad1; struct ts trigger_tstamp, tstamp; unsigned long appl_ptr, hw_ptr; long delay; unsigned long avail, avail_max, overrange; int suspended_state; unsigned audio_tstamp_data; struct ts audio_tstamp, driver_tstamp; unsigned accuracy; unsigned char reserved[20]; };
struct sync_ptr { unsigned flags, pad; union { struct { int state, pad1; unsigned long hw_ptr; struct ts tstamp; int suspended_state, pad3; struct ts audio_tstamp; } st; unsigned char res[64]; } s; union { struct { unsigned long appl_ptr, avail_min; } ct; unsigned char res[64]; } c; };
struct xferi { long result; void *buf; unsigned long frames; };
struct card_info { int card, pad; char id[16], driver[16], name[32], longname[80], reserved[16], mixername[80], components[128]; };
struct elem_id { unsigned numid; int iface; unsigned device, subdevice; char name[44]; unsigned index; };
struct elem_list { unsigned offset, space, used, count; struct elem_id *pids; unsigned char reserved[50]; };
struct elem_value { struct elem_id id; unsigned indirect; long value[128]; unsigned char reserved[128]; };
struct ctl_event { int type; unsigned mask; struct elem_id id; };
struct timer_select { int id[5]; unsigned char reserved[32]; };
struct timer_params { unsigned flags, ticks, queue_size, reserved0, filter; unsigned char reserved[60]; };
struct tread { int event, pad1; struct ts tstamp; unsigned val, pad2; };
#define PCM_HW_REFINE _IOWR('A', 0x10, struct hw_params)
#define PCM_HW_PARAMS _IOWR('A', 0x11, struct hw_params)
#define PCM_SW_PARAMS _IOWR('A', 0x13, struct sw_params)
#define PCM_STATUS _IOR('A', 0x20, struct status)
#define PCM_DELAY _IOR('A', 0x21, long)
#define PCM_SYNC_PTR _IOWR('A', 0x23, struct sync_ptr)
#define PCM_PREPARE _IO('A', 0x40)
#define PCM_START _IO('A', 0x42)
#define PCM_DROP _IO('A', 0x43)
#define PCM_DRAIN _IO('A', 0x44)
#define PCM_PAUSE _IOW('A', 0x45, int)
#define PCM_WRITEI _IOW('A', 0x50, struct xferi)
#define PCM_READI _IOR('A', 0x51, struct xferi)
#define CARD_INFO _IOR('U', 0x01, struct card_info)
#define ELEM_LIST _IOWR('U', 0x10, struct elem_list)
#define ELEM_READ _IOWR('U', 0x12, struct elem_value)
#define ELEM_WRITE _IOWR('U', 0x13, struct elem_value)
#define SUBSCRIBE _IOWR('U', 0x16, int)
#define TIMER_TREAD _IOW('T', 0x02, int)
#define TIMER_SELECT _IOW('T', 0x10, struct timer_select)
#define TIMER_PARAMS _IOW('T', 0x12, struct timer_params)
#define TIMER_START _IO('T', 0xa0)

enum { SETUP = 1, PREPARED, RUNNING, XRUN, DRAINING, PAUSED };
#define RATE 48000
#define PERIOD 1024
#define FRAMES (PERIOD * 4)

#define CHECK(c) do { if (!(c)) { printf("snd FAIL line %d: %s (errno %d %s)\n", __LINE__, #c, errno, strerror(errno)); exit(1); } } while (0)

static double now(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}
static int16_t tone[FRAMES * 4][2];  // 500 Hz (a period of 96 frames), loud enough to check

static void any(struct hw_params *p) {
	memset(p, 0, sizeof *p);
	for (int i = 0; i < 3; i++) memset(p->masks[i].bits, 0xff, sizeof p->masks[i].bits);
	for (int i = 0; i < 21; i++) p->iv[i] = (struct interval){0, ~0u, 0};
	p->rmask = ~0u;
}
#define IV(p, n) ((p)->iv[(n) - 8])
static void one(struct hw_params *p, int n, unsigned v) { IV(p, n) = (struct interval){v, v, 4}; }
static void only(struct hw_params *p, int n, unsigned bit) {
	memset(p->masks[n].bits, 0, sizeof p->masks[n].bits);
	p->masks[n].bits[0] = 1u << bit;
}
// S16 stereo RATE, `periods` periods of PERIOD
static int setup(int fd, int access, unsigned periods) {
	struct hw_params p;
	any(&p);
	only(&p, 0, (unsigned)access);
	only(&p, 1, 2 /* S16_LE */);
	one(&p, 10, 2), one(&p, 11, RATE), one(&p, 13, PERIOD), one(&p, 15, periods);
	if (ioctl(fd, PCM_HW_PARAMS, &p)) return -1;
	CHECK(IV(&p, 17).min == PERIOD * periods && p.rate_num == RATE && p.msbits == 16);
	CHECK(IV(&p, 12).min <= 21333 && IV(&p, 12).max >= 21334);  // period time: 1024 / 48000 s
	return 0;
}
static int sw(int fd, unsigned long start, unsigned long stop, unsigned long avail_min) {
	struct sw_params w = {.tstamp_mode = 1, .period_step = 1, .avail_min = avail_min, .start_threshold = start,
	                      .stop_threshold = stop, .proto = 0x2000f, .tstamp_type = 1};
	int r = ioctl(fd, PCM_SW_PARAMS, &w);
	CHECK(r || w.boundary >= FRAMES);
	return r;
}
static struct status status(int fd) {
	struct status s;
	CHECK(!ioctl(fd, PCM_STATUS, &s));
	return s;
}
static long writei(int fd, const void *buf, unsigned long n) {
	struct xferi x = {0, (void *)buf, n};
	return ioctl(fd, PCM_WRITEI, &x) ? -errno : x.result;
}

static void test_refine(int fd) {
	struct hw_params p;
	any(&p);
	CHECK(!ioctl(fd, PCM_HW_REFINE, &p));
	CHECK(p.masks[1].bits[0] == (1u << 2 | 1u << 10 | 1u << 14));  // S16, S32, FLOAT
	CHECK(IV(&p, 10).min == 1 && IV(&p, 10).max == 2);
	CHECK(IV(&p, 11).min <= 44100 && IV(&p, 11).max >= 48000);
	CHECK(IV(&p, 8).min == 16 && IV(&p, 8).max == 32);  // sample bits follow the formats
	CHECK(IV(&p, 9).min == 16 && IV(&p, 9).max == 64);  // frame bits = sample bits x channels
	CHECK(!(p.info & 0x10 /* BATCH */) && p.info & 0x1 /* MMAP */);
	// S16 mono narrows frame bits; bytes follow frames
	any(&p);
	only(&p, 1, 2);
	one(&p, 10, 1), one(&p, 13, 1000);
	CHECK(!ioctl(fd, PCM_HW_REFINE, &p));
	CHECK(IV(&p, 9).min == 16 && IV(&p, 9).max == 16 && IV(&p, 14).min == 2000 && IV(&p, 14).max == 2000);
	// a format the card does not have, a rate out of range
	any(&p);
	only(&p, 1, 6 /* S24_LE */);
	CHECK(ioctl(fd, PCM_HW_REFINE, &p) == -1 && errno == EINVAL);
	any(&p);
	one(&p, 11, 4000);
	CHECK(ioctl(fd, PCM_HW_REFINE, &p) == -1 && errno == EINVAL);
}

static void test_playback(void) {
	int fd = open("/dev/snd/pcmC0D0p", O_RDWR);
	CHECK(fd >= 0);
	struct stat st;
	CHECK(!fstat(fd, &st) && S_ISCHR(st.st_mode) && major(st.st_rdev) == 116 && minor(st.st_rdev) == 16);
	CHECK(open("/dev/snd/pcmC0D0p", O_RDWR | O_NONBLOCK) == -1 && errno == EBUSY);
	test_refine(fd);
	CHECK(writei(fd, tone, 1) == -EBADFD);
	CHECK(!setup(fd, 3 /* RW_INTERLEAVED */, 4));
	CHECK(status(fd).state == SETUP);
	CHECK(!sw(fd, FRAMES, FRAMES, PERIOD));
	CHECK(!ioctl(fd, PCM_PREPARE));
	struct pollfd pf = {fd, POLLOUT, 0};
	CHECK(poll(&pf, 1, 0) == 1);  // empty: room
	// fill the buffer: it starts itself (start_threshold), and is not writable any more
	CHECK(writei(fd, tone, FRAMES) == FRAMES);
	CHECK(status(fd).state == RUNNING);
	CHECK(poll(&pf, 1, 0) == 0);
	double t = now();
	CHECK(poll(&pf, 1, 2000) == 1 && pf.revents == POLLOUT);  // a period played
	t = now() - t;
	CHECK(t > 0.005 && t < 0.5);
	// half a second of audio takes half a second; positions follow the clock and never go back
	unsigned long done = 0, last = 0;
	t = now();
	while (done < RATE / 2) {
		long n = writei(fd, tone[done % (FRAMES * 3)], PERIOD);
		CHECK(n == PERIOD);
		done += PERIOD;
		struct status s = status(fd);
		CHECK(s.state == RUNNING && s.hw_ptr >= last && s.delay >= 0 && s.delay <= FRAMES + 8192);
		CHECK(s.appl_ptr == FRAMES + done && s.avail <= FRAMES && s.hw_ptr + FRAMES - s.appl_ptr == s.avail);
		last = s.hw_ptr;
	}
	t = now() - t;
	CHECK(t > 0.40 && t < 1.0);
	struct status s = status(fd);
	double at = (double)s.tstamp.sec + (double)s.tstamp.nsec / 1e9;
	CHECK(now() - at < 0.2 && now() - at > -0.001);  // CLOCK_MONOTONIC (tstamp_type)
	long delay;
	CHECK(!ioctl(fd, PCM_DELAY, &delay) && delay > 0);
	// pause holds the position
	CHECK(!ioctl(fd, PCM_PAUSE, 1) && status(fd).state == PAUSED);
	last = status(fd).hw_ptr;
	usleep(50000);
	CHECK(status(fd).hw_ptr == last);
	CHECK(!ioctl(fd, PCM_PAUSE, 0) && status(fd).state == RUNNING);
	// nonblocking: only what fits
	CHECK(!fcntl(fd, F_SETFL, O_RDWR | O_NONBLOCK));
	long n = writei(fd, tone, FRAMES * 2);
	CHECK(n == -EAGAIN || (n > 0 && n < FRAMES * 2));
	CHECK(writei(fd, tone, FRAMES) < FRAMES);
	// underrun
	usleep(250000);
	CHECK(status(fd).state == XRUN);
	CHECK(poll(&pf, 1, 0) == 1);
	CHECK(writei(fd, tone, PERIOD) == -EPIPE);
	CHECK(!ioctl(fd, PCM_PREPARE) && status(fd).state == PREPARED);
	// drain: nonblocking says EAGAIN, blocking waits for what is queued (starting it)
	CHECK(writei(fd, tone, PERIOD * 3) == PERIOD * 3);
	CHECK(ioctl(fd, PCM_DRAIN) == -1 && errno == EAGAIN);
	CHECK(status(fd).state == DRAINING);
	CHECK(!ioctl(fd, PCM_DROP) && status(fd).state == SETUP);
	CHECK(!fcntl(fd, F_SETFL, O_RDWR));
	CHECK(!ioctl(fd, PCM_PREPARE) && writei(fd, tone, PERIOD * 3) == PERIOD * 3);
	t = now();
	CHECK(!ioctl(fd, PCM_DRAIN));
	t = now() - t;
	CHECK(status(fd).state == SETUP && t > 0.04 && t < 0.6);  // 64 ms queued
	// fork: the child's copy is the same stream
	CHECK(!ioctl(fd, PCM_PREPARE));
	pid_t pid = fork();
	if (!pid) _exit(writei(fd, tone, PERIOD) == PERIOD ? 0 : 1);
	int w;
	CHECK(waitpid(pid, &w, 0) == pid && WIFEXITED(w) && !WEXITSTATUS(w));
	CHECK(status(fd).appl_ptr == PERIOD);
	// SCM_RIGHTS: the passed fd is a sound fd too
	int sv[2];
	CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, sv));
	union { struct cmsghdr h; char b[CMSG_SPACE(sizeof(int))]; } u;
	char byte = 'x';
	struct iovec io = {&byte, 1};
	struct msghdr m = {.msg_iov = &io, .msg_iovlen = 1, .msg_control = u.b, .msg_controllen = sizeof u.b};
	struct cmsghdr *c = CMSG_FIRSTHDR(&m);
	c->cmsg_level = SOL_SOCKET, c->cmsg_type = SCM_RIGHTS, c->cmsg_len = CMSG_LEN(sizeof(int));
	memcpy(CMSG_DATA(c), &fd, sizeof fd);
	CHECK(sendmsg(sv[0], &m, 0) == 1);
	CHECK(recvmsg(sv[1], &m, 0) == 1);
	int got;
	memcpy(&got, CMSG_DATA(CMSG_FIRSTHDR(&m)), sizeof got);
	close(fd);
	CHECK(status(got).appl_ptr == PERIOD);  // still open: the other copy
	close(sv[0]), close(sv[1]), close(got);
	// the substream is free once every copy is closed
	CHECK((fd = open("/dev/snd/pcmC0D0p", O_RDWR | O_NONBLOCK)) >= 0);
	close(fd);
	for (int i = 0; i < 50; i++) {  // closed and opened again at once, as for another format
		CHECK((fd = open("/dev/snd/pcmC0D0p", O_RDWR | O_NONBLOCK)) >= 0);
		close(fd);
	}
}

// dmix's way: mmap access, the buffer shared, no status page, SYNC_PTR, a second open with O_APPEND, the slave timer
static void test_mmap(void) {
	CHECK(open("/dev/snd/pcmC0D0p", O_RDWR | O_APPEND) == -1 && errno == EBADFD);
	int fd = -1;
	for (int i = 0; i < 100 && (fd = open("/dev/snd/pcmC0D0p", O_RDWR | O_NONBLOCK)) < 0; i++) usleep(10000);
	CHECK(fd >= 0);
	CHECK(!setup(fd, 0 /* MMAP_INTERLEAVED */, 4));
	CHECK(mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 0x82000000) == MAP_FAILED && errno == ENXIO);
	int16_t *ring = mmap(NULL, FRAMES * 4, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	CHECK(ring != MAP_FAILED);
	// free running: never stops, played areas are silenced (silence_size = boundary)
	struct sync_ptr y = {.flags = 2 | 4};
	CHECK(!ioctl(fd, PCM_SYNC_PTR, &y));
	struct sw_params sp = {.tstamp_mode = 1, .period_step = 1, .avail_min = PERIOD, .start_threshold = 1, .proto = 0x2000f, .tstamp_type = 1};
	unsigned long boundary = FRAMES;
	while (boundary * 2 <= (unsigned long)INT64_MAX - FRAMES) boundary *= 2;
	sp.stop_threshold = sp.silence_size = boundary;
	CHECK(!ioctl(fd, PCM_SW_PARAMS, &sp) && sp.boundary == boundary);
	CHECK(!ioctl(fd, PCM_PREPARE));
	int t = open("/dev/snd/timer", O_RDONLY | O_NONBLOCK);
	CHECK(t >= 0);
	int on = 1;
	struct timer_select sel = {.id = {3 /* PCM */, 0, 0, 0, 0}};
	struct timer_params tp = {.flags = 1 | 4 /* AUTO, EARLY_EVENT */, .ticks = 1, .filter = 1 << 1 | 1 << 13 /* TICK, MSTOP */};
	CHECK(!ioctl(t, TIMER_TREAD, &on) && !ioctl(t, TIMER_SELECT, &sel) && !ioctl(t, TIMER_PARAMS, &tp) && !ioctl(t, TIMER_START));
	struct tread ev[4];
	CHECK(read(t, ev, sizeof ev) == sizeof ev[0] && ev[0].event == 6);  // the early one
	CHECK(read(t, ev, sizeof ev) == -1 && errno == EAGAIN);
	memcpy(ring, tone, FRAMES * 4);
	CHECK(!ioctl(fd, PCM_START));  // the clock moves it
	struct pollfd pf = {t, POLLIN, 0};
	int ticks = 0;
	double from = now();
	while (ticks < 12) {
		CHECK(poll(&pf, 1, 1000) == 1);
		long n = read(t, ev, sizeof ev);
		CHECK(n > 0 && ev[0].event == 1);
		ticks += (int)ev[0].val;
		usleep(1000);
	}
	double took = now() - from;
	CHECK(took > 0.2 && took < 0.7);  // 12 periods: 256 ms
	y = (struct sync_ptr){.flags = 1 | 2 | 4};
	CHECK(!ioctl(fd, PCM_SYNC_PTR, &y));
	CHECK(y.s.st.state == RUNNING && y.s.st.hw_ptr >= 12 * PERIOD - 256 && y.s.st.hw_ptr < 30 * PERIOD);
	for (int i = 0; i < FRAMES * 2; i++) CHECK(!ring[i]);
	// a second client: the same substream
	int fd2 = open("/dev/snd/pcmC0D0p", O_RDWR | O_APPEND | O_NONBLOCK);
	CHECK(fd2 >= 0 && status(fd2).state == RUNNING);
	CHECK(fcntl(fd2, F_GETFL) & O_APPEND && !(fcntl(fd, F_GETFL) & O_APPEND));
	close(fd);
	CHECK(status(fd2).state == RUNNING);
	CHECK(!ioctl(fd2, PCM_DROP));
	CHECK(read(t, ev, sizeof ev) > 0);
	CHECK(ev[0].event == 1 || ev[0].event == 13);
	munmap(ring, FRAMES * 4);
	close(fd2), close(t);
}

static void test_capture(void) {
	int fd = open("/dev/snd/pcmC0D0c", O_RDWR);
	CHECK(fd >= 0);
	CHECK(!setup(fd, 3, 4));
	CHECK(!sw(fd, 1, FRAMES, PERIOD));
	CHECK(!ioctl(fd, PCM_PREPARE));
	struct pollfd pf = {fd, POLLIN, 0};
	CHECK(poll(&pf, 1, 0) == 0);
	static int16_t in[PERIOD][2];
	double t = now();
	for (int i = 0; i < 8; i++) {
		struct xferi x = {0, in, PERIOD};
		CHECK(!ioctl(fd, PCM_READI, &x) && x.result == PERIOD);
	}
	t = now() - t;
	CHECK(t > 0.12 && t < 0.6);  // 8 periods: 171 ms
	CHECK(poll(&pf, 1, 1000) == 1 && pf.revents == POLLIN);
	usleep(200000);
	CHECK(status(fd).state == XRUN);  // overrun
	close(fd);
}

static void test_mixer(void) {
	int c = open("/dev/snd/controlC0", O_RDWR | O_NONBLOCK);
	CHECK(c >= 0);
	struct card_info ci;
	CHECK(!ioctl(c, CARD_INFO, &ci) && ci.card == 0 && !strcmp(ci.id, "Fairyland"));
	struct elem_id ids[8];
	struct elem_list l = {.space = 8, .pids = ids};
	CHECK(!ioctl(c, ELEM_LIST, &l) && l.count == 4 && l.used == 4 && !strcmp(ids[0].name, "Master Playback Volume"));
	int on = 1;
	CHECK(!ioctl(c, SUBSCRIBE, &on));
	struct ctl_event ev;
	CHECK(read(c, &ev, sizeof ev) == -1 && errno == EAGAIN);
	struct elem_value v = {.id = {.iface = 2}};
	strcpy(v.id.name, "Master Playback Volume");
	CHECK(!ioctl(c, ELEM_READ, &v) && v.value[0] >= 0 && v.value[0] <= 100);
	long was = v.value[0];
	v.value[0] = v.value[1] = was == 60 ? 61 : 60;
	CHECK(ioctl(c, ELEM_WRITE, &v) == 1);  // changed
	CHECK(ioctl(c, ELEM_WRITE, &v) == 0);
	struct pollfd pf = {c, POLLIN, 0};
	CHECK(poll(&pf, 1, 1000) == 1);
	CHECK(read(c, &ev, sizeof ev) == sizeof ev && ev.type == 0 && ev.mask == 1 && ev.id.numid == 1);
	CHECK(poll(&pf, 1, 0) == 0);
	v.value[0] = v.value[1] = was;
	CHECK(ioctl(c, ELEM_WRITE, &v) == 1);
	v.value[0] = 101;
	CHECK(ioctl(c, ELEM_WRITE, &v) == -1 && errno == EINVAL);
	close(c);
}

static void test_files(void) {
	static const char *const want[] = {"/dev/snd/controlC0", "/dev/snd/pcmC0D0p", "/dev/snd/pcmC0D0c", "/dev/snd/timer"};
	for (int i = 0; i < 4; i++) {
		struct stat st;
		CHECK(!stat(want[i], &st) && S_ISCHR(st.st_mode) && major(st.st_rdev) == 116 && (st.st_mode & 0777) == 0660 && st.st_gid == 18);
		CHECK(!access(want[i], R_OK | W_OK));
	}
	char b[4096] = "";
	FILE *f = fopen("/proc/asound/cards", "r");
	CHECK(f && fread(b, 1, sizeof b - 1, f) > 0 && strstr(b, "[Fairyland"));
	fclose(f);
	CHECK(!access("/proc/asound/card0/pcm0p/sub0/status", R_OK) && !access("/sys/class/sound/controlC0/dev", R_OK));
	CHECK(!access("/run/udev/data/c116:0", R_OK));
	DIR *d = opendir("/proc/asound");
	CHECK(d);
	int card = 0;
	for (struct dirent *e; (e = readdir(d));) card |= !strcmp(e->d_name, "card0");
	CHECK(card);
	closedir(d);
}

int main(void) {
	signal(SIGPIPE, SIG_IGN);
	alarm(60);
	for (int i = 0; i < FRAMES * 4; i++) {
		int k = i % 96, v = k < 48 ? k - 24 : 72 - k;  // a triangle
		tone[i][0] = tone[i][1] = (int16_t)(v * 500);
	}
	test_files();
	test_playback();
	test_mmap();
	test_capture();
	test_mixer();
	puts("snd ok");
	return 0;
}

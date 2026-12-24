// macOS arm64 test driver: lxkrun [-s] ROOT CACHE GUEST_PATH [ARGS...]. Ad-hoc signs wrappers (no dev cert).
// lxkrun --untar TAR DIR imports a rootfs as the app does (untar.c: owners and set-id bits).
// fork: the guest's child is this binary again (posix_spawn), as `lxkrun --fork-child ROOT CACHE NFDS STRACE`
// with the image on fd 3, the status pipe on fd 4, the kernel connection on 5, stderr on 2, guest fd i on 10+i.
#include "lxk.h"
#include "macho.h"
#include "untar.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <pthread.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <signal.h>
#include <spawn.h>
#include <dlfcn.h>
#include <time.h>
#include "sndsink.h"

extern char **environ;
int proc_listallpids(void *buf, int size);  // libproc.h (not in the iOS SDK)
static char self[1024];

__attribute__((constructor(101))) static void claim(void) {
	if (lxk_claim_slot()) fprintf(stderr, "lxkrun: could not claim TSD slot %d\n", LX_IOS_TSD_SLOT);
}

static FILE *errf;  // NULL: stderr
static void logf_(const char *fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
	vfprintf(errf ? errf : stderr, fmt, ap);
	va_end(ap);
	fputc('\n', errf ? errf : stderr);
	fflush(errf ? errf : stderr);
}

// -T SCRIPT: run the guest on the lxk tty and type SCRIPT into it. Chunks are separated by '|' and sent 300 ms
// apart; \r \n \x03 (^C) \x04 (^D) \x7f (backspace) escapes. Terminal output (after ONLCR) goes to stdout.
static const char *script;
static int ui;

static void *typist(void *p) {
	(void)p;
	char chunk[256];
	size_t n = 0;
	for (const char *s = script;; s++) {
		if (*s == '|' || !*s) {
			usleep(300000);
			lxk_tty_input(chunk, n);
			n = 0;
			if (!*s) break;
			continue;
		}
		if (*s == '\\' && s[1] == 'r') { chunk[n++] = '\r'; s++; }
		else if (*s == '\\' && s[1] == 'n') { chunk[n++] = '\n'; s++; }
		else if (*s == '\\' && s[1] == 'x' && s[2] && s[3]) { char h[3] = {s[2], s[3], 0}; chunk[n++] = (char)strtol(h, NULL, 16); s += 3; }
		else chunk[n++] = *s;
	}
	return NULL;
}

static void *reader(void *p) {
	(void)p;
	char in[4096], out[8192];
	ssize_t k;
	while ((k = read(ui, in, sizeof in)) > 0) {
		size_t o = lxk_tty_output(in, (size_t)k, out, sizeof out);
		fwrite(out, 1, o, stdout);
		fflush(stdout);
	}
	return NULL;
}

// Screenshots and input for the Phosh suite (test/phosh.sh), root process only.
//   LXKRUN_SIZE=WxH        display mode (default 1920x1080)
//   LXKRUN_SHOTS=DIR       latest.png every LXKRUN_SHOT_EVERY seconds (default 10) and final.png at the end
//   LXKRUN_INPUT=FILE      input script, followed as it grows. One command a line; coordinates are display pixels:
//       at N | sleep N                         seconds since start | from now
//       tap X Y | hold X Y MS | swipe X1 Y1 X2 Y2 [MS]     touchscreen
//       type TEXT | key [ctrl+|alt+|shift+|super+]NAME     US keyboard
//       click X Y | wheel X Y N                trackpad: click, scroll N notches (up: positive)
//       shot PATH                              the latest frame as PNG
//       mark TEXT                              logs the time since start and the number of frames shown so far
//       pids PATH                              "HOST GUEST" process ids, one pair a line
static struct { pthread_mutex_t m; int fd; uint32_t w, h, pitch, offset; long n; int off; } shot = {PTHREAD_MUTEX_INITIALIZER, -1, 0, 0, 0, 0, 0, 0};

static void shot_keep(int fd, uint32_t w, uint32_t h, uint32_t pitch, uint32_t offset) {
	pthread_mutex_lock(&shot.m);  // held while a shot is read: the flip's reply waits, the buffer is not redrawn
	shot.off = !w;
	if (!w) { pthread_mutex_unlock(&shot.m); return; }
	if (shot.fd >= 0) close(shot.fd);
	shot.fd = fcntl(fd, F_DUPFD_CLOEXEC, 100);
	shot.w = w, shot.h = h, shot.pitch = pitch, shot.offset = offset, shot.n++;
	pthread_mutex_unlock(&shot.m);
}

// PNG: rows filtered "Up", one fixed-Huffman deflate block with runs (distance 1 or 3): flat UI shrinks a lot.
struct png { uint8_t *p; size_t n; uint32_t bits; int nbits; };
static void bits(struct png *o, uint32_t v, int n) {  // LSB first
	o->bits |= v << o->nbits;
	for (o->nbits += n; o->nbits >= 8; o->nbits -= 8, o->bits >>= 8) o->p[o->n++] = (uint8_t)o->bits;
}
static void huff(struct png *o, int sym) {  // literal / length symbol, fixed code, sent MSB first
	int len = sym < 144 ? 8 : sym < 256 ? 9 : sym < 280 ? 7 : 8;
	uint32_t c = sym < 144 ? 0x30 + sym : sym < 256 ? 0x190 + sym - 144 : sym < 280 ? sym - 256 : 0xc0 + sym - 280, r = 0;
	for (int i = 0; i < len; i++) r |= (c >> i & 1) << (len - 1 - i);
	bits(o, r, len);
}
static void be32(struct png *o, uint32_t v) {
	for (int i = 24; i >= 0; i -= 8) o->p[o->n++] = (uint8_t)(v >> i);
}
static void chunk(FILE *f, const char *type, const uint8_t *d, size_t n) {
	static uint32_t tab[256];
	if (!tab[1])
		for (uint32_t i = 0; i < 256; i++) {
			uint32_t c = i;
			for (int k = 0; k < 8; k++) c = c & 1 ? 0xedb88320 ^ c >> 1 : c >> 1;
			tab[i] = c;
		}
	uint32_t crc = ~0u;
	for (int i = 0; i < 4; i++) crc = tab[(crc ^ (uint8_t)type[i]) & 255] ^ crc >> 8;
	for (size_t i = 0; i < n; i++) crc = tab[(crc ^ d[i]) & 255] ^ crc >> 8;
	uint8_t h[8];
	struct png o = {h, 0, 0, 0};
	be32(&o, (uint32_t)n);
	memcpy(h + 4, type, 4);
	fwrite(h, 1, 8, f);
	fwrite(d, 1, n, f);
	o.n = 0;
	be32(&o, ~crc);
	fwrite(h, 1, 4, f);
}
static void shot_write(const char *path) {
	pthread_mutex_lock(&shot.m);
	uint32_t w = shot.w, h = shot.h, pitch = shot.pitch;
	uint8_t *px = shot.fd >= 0 ? malloc((size_t)pitch * h) : NULL;
	if (px && pread(shot.fd, px, (size_t)pitch * h, shot.offset) != (ssize_t)((size_t)pitch * h)) free(px), px = NULL;
	if (px && shot.off) memset(px, 0, (size_t)pitch * h);
	long frame = shot.n;
	pthread_mutex_unlock(&shot.m);
	if (!px) { logf_("[lxkrun] shot %s: no frame", path); return; }
	size_t row = (size_t)w * 3 + 1, raw = row * h;
	uint8_t *d = malloc(raw);
	for (uint32_t y = 0; y < h; y++) {
		d[y * row] = 2;  // Up
		for (uint32_t x = 0; x < w; x++)
			for (int c = 0; c < 3; c++) {
				uint8_t v = px[(size_t)y * pitch + x * 4 + 2 - c];
				if (y) v = (uint8_t)(v - px[(size_t)(y - 1) * pitch + x * 4 + 2 - c]);
				d[y * row + 1 + x * 3 + c] = v;
			}
	}
	struct png o = {malloc(raw + raw / 8 + 64), 0, 0, 0};
	o.p[o.n++] = 0x78, o.p[o.n++] = 0x01;
	bits(&o, 3, 3);  // last block, fixed codes
	static const uint16_t base[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99,
	                                  115, 131, 163, 195, 227, 258};
	static const uint8_t extra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
	for (size_t i = 0; i < raw;) {
		size_t best = 0;
		int dist = 1;
		for (int k = 1; k <= 3; k += 2) {
			size_t l = 0;
			if (i >= (size_t)k)
				while (l < 258 && i + l < raw && d[i + l] == d[i + l - k]) l++;
			if (l > best) best = l, dist = k;
		}
		if (best < 3) { huff(&o, d[i++]); continue; }
		int c = 28;
		while (base[c] > best) c--;
		huff(&o, 257 + c);
		bits(&o, (uint32_t)(best - base[c]), extra[c]);
		bits(&o, dist == 1 ? 0 : 8, 5);  // distance code 0 or 2, bit-reversed
		i += best;
	}
	huff(&o, 256);
	bits(&o, 0, 7);
	uint32_t a = 1, b = 0;
	for (size_t i = 0; i < raw; i++) a = (a + d[i]) % 65521, b = (b + a) % 65521;
	be32(&o, b << 16 | a);
	FILE *f = fopen(path, "wb");
	if (f) {
		uint8_t hdr[13];
		struct png ih = {hdr, 0, 0, 0};
		be32(&ih, w), be32(&ih, h);
		memcpy(hdr + 8, "\x08\x02\0\0\0", 5);
		fwrite("\x89PNG\r\n\x1a\n", 1, 8, f);
		chunk(f, "IHDR", hdr, 13);
		chunk(f, "IDAT", o.p, o.n);
		chunk(f, "IEND", hdr, 0);
		fclose(f);
		logf_("[lxkrun] shot %s (frame %ld)", path, frame);
	} else logf_("[lxkrun] shot %s: %s", path, strerror(errno));
	free(px), free(d), free(o.p);
}

static void *shooter(void *p) {
	const char *dir = p, *e = getenv("LXKRUN_SHOT_EVERY");
	int every = e ? atoi(e) : 10;
	char path[1100];
	snprintf(path, sizeof path, "%s/latest.png", dir);
	for (;;) {
		sleep(every > 0 ? (unsigned)every : 10);
		shot_write(path);
	}
	return NULL;
}

static void ev(int dev, int type, int code, int value) { lxk_input_event(dev, type, code, value); }
static uint32_t disp_w = 1920, disp_h = 1080;
static void touch_at(int x, int y) {
	ev(2, 3, 0x35, (int)((long)x * 32767 / (disp_w - 1)));  // ABS_MT_POSITION_X
	ev(2, 3, 0x36, (int)((long)y * 32767 / (disp_h - 1)));
}
static double since_start(void) {
	static double t0;
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	double now = (double)t.tv_sec + (double)t.tv_nsec / 1e9;
	if (!t0) t0 = now;
	return now - t0;
}

static void pointer_at(int x, int y) {
	ev(1, 3, 0, (int)((long)x * 32767 / (disp_w - 1)));
	ev(1, 3, 1, (int)((long)y * 32767 / (disp_h - 1)));
	ev(1, 0, 0, 0);
	usleep(30000);
}

static void press_button(void) {
	ev(1, 1, 0x110, 1), ev(1, 0, 0, 0);
	usleep(60000);
	ev(1, 1, 0x110, 0), ev(1, 0, 0, 0);
}

static void write_pids(const char *path) {
	int pids[4096], n = proc_listallpids(pids, sizeof pids);
	FILE *f = fopen(path, "w");
	for (int i = 0; f && i < n; i++) {
		long g = lk_peerpid(pids[i]);
		if (g > 0) fprintf(f, "%d %ld\n", pids[i], g);
	}
	if (f) fclose(f);
}

static void swipe(int x1, int y1, int x2, int y2, int ms) {
	static int id;
	ev(2, 3, 0x2f, 0), ev(2, 3, 0x39, ++id & 0xffff);
	touch_at(x1, y1);
	ev(2, 1, 0x14a, 1), ev(2, 0, 0, 0);
	int steps = ms / 16 > 0 ? ms / 16 : 1;
	for (int i = 1; i <= steps; i++) {
		usleep((useconds_t)(ms * 1000 / steps));
		if (x1 == x2 && y1 == y2) continue;
		touch_at(x1 + (x2 - x1) * i / steps, y1 + (y2 - y1) * i / steps);
		ev(2, 0, 0, 0);
	}
	ev(2, 3, 0x39, -1), ev(2, 1, 0x14a, 0), ev(2, 0, 0, 0);
}

static void stroke(int code, int down) { ev(0, 1, code, down), ev(0, 0, 0, 0); }
static void press(int code, int shift) {
	if (shift) stroke(42, 1);
	stroke(code, 1), usleep(10000), stroke(code, 0);
	if (shift) stroke(42, 0);
	usleep(20000);
}
static void type_text(const char *s) {
	// keys of a US keyboard by keycode from 2: what they give without and with shift
	static const char *row[][2] = {{"1234567890-=", "!@#$%^&*()_+"}, {"qwertyuiop[]", "QWERTYUIOP{}"},
	                               {"asdfghjkl;'`", "ASDFGHJKL:\"~"}, {"\\zxcvbnm,./", "|ZXCVBNM<>?"}};
	static const int first[] = {2, 16, 30, 43};
	for (; *s; s++) {
		if (*s == ' ') { press(57, 0); continue; }
		for (int r = 0; r < 4; r++)
			for (int sh = 0; sh < 2; sh++) {
				const char *k = strchr(row[r][sh], *s);
				if (k) press(first[r] + (int)(k - row[r][sh]), sh);
			}
	}
}
static void key(char *name) {
	static const struct { const char *n; int c; } k[] = {{"Return", 28}, {"Tab", 15}, {"Escape", 1}, {"BackSpace", 14},
	    {"space", 57}, {"Up", 103}, {"Down", 108}, {"Left", 105}, {"Right", 106}, {"F4", 62}, {"ctrl", 29}, {"alt", 56},
	    {"power", 116}, {"volup", 115}, {"voldown", 114}, {"mute", 113}, {"brightup", 225}, {"brightdown", 224},
	    {"shift", 42}, {"super", 125}};
	int held[8], nh = 0, code = 0;
	for (char *t = strtok(name, "+"); t; t = strtok(NULL, "+")) {
		if (code && nh < 8) held[nh++] = code, stroke(code, 1);
		code = 0;
		for (size_t i = 0; i < sizeof k / sizeof *k; i++)
			if (!strcmp(t, k[i].n)) code = k[i].c;
		if (!code && strlen(t) == 1) {
			static const char *l = "qwertyuiop\0\0\0\0asdfghjkl\0\0\0\0\0zxcvbnm";
			for (int i = 0; i < 35; i++)
				if (l[i] == *t) code = 16 + i;
		}
	}
	if (code) press(code, 0);
	while (nh) stroke(held[--nh], 0);
}

static void *injector(void *p) {
	const char *path = p;
	struct timespec t0, t;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	FILE *f;
	while (!(f = fopen(path, "r"))) usleep(100000);
	char line[1024];
	size_t n = 0;
	for (;;) {
		int c = fgetc(f);
		if (c == EOF) { clearerr(f); usleep(100000); continue; }
		if (c != '\n') { if (n < sizeof line - 1) line[n++] = (char)c; continue; }
		line[n] = 0, n = 0;
		logf_("[lxkrun] input: %s", line);
		int x, y, x2, y2, ms = 300;
		double s;
		if (sscanf(line, "at %lf", &s) == 1) {
			for (;;) {
				clock_gettime(CLOCK_MONOTONIC, &t);
				if ((double)(t.tv_sec - t0.tv_sec) >= s) break;
				usleep(100000);
			}
		} else if (sscanf(line, "sleep %lf", &s) == 1) usleep((useconds_t)(s * 1e6));
		else if (sscanf(line, "tap %d %d", &x, &y) == 2) swipe(x, y, x, y, 80);
		else if (sscanf(line, "hold %d %d %d", &x, &y, &ms) == 3) swipe(x, y, x, y, ms);
		else if (sscanf(line, "swipe %d %d %d %d %d", &x, &y, &x2, &y2, &ms) >= 4) swipe(x, y, x2, y2, ms);
		else if (!strncmp(line, "type ", 5)) type_text(line + 5);
		else if (!strncmp(line, "key ", 4)) key(line + 4);
		else if (!strncmp(line, "shot ", 5)) shot_write(line + 5);
		else if (!strncmp(line, "mark ", 5)) logf_("[lxkrun] mark %s t=%.3f frames=%ld", line + 5, since_start(), shot.n);
		else if (!strncmp(line, "pids ", 5)) write_pids(line + 5);
		else if (sscanf(line, "click %d %d", &x, &y) == 2) pointer_at(x, y), press_button(), pointer_at(x, y);
		else if (sscanf(line, "wheel %d %d %d", &x, &y, &x2) == 3) {
			pointer_at(x, y);
			for (int i = 0; i < abs(x2); i++) ev(1, 2, 8, x2 > 0 ? 1 : -1), ev(1, 0, 0, 0), usleep(16000);
		}
		else logf_("[lxkrun] input: unknown command");
	}
	return NULL;
}

// Display: count frames; log the first, every 60th and (up to 30) those whose middle row changed, with a checksum
// of that row, its centre pixel and the pixel a quarter of the height above it (the test greps these). Also the
// zero-copy scanout texture the app presents (lx_mtl_scanout_texture): its centre pixel (must equal the file's) and
// how many distinct buffers were wrapped so far (a swapchain's few, not one per frame).
static void present(const struct lxk_config *cfg, int fd, uint32_t w, uint32_t h, uint32_t pitch, uint32_t format,
                    uint32_t offset) {
	(void)cfg;
	if (getenv("LXKRUN_SHOTS") || getenv("LXKRUN_INPUT")) shot_keep(fd, w, h, pitch, offset);
	if (!w) { logf_("[lxkrun] screen off at %.3f s", since_start()); return; }
	static void *seen[64];
	static int nseen;
	void *tex = lx_mtl_scanout_texture(NULL, fd, w, h, pitch, format, offset);
	int s = 0;
	while (s < nseen && seen[s] != tex) s++;
	if (tex && s == nseen && nseen < 64) seen[nseen++] = tex;  // by address: a freed one's reuse undercounts (fine for an upper bound)
	uint32_t texc = tex ? lx_mtl_pixel(tex, w / 2, h / 2) : 0;
	lx_mtl_release(tex);
	static int frames, changes;
	static uint32_t last;
	uint32_t sum = 0, row[4096];
	size_t n = w < 4096 ? w : 4096;
	int got = pread(fd, row, n * 4, (off_t)offset + (off_t)pitch * (h / 2)) == (ssize_t)(n * 4);
	if (got)
		for (size_t i = 0; i < n; i++) sum = sum * 31 + row[i];
	int changed = frames && sum != last && changes < 30;
	changes += changed;
	last = sum;
	if (frames++ % 60 && !changed) return;
	uint32_t up = 0;
	if (pread(fd, &up, 4, (off_t)offset + (off_t)pitch * (h / 4) + (off_t)(w / 2) * 4) != 4) up = 0;
	logf_("[lxkrun] present #%d %ux%u fmt %08x mid-row sum %08x centre %08x upper %08x tex %s%08x buffers %d at %.3f s", frames, w,
	      h, format, sum, got && n > w / 2 ? row[w / 2] : 0, up, tex ? "" : "none ", texc, nseen, since_start());
}

// GL for guest thunk libraries: $LXK_ANGLE = directory with ANGLE's libEGL.dylib + libGLESv2.dylib (macOS build).
// Forked children inherit the environment. Without it, guest GL calls fail (the gles test is skipped).
static void *egl_lib;
static void *(*egl_proc)(const char *);
static void *angle_proc(const char *name) {
	void *p = egl_proc(name);
	return p || strncmp(name, "egl", 3) ? p : dlsym(egl_lib, name);  // core EGL functions, if ANGLE does not list them
}
static void *(*angle_init(void))(const char *) {
	const char *dir = getenv("LXK_ANGLE");
	char path[1100];
	if (!dir) return NULL;
	snprintf(path, sizeof path, "%s/libEGL.dylib", dir);
	if (!(egl_lib = dlopen(path, RTLD_NOW | RTLD_LOCAL)) || !(egl_proc = dlsym(egl_lib, "eglGetProcAddress"))) {
		fprintf(stderr, "lxkrun: ANGLE: %s\n", dlerror());
		return NULL;
	}
	return angle_proc;
}

static int spawn_child(const struct lxk_config *cfg, int img, const int *fds, int nfds, int swfd, int kfd) {
	// Sources move to fds >= 2048 first, so no dup2 below overwrites a source that is needed later.
	int hi[LX_MAXFD + 3], n = 0, r;
	posix_spawn_file_actions_t fa;
	posix_spawnattr_t at;
	posix_spawn_file_actions_init(&fa);
	posix_spawnattr_init(&at);
	posix_spawnattr_setflags(&at, POSIX_SPAWN_CLOEXEC_DEFAULT);
	hi[n] = fcntl(img, F_DUPFD_CLOEXEC, 2048); posix_spawn_file_actions_adddup2(&fa, hi[n++], 3);
	hi[n] = fcntl(swfd, F_DUPFD_CLOEXEC, 2048); posix_spawn_file_actions_adddup2(&fa, hi[n++], 4);
	hi[n] = fcntl(kfd, F_DUPFD_CLOEXEC, 2048); posix_spawn_file_actions_adddup2(&fa, hi[n++], 5);
	posix_spawn_file_actions_adddup2(&fa, 2, 2);
	for (int i = 0; i < nfds; i++) {
		if (fds[i] < 0) continue;
		hi[n] = fcntl(fds[i], F_DUPFD_CLOEXEC, 2048);
		posix_spawn_file_actions_adddup2(&fa, hi[n++], 10 + i);
	}
	char nf[16], st[4];
	snprintf(nf, sizeof nf, "%d", nfds);
	snprintf(st, sizeof st, "%d", cfg->strace);
	char *argv[] = {self, "--fork-child", (char *)cfg->root, (char *)cfg->cache, nf, st, NULL};
	pid_t pid;
	r = posix_spawn(&pid, self, &fa, &at, argv, environ);
	while (n) close(hi[--n]);
	posix_spawn_file_actions_destroy(&fa);
	posix_spawnattr_destroy(&at);
	return r ? (int)lx_err(r) : pid;
}

int main(int argc, char **argv) {
	signal(SIGCHLD, SIG_IGN);  // guest processes report over pipes: host zombies would only fill the process table
	uint32_t sl = sizeof self;
	if (_NSGetExecutablePath(self, &sl)) return 2;
	static struct lx_signer adhoc_;
	adhoc_.ident = "fairyland.lx";
	if (argc == 4 && !strcmp(argv[1], "--untar")) {
		char err[256];
		int fd = open(argv[2], O_RDONLY), n = fd < 0 ? -1 : lx_untar(fd, argv[3], err, sizeof err);
		if (n < 0) fprintf(stderr, "lxkrun: %s: %s\n", argv[2], fd < 0 ? strerror(errno) : err);
		return n < 0;
	}
	if (argc == 6 && !strcmp(argv[1], "--fork-child")) {
		struct lxk_config cfg = {.root = argv[2], .cache = argv[3], .strace = atoi(argv[5]), .log = logf_,
		                         .signer = &adhoc_, .spawn = spawn_child, .gl_proc = angle_init()};
		int nfds = atoi(argv[4]), fds[LX_MAXFD];
		for (int i = 0; i < nfds && i < LX_MAXFD; i++) fds[i] = fcntl(10 + i, F_GETFD) < 0 ? -1 : 10 + i;
		int st = lxk_fork_child(&cfg, 3, fds, nfds, 4, 5);
		return st < 0 ? 128 + (st <= -1000 ? -1000 - st : 1) : st;
	}
	int strace = argc > 1 && !strcmp(argv[1], "-s");
	if (strace) argv++, argc--;
	if (argc > 2 && !strcmp(argv[1], "-T")) { script = argv[2]; argv += 2; argc -= 2; }
	if (argc < 4) { fprintf(stderr, "usage: lxkrun [-s] ROOT CACHE GUEST_PATH [ARGS...]\n"); return 2; }
	mkdir(argv[2], 0755);
	static struct lx_signer adhoc;  // sign == NULL: ad-hoc
	adhoc.ident = "fairyland.lx";
	struct lxk_config cfg = {.root = argv[1], .cache = argv[2], .strace = strace, .log = logf_, .signer = &adhoc,
	                         .spawn = spawn_child, .present = present, .gl_proc = angle_init(),
	                         .audio_start = sink_start, .audio_stop = sink_stop};
	char *envp[] = {"PATH=/usr/sbin:/usr/bin:/sbin:/bin", "HOME=/root", "TERM=xterm-256color", "LANG=C.UTF-8", NULL};
	pthread_t th[2];
	if (script) {
		int g;
		ui = lxk_tty_create(&g);
		cfg.stdio[0] = cfg.stdio[1] = cfg.stdio[2] = g;
		cfg.stdio_tty = 7;
		pthread_create(&th[0], NULL, reader, NULL);
		pthread_create(&th[1], NULL, typist, NULL);
	}
	cfg.jit_mib = getenv("LXK_JIT") ? atoi(getenv("LXK_JIT")) : 0;  // JIT mode: window MiB
	const char *size = getenv("LXKRUN_SIZE"), *shots = getenv("LXKRUN_SHOTS"), *input = getenv("LXKRUN_INPUT");
	if (size && sscanf(size, "%ux%u", &disp_w, &disp_h) == 2) lx_drm_set_size(disp_w, disp_h);
	since_start();
	pthread_t ui_th;
	if (shots) pthread_create(&ui_th, NULL, shooter, (void *)shots);
	if (input) pthread_create(&ui_th, NULL, injector, (void *)input);
	int st = lxk_run(&cfg, argv + 3, envp);
	if (shots) {
		char last[1100];
		snprintf(last, sizeof last, "%s/final.png", shots);
		shot_write(last);
	}
	if (script) { usleep(200000); fflush(stdout); }
	if (st < 0) fprintf(stderr, "lxkrun: guest status %d\n", st);
	return st < 0 ? 128 + (st <= -1000 ? -1000 - st : 1) : st;
}

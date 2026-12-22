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
#include "sndsink.h"

extern char **environ;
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

// Display: count frames; log the first, every 60th and (up to 30) those whose middle row changed, with a checksum
// of that row, its centre pixel and the pixel a quarter of the height above it (the test greps these). Also the
// zero-copy scanout texture the app presents (lx_mtl_scanout_texture): its centre pixel (must equal the file's) and
// how many distinct buffers were wrapped so far (a swapchain's few, not one per frame).
static void present(const struct lxk_config *cfg, int fd, uint32_t w, uint32_t h, uint32_t pitch, uint32_t format,
                    uint32_t offset) {
	(void)cfg;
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
	logf_("[lxkrun] present #%d %ux%u fmt %08x mid-row sum %08x centre %08x upper %08x tex %s%08x buffers %d", frames, w,
	      h, format, sum, got && n > w / 2 ? row[w / 2] : 0, up, tex ? "" : "none ", texc, nseen);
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
	int st = lxk_run(&cfg, argv + 3, envp);
	if (script) { usleep(200000); fflush(stdout); }
	if (st < 0) fprintf(stderr, "lxkrun: guest status %d\n", st);
	return st < 0 ? 128 + (st <= -1000 ? -1000 - st : 1) : st;
}

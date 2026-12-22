// M2 on device: lxk runs converted Alpine busybox commands. Documents/root-ios.tar (pushed by devloop, built by
// rootfs/mkroot.sh) is extracted to Library/fairyland/root when it changes; signed wrappers are cached in
// Library/fairyland/cache. Each command's stdout/stderr is captured into a file and checked against a regex.
#include "spikes.h"
#include "run.h"
#include "lxk.h"
#include "macho.h"
#include "untar.h"
#include <dirent.h>
#include <fcntl.h>
#include <ftw.h>
#include <regex.h>
#include <stdio.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <termios.h>
#include <errno.h>
#include <dlfcn.h>
#include <EGL/egl.h>

static int rm_one(const char *p, const struct stat *st, int type, struct FTW *f) { (void)st; (void)type; (void)f; return remove(p); }

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

int lxproc_spawn(const struct lxk_config *cfg, int img, const int *fds, int nfds, int swfd, int kfd);
void lxproc_host_init(const char *lib, const char *docs);
int lxproc_ext_fetch(void *context, int job, int *img, int *status, int *kfd, int *fds, int *nfds);

// Guest GL/EGL thunks (gfx/thunk) get ANGLE's functions by name through eglGetProcAddress (S9: in an extension a
// direct gl* import binds to the other embedded libGLESv2 copy); core EGL functions also via dlsym if ANGLE omits them.
static void *gl_proc(const char *name) {
	void *p = (void *)eglGetProcAddress(name);
	return p || strncmp(name, "egl", 3) ? p : dlsym(RTLD_DEFAULT, name);
}

// Documents/strace switches syscall logging: on if present and not starting with '0' (pushing "0" turns it off
// without deleting anything on the device)
static int flag_on(const char *path) {
	int fd = open(path, O_RDONLY);
	if (fd < 0) return 0;
	char c = '1';
	if (read(fd, &c, 1) < 0) c = '1';
	close(fd);
	return c >= '1' && c <= '9' ? c - '0' : c != '0';  // 2: strace logs only memory calls (see lxk.c)
}

static void copy_file(const char *src, const char *dst) {
	int sf = open(src, O_RDONLY);
	if (sf < 0) return;
	int df = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0755);
	char cb[65536];
	ssize_t n;
	while (df >= 0 && (n = read(sf, cb, sizeof cb)) > 0) if (write(df, cb, (size_t)n) != n) break;
	if (df >= 0) close(df);
	close(sf);
}

// Extracts Documents/root-ios.tar into Library/fairyland/root when the tar is newer than the last extraction.
static int prepare_root(spike_log_fn log, const char *docs, const char *lib, char *root, char *cache) {
	char tar[1024], stamp[1024], tmp[1024], err[256];
	snprintf(tar, sizeof tar, "%s/root-ios.tar", docs);
	snprintf(root, 1024, "%s/fairyland/root", lib);
	snprintf(cache, 1024, "%s/fairyland/cache", lib);
	snprintf(stamp, sizeof stamp, "%s/fairyland/root.stamp", lib);
	snprintf(tmp, sizeof tmp, "%s/fairyland", lib);
	mkdir(tmp, 0755);
	mkdir(cache, 0755);
	// stamp holds the extracted tar's size and mtime: any other tar (pushed with an older mtime too) re-extracts
	struct stat ts;
	char want[64] = "", have[64] = "";
	if (!stat(tar, &ts)) snprintf(want, sizeof want, "%lld %lld", (long long)ts.st_size, (long long)ts.st_mtime);
	int sfd = open(stamp, O_RDONLY);
	if (sfd >= 0) { if (read(sfd, have, sizeof have - 1) < 0) have[0] = 0; close(sfd); }
	if (want[0] && strcmp(want, have)) {
		double t0 = now();
		nftw(root, rm_one, 32, FTW_DEPTH | FTW_PHYS);
		int fd = open(tar, O_RDONLY);
		int n = lx_untar(fd, root, err, sizeof err);
		close(fd);
		if (n < 0) { log("FAIL untar: %s", err); return -1; }
		sfd = open(stamp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
		if (sfd >= 0) { if (write(sfd, want, strlen(want)) < 0) log("stamp write failed"); close(sfd); }
		log("extracted %d files in %.1f s", n, now() - t0);
	}
	// Documents/lxtest/* (pushed by devloop) go to /opt/lxtest: new test files without re-extracting the rootfs,
	// which would wipe what the user installed with apk
	snprintf(tmp, sizeof tmp, "%s/lxtest", docs);
	mkdir(tmp, 0755);  // AFC cannot create it
	DIR *d = opendir(tmp);
	for (struct dirent *e; d && (e = readdir(d));) {
		if (e->d_name[0] == '.') continue;
		char src[1300], dst[1300];
		snprintf(src, sizeof src, "%s/%s", tmp, e->d_name);
		snprintf(dst, sizeof dst, "%s/opt/lxtest/%s", root, e->d_name);
		copy_file(src, dst);
	}
	if (d) closedir(d);
	return 0;
}

// Runs one guest command with its stdout/stderr captured into buf (Library/fairyland/out.txt); returns lxk_run's status.
static int run_captured(const struct lxk_config *cfg, char *const argv[], char *const envp[], const char *lib, char *buf,
                        size_t cap, double *dt) {
	char out[1024];
	snprintf(out, sizeof out, "%s/fairyland/out.txt", lib);
	int o = open(out, O_RDWR | O_CREAT | O_TRUNC, 0644), s1 = dup(1), s2 = dup(2);
	fflush(stdout); fflush(stderr);
	dup2(o, 1); dup2(o, 2);
	double t0 = now();
	int st = lxk_run(cfg, argv, envp);
	*dt = now() - t0;
	dup2(s1, 1); dup2(s2, 2); close(s1); close(s2);
	ssize_t k = pread(o, buf, cap - 1, 0);
	close(o);
	buf[k > 0 ? k : 0] = 0;
	return st;
}

// JIT: lxk JIT mode (docs/JIT.md phases 2, 3) runs /opt/lxtest/jit, then luajit if installed, with a 64 MiB window. lxk logs "JIT WAITING who=lxk
// pid=N" and waits 60 s for spikes/jit/jitbroker.py (spikes/jit/run_jit.sh attaches it).
void spike_jit(spike_log_fn log, const struct spike_signer *ss, const char *docs, const char *lib) {
	char root[1024], cache[1024], buf[8192];
	if (prepare_root(log, docs, lib, root, cache)) return;
	struct lx_signer s;
	memcpy(&s, ss, sizeof s);
	lxproc_host_init(lib, docs);
	struct lxk_config cfg = {.root = root, .cache = cache, .log = log, .signer = &s, .spawn = lxproc_spawn, .jit_mib = 64};
	// via sh: an unconverted test (pushed to Documents/lxtest) is converted when it is exec'd; exec keeps this process
	char *envp[] = {"PATH=/usr/bin:/bin", "HOME=/root", NULL}, *argv[] = {"/bin/sh", "-c", "exec /opt/lxtest/jit", NULL};
	double dt;
	int st = run_captured(&cfg, argv, envp, lib, buf, sizeof buf, &dt);
	log("JIT %s /opt/lxtest/jit (status %d, %.0f ms)", st == 0 && strstr(buf, "jit ok") ? "PASS" : "FAIL", st, dt * 1000);
	log("   out: %.4000s", buf);
	// phase 3 (docs/JIT.md §3.7): LuaJIT with its JIT, when the guest has it (`apk add luajit`); this host process keeps its window
	char lj[1200];
	snprintf(lj, sizeof lj, "%s/usr/bin/luajit", root);
	if (!faccessat(AT_FDCWD, lj, F_OK, AT_SYMLINK_NOFOLLOW)) {  // may be a symlink into the guest root
		static char script[] = "local s = 0 for i = 1, 1e7 do s = s + i % 7 end "
		                       "local n = 0 while require('jit.util').traceinfo(n + 1) do n = n + 1 end "
		                       "print('luajit', s, jit.status() and 'on' or 'off', 'traces', n) "
		                       "local f = io.open('/proc/self/status') for l in f:lines() do if l:match('^LxkJit') then print(l) end end";
		char *la[] = {"/bin/sh", "-c", "exec /usr/bin/luajit -e \"$0\"", script, NULL};
		st = run_captured(&cfg, la, envp, lib, buf, sizeof buf, &dt);
		log("JIT luajit %s (status %d, %.0f ms)", st == 0 && strstr(buf, "luajit\t29999997\ton\ttraces") && !strstr(buf, "traces\t0") ? "PASS" : "FAIL",
		    st, dt * 1000);
		log("   out: %.4000s", buf);
	} else log("JIT luajit: not in the guest (apk add luajit), skipped");
	log("JIT done");
}

void spike_m2(spike_log_fn log, const struct spike_signer *ss, const char *docs, const char *lib) {
	char root[1024], cache[1024], tmp[1024];
	(void)tmp;
	if (prepare_root(log, docs, lib, root, cache)) return;
	struct lx_signer s;
	_Static_assert(sizeof(struct lx_signer) == sizeof(struct spike_signer), "signer layout");
	memcpy(&s, ss, sizeof s);
	lxproc_host_init(lib, docs);
	struct lxk_config cfg = {.root = root, .cache = cache, .strace = 0, .log = log, .signer = &s, .spawn = lxproc_spawn,
	                         .present = spike_display_present, .gl_proc = gl_proc,
	                         .audio_start = spike_audio_start, .audio_stop = spike_audio_stop};
	char *envp[] = {"PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin", "HOME=/root", "TERM=xterm-256color", "LANG=C.UTF-8", NULL};
	static const struct { const char *want, *argv[8]; } T[] = {
		{"^hello lxk$", {"/bin/busybox", "echo", "hello", "lxk"}},
		{"^Linux fairyland .*aarch64", {"/bin/uname", "-a"}},
		{"^3\\.25", {"/bin/cat", "/etc/alpine-release"}},
		{"alpine-release", {"/bin/ls", "/etc"}},
		{"root +root.*passwd", {"/bin/ls", "-l", "/etc/passwd"}},
		{"^42$", {"/bin/sh", "-c", "echo $((6*7))"}},
		{"^[0-9]+ /etc/passwd$", {"/usr/bin/wc", "-l", "/etc/passwd"}},
		{"^/etc$", {"/bin/sh", "-c", "cd /etc && pwd"}},
		{"NAME=\"Alpine Linux\"", {"/bin/grep", "NAME", "/etc/os-release"}},
		{"^$", {"/bin/mkdir", "-p", "/tmp/x"}},
		{"^a b c$", {"/bin/sh", "-c", "echo a > /tmp/x/f; echo b >> /tmp/x/f; echo c >> /tmp/x/f; set --; "
		                              "while read l; do set -- \"$@\" $l; done < /tmp/x/f; echo \"$@\""}},
		{"^f$", {"/bin/ls", "/tmp/x"}},
		{"^[0-9a-f]{64}  /bin/busybox$", {"/usr/bin/sha256sum", "/bin/busybox"}},
		{"^threads ok 160000 rounds 1000 timedwait ETIMEDOUT$", {"/opt/lxtest/threads"}},
		{"^signals ok$", {"/opt/lxtest/signals"}},
		{"^net ok$", {"/opt/lxtest/net"}},
		{"^pty ok$", {"/opt/lxtest/pty"}},
		{"^drm ok ", {"/opt/lxtest/drm"}},
		{"^input ok$", {"/opt/lxtest/input"}},
		{"^events ok$", {"/opt/lxtest/events"}},
		{"^inotify ok$", {"/opt/lxtest/inotify"}},
		{"^spalign ok$", {"/opt/lxtest/spalign"}},
		{"^forkmem ok$", {"/opt/lxtest/forkmem"}},
		{"^procfs ok$", {"/opt/lxtest/procfs"}},
		{"^gles ok", {"/opt/lxtest/gles"}},
		{"^apk-tools ", {"/sbin/apk", "--version"}},
		{"^x18 42 svc ok$", {"/bin/sh", "-c", "gunzip -c /opt/lxtest/raw-conv.gz > /tmp/raw-conv && chmod +x /tmp/raw-conv && /tmp/raw-conv"}},
		{"^script /tmp/s.sh arg$", {"/bin/sh", "-c", "printf '#!/bin/sh -e\\necho script $0 $1\\n' > /tmp/s.sh; chmod +x /tmp/s.sh; env /tmp/s.sh arg"}},
		{"^Example Domain$", {"/bin/sh", "-c", "wget -q -O - http://example.com/ | grep -o 'Example Domain' | head -1"}},
		{"^Model\t+: Apple", {"/bin/grep", "-E", "^(processor|Features|CPU part|Model)", "/proc/cpuinfo"}},
		{"^Mem:", {"/usr/bin/free", "-m"}},
		{"^execd$", {"/bin/sh", "-c", "exec /bin/echo execd"}},
		// processes: each external command from sh is an extension process (vfork+exec / fork)
		{"^rc=3$", {"/bin/sh", "-c", "/bin/sh -c 'exit 3'; echo rc=$?"}},
		{"^sub=hi$", {"/bin/sh", "-c", "x=$(/bin/echo hi); echo sub=$x"}},
		{"^[0-9]+$", {"/bin/sh", "-c", "ls /etc | wc -l"}},
		{"^ok 1 2$", {"/bin/sh", "-c", "(echo ok; echo 1) | (read a; read b; echo $a $b 2)"}},
	};
	int pass = 0, total = (int)(sizeof T / sizeof *T);
	for (int i = 0; i < total; i++) {
		char buf[8192];
		double dt;
		int st = run_captured(&cfg, (char *const *)T[i].argv, envp, lib, buf, sizeof buf, &dt);
		regex_t re;
		regcomp(&re, T[i].want, REG_EXTENDED | REG_NEWLINE | REG_NOSUB);
		int ok = st == 0 && !regexec(&re, buf, 0, NULL, 0);
		regfree(&re);
		pass += ok;
		char cmd[256] = "";
		for (int j = 0; T[i].argv[j]; j++) snprintf(cmd + strlen(cmd), sizeof cmd - strlen(cmd), "%s ", T[i].argv[j]);
		log("M2 %s %s(status %d, %.0f ms)", ok ? "PASS" : "FAIL", cmd, st, dt * 1000);
		if (!ok || i < 2 || strstr(cmd, "/proc") || strstr(cmd, "free")) log("   out: %.4000s", buf);
	}
	log("M2 %d/%d passed -> %s", pass, total, pass == total ? "PASS" : "FAIL");
}

// ---- BENCH: the same benchmark as native iOS code and as a Linux guest under lxk ----

int bench_main(void (*e)(const char *));  // lxbench.c (runtime/lxk/test/guest/bench.c, BENCH_NATIVE)
static spike_log_fn bench_log;
static void bench_native_line(const char *s) { bench_log("native %s", s); }

void spike_bench(spike_log_fn log, const struct spike_signer *ss, const char *docs, const char *lib) {
	char root[1024], cache[1024];
	if (prepare_root(log, docs, lib, root, cache)) return;
	struct lx_signer s;
	memcpy(&s, ss, sizeof s);
	lxproc_host_init(lib, docs);
#ifdef __OPTIMIZE__
	log("BENCH native code built optimized");
#else
	log("BENCH native code built WITHOUT optimization: numbers are not comparable");
#endif
	bench_log = log;
	bench_main(bench_native_line);
	char dflag[1100];
	snprintf(dflag, sizeof dflag, "%s/strace", docs);
	struct lxk_config cfg = {.root = root, .cache = cache, .log = log, .signer = &s, .spawn = lxproc_spawn,
	                         .strace = flag_on(dflag), .gl_proc = gl_proc};
	char *envp[] = {"PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin", "HOME=/root", NULL};
	char *argv[] = {"/opt/lxtest/bench", NULL};
	char src[1100], dst[1100];  // Documents/bench (pushed by devloop) replaces the rootfs copy, rootfs untouched
	snprintf(src, sizeof src, "%s/bench", docs);
	snprintf(dst, sizeof dst, "%s/opt/lxtest/bench", root);
	copy_file(src, dst);
	char out[1024];
	snprintf(out, sizeof out, "%s/fairyland/out.txt", lib);
	int o = open(out, O_RDWR | O_CREAT | O_TRUNC, 0644), s1 = dup(1), s2 = dup(2);
	fflush(stdout); fflush(stderr);
	dup2(o, 1); dup2(o, 2);
	int st = lxk_run(&cfg, argv, envp);
	dup2(s1, 1); dup2(s2, 2); close(s1); close(s2);
	char buf[8192] = "";
	ssize_t k = pread(o, buf, sizeof buf - 1, 0);
	close(o);
	buf[k > 0 ? k : 0] = 0;
	for (char *l = strtok(buf, "\n"); l; l = strtok(NULL, "\n")) log("lxk    %s", l);
	log("BENCH done (guest status %d)", st);
}

// ---- lxk processes on iOS (lxproc.m) ----

static struct { int img, status, kfd, nfds, fds[LX_MAXFD]; char lib[1024]; } child;

// Extension side, before run(SPIKE_LXCHILD): fetch the job from the app. 0 = ok.
int spike_lxchild_recycle(void) { return lxk_child_recycle(); }

int spike_lxchild_prepare(void *context, int job, const char *lib) {
	snprintf(child.lib, sizeof child.lib, "%s", lib);
	return lxproc_ext_fetch(context, job, &child.img, &child.status, &child.kfd, child.fds, &child.nfds);
}

static void *child_main(void *p) {
	lxk_fork_child(p, child.img, child.fds, child.nfds, child.status, child.kfd);
	return NULL;
}

void spike_lxchild(spike_log_fn log, const struct spike_signer *ss) {
	char root[1100], cache[1100];
	snprintf(root, sizeof root, "%s/fairyland/root", child.lib);
	snprintf(cache, sizeof cache, "%s/fairyland/cache", child.lib);
	struct lx_signer s;
	memcpy(&s, ss, sizeof s);
	char ecache[1100];  // our own container: extensions map code only from there
	snprintf(ecache, sizeof ecache, "%s/Library/Caches/fairyland-lxw", getenv("HOME") ? getenv("HOME") : "/tmp");
	mkdir(ecache, 0755);
	static struct lxk_config cfg;
	char flag[1100];
	snprintf(flag, sizeof flag, "%s/../strace", cache);
	cfg = (struct lxk_config){.root = root, .cache = cache, .exec_cache = ecache, .log = log, .signer = &s,
	                          .strace = flag_on(flag),
	                          .spawn = lxproc_spawn, .gl_proc = gl_proc};
	// A plain pthread, not the GCD worker this request runs on: pthread_kill (lxk's signal kick) is refused for
	// workqueue threads, so a guest there could not be interrupted by signals.
	pthread_t th;
	pthread_attr_t at;
	pthread_attr_init(&at);
	pthread_attr_setstacksize(&at, 8 << 20);
	pthread_create(&th, &at, child_main, &cfg);
	pthread_attr_destroy(&at);
	pthread_join(th, NULL);
}

// ---- Terminal: interactive /bin/sh -l on the lxk tty, restarted when it exits ----
static int term_ui = -1, term_guest = -1;

int spike_term_open(void) {
	if (term_ui < 0) term_ui = lxk_tty_create(&term_guest);
	return term_ui;
}
void spike_term_input(const char *b, size_t n) { lxk_tty_input(b, n); }
size_t spike_term_output(const char *in, size_t n, char *out, size_t cap) { return lxk_tty_output(in, n, out, cap); }
void spike_term_resize(int rows, int cols) { lxk_tty_resize(rows, cols); }

void spike_term(spike_log_fn log, const struct spike_signer *ss, const char *docs, const char *lib) {
	char root[1024], cache[1024];
	if (prepare_root(log, docs, lib, root, cache)) return;
	lxproc_host_init(lib, docs);
	spike_term_open();
	struct lx_signer s;
	memcpy(&s, ss, sizeof s);
	// Documents/strace present: log every syscall, in the terminal and (via cache/../strace) its child processes
	char flag[1100], dflag[1100];
	snprintf(flag, sizeof flag, "%s/../strace", cache);
	snprintf(dflag, sizeof dflag, "%s/strace", docs);
	int st = flag_on(dflag);
	if (st) {  // children read the same level from it
		int fd = open(flag, O_CREAT | O_TRUNC | O_WRONLY, 0644);
		if (fd >= 0) { char c = (char)('0' + st); (void)!write(fd, &c, 1); close(fd); }
	} else unlink(flag);
	struct lxk_config cfg = {.root = root, .cache = cache, .strace = st, .log = log, .signer = &s,
	                         .stdio = {term_guest, term_guest, term_guest}, .stdio_tty = 7, .spawn = lxproc_spawn,
	                         .present = spike_display_present, .gl_proc = gl_proc,
	                         .audio_start = spike_audio_start, .audio_stop = spike_audio_stop};
	spike_display_init();  // the guest's DRM mode = this window's size in pixels
	char *envp[] = {"PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin", "HOME=/root", "TERM=xterm-256color", "LANG=C.UTF-8",
	                "USER=root", "LOGNAME=root", "SHELL=/bin/sh", NULL};
	char *argv[] = {"/bin/sh", "-l", NULL};
	for (;;) {
		log("terminal: starting /bin/sh -l");
		int st = lxk_run(&cfg, argv, envp);
		char msg[96];
		int n = snprintf(msg, sizeof msg, "\n[sh exited with status %d; restarting]\n", st);
		(void)!write(term_guest, msg, (size_t)n);
		sleep(1);
	}
}

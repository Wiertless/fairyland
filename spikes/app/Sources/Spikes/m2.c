// M2 on device: lxk runs converted Alpine busybox commands. Documents/root-ios.tar (pushed by devloop, built by
// rootfs/mkroot.sh) is extracted to Library/fairyland/root when it changes; signed wrappers are cached in
// Library/fairyland/cache. Each command's stdout/stderr is captured into a file and checked against a regex.
#include "spikes.h"
#include "lxk.h"
#include "macho.h"
#include "untar.h"
#include <fcntl.h>
#include <ftw.h>
#include <regex.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <util.h>
#include <termios.h>
#include <errno.h>

static int rm_one(const char *p, const struct stat *st, int type, struct FTW *f) { (void)st; (void)type; (void)f; return remove(p); }

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

void spike_m2(spike_log_fn log, const struct spike_signer *ss, const char *docs, const char *lib) {
	char tar[1024], root[1024], cache[1024], stamp[1024], tmp[1024], err[256];
	snprintf(tar, sizeof tar, "%s/root-ios.tar", docs);
	snprintf(root, sizeof root, "%s/fairyland/root", lib);
	snprintf(cache, sizeof cache, "%s/fairyland/cache", lib);
	snprintf(stamp, sizeof stamp, "%s/fairyland/root.stamp", lib);
	snprintf(tmp, sizeof tmp, "%s/fairyland", lib);
	mkdir(tmp, 0755);
	mkdir(cache, 0755);
	struct stat ts, ss_;
	if (!stat(tar, &ts) && (stat(stamp, &ss_) || ss_.st_mtime < ts.st_mtime)) {
		double t0 = now();
		nftw(root, rm_one, 32, FTW_DEPTH | FTW_PHYS);
		int fd = open(tar, O_RDONLY);
		int n = lx_untar(fd, root, err, sizeof err);
		close(fd);
		if (n < 0) { log("M2 FAIL untar: %s", err); return; }
		close(open(stamp, O_WRONLY | O_CREAT | O_TRUNC, 0644));
		log("M2 extracted %d files in %.1f s", n, now() - t0);
	}
	{  // [probe] host pty inside the iOS sandbox?
		int mfd = -1, sfd = -1;
		char nm[128] = "";
		int r = openpty(&mfd, &sfd, nm, NULL, NULL);
		struct termios tio;
		log("M2 probe openpty -> %d (%s) name %s isatty %d tcgetattr %d", r, r ? strerror(errno) : "ok", nm,
		    r ? -1 : isatty(sfd), r ? -1 : tcgetattr(sfd, &tio));
		if (!r) {
			write(mfd, "hi\n", 3);
			char b[16] = "";
			ssize_t k = read(sfd, b, sizeof b - 1);
			log("M2 probe pty slave read %zd \"%.*s\"", k, (int)(k > 0 ? k - 1 : 0), b);
			close(mfd); close(sfd);
		}
	}
	struct lx_signer s;
	_Static_assert(sizeof(struct lx_signer) == sizeof(struct spike_signer), "signer layout");
	memcpy(&s, ss, sizeof s);
	struct lxk_config cfg = {.root = root, .cache = cache, .strace = 0, .log = log, .signer = &s};
	char *envp[] = {"PATH=/usr/sbin:/usr/bin:/sbin:/bin", "HOME=/root", "TERM=xterm-256color", "LANG=C.UTF-8", NULL};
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
		{"^Model\t+: Apple", {"/bin/grep", "-E", "^(processor|Features|CPU part|Model)", "/proc/cpuinfo"}},
		{"^Mem:", {"/usr/bin/free", "-m"}},
		{"^execd$", {"/bin/sh", "-c", "exec /bin/echo execd"}},
	};
	int pass = 0, total = (int)(sizeof T / sizeof *T);
	char out[1024];
	snprintf(out, sizeof out, "%s/fairyland/out.txt", lib);
	for (int i = 0; i < total; i++) {
		int o = open(out, O_RDWR | O_CREAT | O_TRUNC, 0644), s1 = dup(1), s2 = dup(2);
		fflush(stdout); fflush(stderr);
		dup2(o, 1); dup2(o, 2);
		double t0 = now();
		int st = lxk_run(&cfg, (char *const *)T[i].argv, envp);
		double dt = now() - t0;
		dup2(s1, 1); dup2(s2, 2); close(s1); close(s2);
		char buf[8192] = "";
		ssize_t k = pread(o, buf, sizeof buf - 1, 0);
		close(o);
		buf[k > 0 ? k : 0] = 0;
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

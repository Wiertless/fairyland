// Runs a list of tests one after another, the same way in an lxk guest and on a real Linux (in a container of its own,
// as pid 1). Usage: ltprun [-t SECONDS] [VAR=VALUE...] LIST OUT
// LIST: "name command args..." lines, LTP's runtest format. Each test gets a session and a temporary directory of its own
// and a hard time limit; afterwards nothing of it is left (processes, System V objects, mounts, files).
// OUT/results: a line per test, tab separated: name, status (exit code, sigN or hang), checks passed, failed, broken,
// skipped, seconds, and the first messages that say why it did not pass. OUT/now names the test being run, for whoever
// finds this system dead. OUT/log/NAME keeps the output of a test that did not pass.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/mount.h>
#include <sys/msg.h>
#include <sys/prctl.h>
#include <sys/sem.h>
#include <sys/shm.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define TMP "/tmp/ltp"
static int alone;  // every other process here belongs to a test

static double now(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}
static void nap(long ms) { nanosleep(&(struct timespec){ms / 1000, ms % 1000 * 1000000}, NULL); }

static int rm_one(const char *p, const struct stat *st, int type, struct FTW *f) {
	(void)st, (void)type, (void)f;
	return remove(p), 0;
}
static int open_dirs(const char *p, const struct stat *st, int type, struct FTW *f) {  // tests take their own rights away
	(void)f;
	if (type == FTW_D || type == FTW_DNR) chmod(p, st->st_mode | 0700);
	return 0;
}

static void clean(const char *dir) {
	char l[1024], a[512], m[512];
	for (int again = 1; again;) {  // mounts below dir, the newest first
		FILE *f = fopen("/proc/mounts", "r");
		again = 0;
		char last[512] = "";
		while (f && fgets(l, sizeof l, f))
			if (sscanf(l, "%511s %511s", a, m) == 2 && !strncmp(m, TMP "/", strlen(TMP) + 1)) strcpy(last, m);
		if (f) fclose(f);
		if (*last) again = !umount2(last, MNT_DETACH);
	}
	static const char *const ipc[] = {"/proc/sysvipc/shm", "/proc/sysvipc/sem", "/proc/sysvipc/msg"};
	for (int k = 0; k < 3 && alone; k++) {
		FILE *f = fopen(ipc[k], "r");
		int key, id;
		while (f && fgets(l, sizeof l, f))
			if (sscanf(l, "%d %d", &key, &id) == 2) k == 0 ? shmctl(id, IPC_RMID, NULL) : k == 1 ? semctl(id, 0, IPC_RMID) : msgctl(id, IPC_RMID, NULL);
		if (f) fclose(f);
	}
	DIR *d = opendir("/dev/shm");
	for (struct dirent *e; d && (e = readdir(d));)
		if (!strncmp(e->d_name, "ltp_", 4)) unlinkat(dirfd(d), e->d_name, 0);
	if (d) closedir(d);
	nftw(dir, open_dirs, 16, FTW_PHYS);
	nftw(dir, rm_one, 16, FTW_PHYS | FTW_DEPTH);
}

// Ends everything the test left. Orphans come here (subreaper, or pid 1).
static void reap(pid_t session) {
	for (int i = 0; i < 400; i++) {
		if (alone) kill(-1, SIGKILL);
		kill(-session, SIGKILL);
		pid_t p;
		while ((p = waitpid(-1, NULL, WNOHANG | __WALL)) > 0) {}
		if (p < 0 && errno == ECHILD && (!alone || kill(-1, 0))) return;
		nap(i < 20 ? 1 : 10);
	}
}

static void start(const char *cmd, const char *dir, const char *log) {
	sigset_t none;
	sigemptyset(&none);
	sigprocmask(SIG_SETMASK, &none, NULL);
	for (int s = 1; s < 65; s++) signal(s, SIG_DFL);
	setsid();
	int in = open("/dev/null", O_RDONLY), out = open(log, O_WRONLY | O_CREAT | O_TRUNC | O_APPEND, 0666);
	dup2(in, 0), dup2(out, 1), dup2(out, 2);
	for (int f = 3; f < 64; f++) close(f);
	setenv("TMPDIR", dir, 1);
	if (chdir(dir)) _exit(126);
	if (strpbrk(cmd, "\"'`$;|&<>()*?")) execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
	char *a[64], *c = strdup(cmd);
	int n = 0;
	for (char *w = strtok(c, " \t"); w && n < 63; w = strtok(NULL, " \t")) a[n++] = w;
	a[n] = NULL;
	execvp(a[0], a);
	dprintf(2, "ltprun: %s: %s\n", a[0], strerror(errno));
	_exit(127);
}

struct counts { int n[4]; char why[600]; };  // passed, failed, broken, skipped

// Counts what a test said: the summary of LTP's library, else its lines (the old library, or it never got that far)
static void read_log(const char *log, struct counts *c) {
	static const char *const word[] = {"TPASS", "TFAIL", "TBROK", "TCONF", "TWARN"}, *const sum[] = {"passed ", "failed ", "broken ", "skipped "};
	char l[4096], last[160] = "";
	int lines[5] = {0}, summed = 0, whys = 0;
	memset(c, 0, sizeof *c);
	FILE *f = fopen(log, "r");
	while (f && fgets(l, sizeof l, f)) {
		l[strcspn(l, "\n")] = 0;
		if (!strcmp(l, "Summary:")) summed = 1;
		if (*l) snprintf(last, sizeof last, "%.155s", l);
		for (int k = 0; k < 5; k++) {
			if (summed && k < 4 && !strncmp(l, sum[k], strlen(sum[k]))) c->n[k] += atoi(l + strlen(sum[k]));
			char *w = strstr(l, word[k]);
			if (!w) continue;
			lines[k]++;
			if (!k || whys == 4) continue;
			for (char *t = w; *t; t++) if (*t == '\t') *t = ' ';
			size_t at = strlen(c->why);
			char one[160];
			snprintf(one, sizeof one, "%.155s", w);
			if (strstr(c->why, one)) continue;
			snprintf(c->why + at, sizeof c->why - at, "%s%s", at ? " | " : "", one);
			whys++;
		}
	}
	if (f) fclose(f);
	if (!summed) memcpy(c->n, lines, sizeof c->n);
	for (char *t = last; *t; t++) if (*t == '\t') *t = ' ';
	if (!whys && !summed) snprintf(c->why, sizeof c->why, "%s", last);  // not one of LTP's: its last words
}

static void shorten(const char *log) {  // its beginning and its end
	enum { KEEP = 24 << 10 };
	struct stat st;
	static char b[2 * KEEP + 32];
	int f = open(log, O_RDWR);
	if (f >= 0 && !fstat(f, &st) && st.st_size > 2 * KEEP) {
		ssize_t n = pread(f, b, KEEP, 0);
		if (n > 0) n += sprintf(b + n, "\n[...]\n");
		ssize_t m = n > 0 ? pread(f, b + n, KEEP, st.st_size - KEEP) : -1;
		if (m > 0 && !ftruncate(f, 0)) (void)!pwrite(f, b, (size_t)(n + m), 0);
	}
	if (f >= 0) close(f);
}

static void put(const char *path, const char *s) {
	int f = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (f >= 0) (void)!write(f, s, strlen(s)), close(f);
}

int main(int argc, char **argv) {
	int limit = 60, a = 1;
	struct utsname u;
	uname(&u);
	alone = getpid() == 1 || strstr(u.release, "fairyland") != NULL;  // never kill(-1) on somebody's machine
	setenv("PATH", "/opt/ltp/testcases/bin:/usr/sbin:/usr/bin:/sbin:/bin", 1);
	setenv("LTPROOT", "/opt/ltp", 1);
	setenv("LTP_COLORIZE_OUTPUT", "n", 1);
	for (; a < argc; a++) {
		if (!strcmp(argv[a], "-t") && a + 1 < argc) limit = atoi(argv[++a]);
		else if (strchr(argv[a], '=')) putenv(argv[a]);
		else break;
	}
	if (argc - a != 2) return fprintf(stderr, "usage: ltprun [-t SECONDS] [VAR=VALUE...] LIST OUT\n"), 2;
	const char *out = argv[a + 1];
	char p[1200], l[2048], cur[1200], dir[600];
	FILE *list = fopen(argv[a], "re");
	if (!list) return perror(argv[a]), 2;
	umask(0);
	mkdir(out, 0777);
	snprintf(p, sizeof p, "%s/log", out);
	mkdir(p, 0777);
	mkdir(TMP, 01777);
	umask(022);
	prctl(PR_SET_CHILD_SUBREAPER, 1);
	signal(SIGHUP, SIG_IGN), signal(SIGINT, SIG_IGN), signal(SIGTERM, SIG_IGN);  // tests signal all kinds of groups
	snprintf(cur, sizeof cur, "%s/now", out);
	snprintf(p, sizeof p, "%s/results", out);
	int res = open(p, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
	while (fgets(l, sizeof l, list)) {
		l[strcspn(l, "\n")] = 0;
		char *name = l + strspn(l, " \t"), *cmd = name + strcspn(name, " \t");
		if (!*name || *name == '#' || !*cmd) continue;
		*cmd++ = 0;
		cmd += strspn(cmd, " \t");
		char log[1200], st[16], line[1024];
		snprintf(dir, sizeof dir, TMP "/%s", name);
		snprintf(log, sizeof log, "%s/log/%s", out, name);
		put(cur, name);
		dprintf(2, "== %s\n", name);  // among lxk's own messages
		mkdir(dir, 0777), chmod(dir, 0777);
		double t0 = now();
		pid_t pid = fork(), got = 0;
		if (!pid) start(cmd, dir, log);
		int ws = 0, hang = 0;
		for (long ms = 1; pid > 0 && !(got = waitpid(pid, &ws, WNOHANG)); ms = ms < 10 ? ms + 1 : 10) {
			if (now() - t0 > limit) { hang = 1; break; }
			nap(ms);
		}
		double secs = now() - t0;
		if (pid > 0) reap(pid);
		if (hang) strcpy(st, "hang");
		else if (pid < 0 || got < 0) snprintf(st, sizeof st, "nofork");
		else if (WIFSIGNALED(ws)) snprintf(st, sizeof st, "sig%d", WTERMSIG(ws));
		else snprintf(st, sizeof st, "%d", WEXITSTATUS(ws));
		struct counts c;
		read_log(log, &c);
		if (!strcmp(st, "0")) unlink(log), *c.why = 0;
		else shorten(log);
		int n = snprintf(line, sizeof line, "%s\t%s\t%d\t%d\t%d\t%d\t%.1f\t%s\n", name, st, c.n[0], c.n[1], c.n[2], c.n[3], secs, c.why);
		if (n >= (int)sizeof line) line[(n = sizeof line - 1) - 1] = '\n';
		(void)!write(res, line, (size_t)n);
		clean(dir);
	}
	unlink(cur);
	return 0;
}

// execve: #! scripts as Linux's binfmt_script, what the new image sees (argv, comm, exe, cmdline, AT_EXECFN),
// errors that must leave the caller untouched, argument limits, and the state execve keeps or drops.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { printf("execs: FAIL %s (line %d, errno %d)\n", #c, __LINE__, errno); exit(1); } } while (0)

extern char **environ;
static char self[512], dir[] = "/tmp/execs-XXXXXX";

static const char *in_dir(const char *name) {
	static char b[4][600];
	static int i;
	char *p = b[i++ & 3];
	snprintf(p, 600, "%s/%s", dir, name);
	return p;
}

static void put(const char *name, const char *text, int mode) {
	const char *p = in_dir(name);
	int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0700);
	CHECK(fd >= 0 && write(fd, text, strlen(text)) == (ssize_t)strlen(text) && !fchmod(fd, mode) && !close(fd));
}

// Reads fd to its end, 10 s at most.
static size_t drain(int fd, char *out, size_t cap) {
	size_t n = 0;
	for (;;) {
		struct pollfd p = {fd, POLLIN, 0};
		CHECK(poll(&p, 1, 10000) == 1);
		ssize_t k = read(fd, out + n, cap - 1 - n);
		if (k <= 0) break;
		n += (size_t)k;
	}
	out[n] = 0;
	return n;
}

static int reap(pid_t p) {
	int ws;
	for (int i = 0; i < 1000; i++) {
		pid_t r = waitpid(p, &ws, WNOHANG);
		if (r == p) return ws;
		CHECK(!r);
		usleep(10000);
	}
	kill(p, SIGKILL);
	CHECK(!"child hung");
	return 0;
}

// execve in a fork (vf 0) or vfork (1) child; -> the errno of a failed exec, else 0 and the image's stdout in out.
static int run(int vf, const char *path, char *const argv[], char *const envp[], char *out, size_t cap) {
	int o[2], e[2];
	CHECK(!pipe2(o, O_CLOEXEC) && !pipe2(e, O_CLOEXEC));
	pid_t p = vf ? vfork() : fork();
	CHECK(p >= 0);
	if (!p) {
		dup2(o[1], 1);
		execve(path, argv, envp);
		int err = errno;
		(void)!write(e[1], &err, sizeof err);
		_exit(127);
	}
	close(o[1]);
	close(e[1]);
	char scratch[64];
	drain(o[0], out ? out : scratch, out ? cap : sizeof scratch);
	int err = 0;
	if (read(e[0], &err, sizeof err) != sizeof err) err = 0;
	close(o[0]);
	close(e[0]);
	int ws = reap(p);
	if (!err && !(WIFEXITED(ws) && !WEXITSTATUS(ws))) { printf("execs: FAIL %s: status %#x, output '%s'\n", path, ws, out ? out : ""); exit(1); }
	return err;
}

static size_t slurp(const char *path, char *out, size_t cap) {
	int fd = open(path, O_RDONLY);
	CHECK(fd >= 0);
	size_t n = 0;
	ssize_t k;
	while (n < cap - 1 && (k = read(fd, out + n, cap - 1 - n)) > 0) n += (size_t)k;
	close(fd);
	out[n] = 0;
	return n;
}

// What the image sees, one line each: the argument vector, AT_EXECFN, comm, exe, cmdline ('|' between strings).
static void show(int argc, char **argv) {
	printf("argv");
	for (int i = 0; i < argc; i++) printf("|%s", argv[i]);
	char comm[32] = "", exe[512] = "", cmd[1024], pc[32] = "";
	prctl(PR_GET_NAME, comm);
	printf("\nexecfn|%s\ncomm|%s\n", (const char *)getauxval(AT_EXECFN), comm);
	slurp("/proc/self/comm", pc, sizeof pc);
	printf("proccomm|%s", pc);
	CHECK(readlink("/proc/self/exe", exe, sizeof exe - 1) > 0);
	printf("exe|%s\ncmdline", exe);
	size_t n = slurp("/proc/self/cmdline", cmd, sizeof cmd);
	for (size_t i = 0; i < n; i += strlen(cmd + i) + 1) printf("|%s", cmd + i);
	printf("\n");
}

static void expect(const char *out, const char *key, const char *val) {
	char want[2048];
	snprintf(want, sizeof want, "%s|%s\n", key, val);
	const char *p = out;
	while ((p = strstr(p, want)) && p != out && p[-1] != '\n') p++;
	if (!p) { printf("execs: FAIL want '%s|%s' in:\n%s", key, val, out); exit(1); }
}

// getgroups and /proc/PID/status Groups ("g g g ") say the same
static void groups_line(pid_t pid, const char *want) {
	char path[64], l[512];
	snprintf(path, sizeof path, "/proc/%d/status", pid);
	FILE *f = fopen(path, "r");
	int found = 0;
	while (f && fgets(l, sizeof l, f))
		if (!strncmp(l, "Groups:\t", 8)) {
			found = 1;
			l[strcspn(l, "\n")] = 0;
			if (strcmp(l + 8, want)) { printf("execs: FAIL %s Groups '%s', want '%s'\n", path, l + 8, want); exit(1); }
		}
	CHECK(found);
	fclose(f);
}

static void check_groups(const char *want) {
	gid_t g[8];
	CHECK(getgroups(0, NULL) == 3 && getgroups(8, g) == 3 && g[0] == 3 && g[1] == 3 && g[2] == 5);
	groups_line(getpid(), want);
}

// ---- images run by exec ----
static void on_usr(int s) { (void)s; }

// argv: keep <cloexec fd> <plain fd>. What execve must have kept and reset.
static int kept(char **argv) {
	struct sigaction a;
	CHECK(!sigaction(SIGUSR1, NULL, &a) && a.sa_handler == SIG_DFL);  // caught: reset
	CHECK(!sigaction(SIGUSR2, NULL, &a) && a.sa_handler == SIG_IGN);  // ignored: stays
	sigset_t m, pend;
	CHECK(!sigprocmask(SIG_BLOCK, NULL, &m) && sigismember(&m, SIGHUP) && !sigismember(&m, SIGINT));
	CHECK(!sigpending(&pend) && sigismember(&pend, SIGHUP));
	stack_t ss;
	CHECK(!sigaltstack(NULL, &ss) && (ss.ss_flags & SS_DISABLE));
	CHECK(fcntl(atoi(argv[2]), F_GETFD) < 0 && errno == EBADF);
	CHECK(fcntl(atoi(argv[3]), F_GETFD) == 0);
	CHECK(syscall(SYS_gettid) == getpid());
	CHECK(umask(022) == 027);
	puts("kept");
	return 0;
}

static int image(int argc, char **argv) {
	if (!strncmp(argv[1], "show", 4)) { show(argc, argv); return 0; }
	if (!strcmp(argv[1], "kept")) return kept(argv);
	if (!strcmp(argv[1], "empty")) return 0;
	if (!strcmp(argv[1], "groups")) { check_groups("3 3 5 "); puts("groups"); return 0; }
	if (!strcmp(argv[1], "ids")) { printf("ids|%u %u\n", getuid(), geteuid()); return 0; }
	if (!strcmp(argv[1], "big")) {  // argv: big <n args>: cmdline and environ in full, past 4 and 8 KiB
		static char b[1 << 20];
		size_t n = slurp("/proc/self/cmdline", b, sizeof b), want = 0;
		for (int i = 0; i < argc; i++) want += strlen(argv[i]) + 1;
		CHECK(n == want && want > 40000);
		CHECK(!memcmp(b + n - strlen(argv[argc - 1]) - 1, argv[argc - 1], strlen(argv[argc - 1])));
		n = slurp("/proc/self/environ", b, sizeof b);
		for (want = 0; environ[0] && environ[want]; want++) {}
		size_t bytes = 0;
		for (size_t i = 0; i < want; i++) bytes += strlen(environ[i]) + 1;
		CHECK(n == bytes && bytes > 40000);
		puts("big");
		return 0;
	}
	return 2;
}

int main(int argc, char **argv) {
	if (argc > 1) return image(argc, argv);
	alarm(120);
	CHECK(readlink("/proc/self/exe", self, sizeof self - 1) > 0);
	CHECK(mkdtemp(dir));
	static char out[1 << 16], line[1024], text[1200], want[2048];
	char *env0[] = {NULL};

	// ---- #! ----
	snprintf(line, sizeof line, "#!%s show\n", self);
	put("a-long-script-name.sh", line, 0755);
	const char *s = in_dir("a-long-script-name.sh");
	for (int vf = 0; vf < 2; vf++) {
		CHECK(!run(vf, s, (char *[]){"ignored", "x y", "z", NULL}, env0, out, sizeof out));
		snprintf(want, sizeof want, "%s|show|%s|x y|z", self, s);
		expect(out, "argv", want);
		expect(out, "cmdline", want);
		expect(out, "execfn", s);
		expect(out, "comm", "a-long-script-n");  // the script's name, not the interpreter's
		expect(out, "proccomm", "a-long-script-n");
		expect(out, "exe", self);
	}
	// one argument: the rest of the line, inner blanks kept, outer ones trimmed
	snprintf(line, sizeof line, "#! \t%s \t show -a  -b \t \nbody\n", self);
	put("onearg", line, 0755);
	CHECK(!run(0, in_dir("onearg"), (char *[]){"o", NULL}, env0, out, sizeof out));
	snprintf(want, sizeof want, "%s|show -a  -b|%s", self, in_dir("onearg"));
	expect(out, "argv", want);
	// no newline at the end of the file
	snprintf(line, sizeof line, "#!%s show", self);
	put("nonl", line, 0755);
	CHECK(!run(0, in_dir("nonl"), (char *[]){"o", NULL}, env0, out, sizeof out));
	snprintf(want, sizeof want, "%s|show|%s", self, in_dir("nonl"));
	expect(out, "argv", want);
	// a relative interpreter and a relative script path are used as written
	char cwd[512];
	CHECK(getcwd(cwd, sizeof cwd) && !chdir(dir) && !symlink(self, "interp"));
	put("rel", "#!interp show\n", 0755);
	CHECK(!run(0, "./rel", (char *[]){"o", "1", NULL}, env0, out, sizeof out));
	expect(out, "argv", "interp|show|./rel|1");
	expect(out, "execfn", "./rel");
	expect(out, "comm", "rel");
	CHECK(!chdir(cwd));
	// comm is the name execve was given, symlinks not resolved
	CHECK(!symlink(self, in_dir("alias")));
	CHECK(!run(0, in_dir("alias"), (char *[]){"n", "show", NULL}, env0, out, sizeof out));
	expect(out, "comm", "alias");
	expect(out, "exe", self);
	// a line past the 256-byte buffer: the argument is cut; an interpreter cut off is ENOEXEC
	int k = snprintf(text, sizeof text, "#!%s show ", self);
	memset(text + k, 'q', 400);
	text[k + 400] = 0;
	put("long", text, 0755);
	CHECK(!run(0, in_dir("long"), (char *[]){"o", NULL}, env0, out, sizeof out));
	snprintf(want, sizeof want, "%s|show %.*s|%s", self, (int)(255 - k), text + k, in_dir("long"));
	expect(out, "argv", want);
	memcpy(text, "#!/", 3);
	memset(text + 3, 'i', 400);
	text[403] = 0;
	put("longi", text, 0755);
	CHECK(run(0, in_dir("longi"), (char *[]){"o", NULL}, env0, NULL, 0) == ENOEXEC);

	// ---- errors: the caller goes on, its state as before ----
	CHECK(run(0, in_dir("absent"), (char *[]){"o", NULL}, env0, NULL, 0) == ENOENT);
	CHECK(run(0, "", (char *[]){"o", NULL}, env0, NULL, 0) == ENOENT);
	put("noint", "#!/nonexistent/sh\n", 0755);
	CHECK(run(0, in_dir("noint"), (char *[]){"o", NULL}, env0, NULL, 0) == ENOENT);
	CHECK(run(1, in_dir("noint"), (char *[]){"o", NULL}, env0, NULL, 0) == ENOENT);
	put("crlf", "#!/bin/sh\r\necho no\r\n", 0755);
	CHECK(run(0, in_dir("crlf"), (char *[]){"o", NULL}, env0, NULL, 0) == ENOENT);
	put("nox", "#!/bin/sh\n", 0644);
	CHECK(run(0, in_dir("nox"), (char *[]){"o", NULL}, env0, NULL, 0) == EACCES);
	snprintf(line, sizeof line, "#!%s\n", in_dir("nox"));
	put("noxint", line, 0755);
	CHECK(run(0, in_dir("noxint"), (char *[]){"o", NULL}, env0, NULL, 0) == EACCES);
	CHECK(run(0, dir, (char *[]){"o", NULL}, env0, NULL, 0) == EACCES);
	snprintf(line, sizeof line, "#!%s\n", dir);
	put("dirint", line, 0755);
	CHECK(run(0, in_dir("dirint"), (char *[]){"o", NULL}, env0, NULL, 0) == EACCES);
	put("plain", "echo no\n", 0755);
	CHECK(run(0, in_dir("plain"), (char *[]){"o", NULL}, env0, NULL, 0) == ENOEXEC);
	put("blank", "#!   \n", 0755);
	CHECK(run(0, in_dir("blank"), (char *[]){"o", NULL}, env0, NULL, 0) == ENOEXEC);
	put("elfjunk", "\177ELFjunk", 0755);
	CHECK(run(0, in_dir("elfjunk"), (char *[]){"o", NULL}, env0, NULL, 0) == ENOEXEC);
	CHECK(run(0, in_dir("plain/x"), (char *[]){"o", NULL}, env0, NULL, 0) == ENOTDIR);
	// nested scripts: n0 runs this program, n<i> runs n<i-1>; the kernel follows 5, then ELOOP
	snprintf(line, sizeof line, "#!%s show\n", self);
	put("n0", line, 0755);
	int depth = 0;
	for (int i = 1; i < 8; i++) {
		char name[8], prev[8];
		snprintf(name, sizeof name, "n%d", i);
		snprintf(prev, sizeof prev, "n%d", i - 1);
		snprintf(line, sizeof line, "#!%s a%d\n", in_dir(prev), i);
		put(name, line, 0755);
	}
	for (; depth < 8; depth++) {
		char name[8];
		snprintf(name, sizeof name, "n%d", depth);
		int e = run(0, in_dir(name), (char *[]){"o", NULL}, env0, out, sizeof out);
		if (e) { CHECK(e == ELOOP); break; }
	}
	CHECK(depth == 5);  // n0..n4: five scripts
	CHECK(!run(0, in_dir("n2"), (char *[]){"o", "t", NULL}, env0, out, sizeof out));
	snprintf(want, sizeof want, "%s|show|%s|a1|%s|a2|%s|t", self, in_dir("n0"), in_dir("n1"), in_dir("n2"));
	expect(out, "argv", want);
	expect(out, "comm", "n2");

	// ---- execveat, fexecve ----
	int fd = open(in_dir("onearg"), O_RDONLY);
	CHECK(fd >= 0);
	int o[2];
	for (int by = 0; by < 2; by++) {  // by the script's fd; by its directory's fd and a relative path
		int d = by ? open(dir, O_PATH) : fd;
		CHECK(d >= 0 && !pipe2(o, O_CLOEXEC));
		pid_t p = fork();
		if (!p) {
			dup2(o[1], 1);
			syscall(SYS_execveat, d, by ? "onearg" : "", (char *[]){"o", NULL}, env0, by ? 0 : AT_EMPTY_PATH);
			_exit(errno);
		}
		close(o[1]);
		drain(o[0], out, sizeof out);
		close(o[0]);
		CHECK(reap(p) == 0);
		char fdname[64];
		snprintf(fdname, sizeof fdname, by ? "/dev/fd/%d/onearg" : "/dev/fd/%d", d);
		snprintf(want, sizeof want, "%s|show -a  -b|%s", self, fdname);
		expect(out, "argv", want);
		expect(out, "execfn", fdname);
		expect(out, "comm", by ? "onearg" : "execs");  // by fd alone: the file that was loaded
	}
	// a close-on-exec script fd: the interpreter could not open it
	CHECK(!fcntl(fd, F_SETFD, FD_CLOEXEC));
	CHECK(syscall(SYS_execveat, fd, "", (char *[]){"o", NULL}, env0, AT_EMPTY_PATH) < 0 && errno == ENOENT);
	close(fd);
	// /proc/self/exe as the path
	CHECK(!run(0, "/proc/self/exe", (char *[]){"p", "show", NULL}, env0, out, sizeof out));
	expect(out, "exe", self);
	expect(out, "comm", "exe");

	// ---- argument limits ----
	static char huge[140000];
	memset(huge, 'h', sizeof huge - 1);
	huge[131072] = 0;  // 128 KiB + NUL
	CHECK(run(0, self, (char *[]){"o", "empty", huge, NULL}, env0, NULL, 0) == E2BIG);
	CHECK(run(1, self, (char *[]){"o", "empty", huge, NULL}, env0, NULL, 0) == E2BIG);
	CHECK(run(0, self, (char *[]){"o", "empty", NULL}, (char *[]){huge, NULL}, NULL, 0) == E2BIG);
	huge[131071] = 0;  // the longest string allowed
	CHECK(!run(0, self, (char *[]){"o", "empty", huge, NULL}, env0, NULL, 0));
	static char *many[64];
	many[0] = "o";
	many[1] = "empty";
	for (int i = 2; i < 40; i++) many[i] = huge;  // ~5 MiB
	CHECK(run(0, self, many, env0, NULL, 0) == E2BIG);
	for (int i = 2; i < 40; i++) many[i] = NULL;
	for (int i = 2; i < 12; i++) many[i] = huge;  // 1.3 MiB
	CHECK(!run(0, self, many, env0, NULL, 0));
	CHECK(!run(1, self, many, env0, NULL, 0));
	// an empty argument vector becomes {""}
	CHECK(!run(0, in_dir("n0"), (char *[]){NULL}, env0, out, sizeof out));
	snprintf(want, sizeof want, "%s|show|%s", self, in_dir("n0"));
	expect(out, "argv", want);
	int p[2];
	CHECK(!pipe2(p, O_CLOEXEC));
	pid_t c = fork();
	if (!c) {
		dup2(p[1], 1);
		char *sh[] = {NULL};
		syscall(SYS_execve, "/bin/cat", sh, NULL);  // NULL envp too
		_exit(127);
	}
	close(p[1]);
	close(p[0]);
	kill(c, SIGKILL);
	reap(c);
	// cmdline and environ past the old cuts
	static char *big[1200], *env[1200], str[64] = "BIG=";
	memset(str + 4, 'e', 50);
	big[0] = "o";
	big[1] = "big";
	for (int i = 2; i < 900; i++) big[i] = str;
	for (int i = 0; i < 900; i++) env[i] = str;
	CHECK(!run(0, self, big, env, out, sizeof out));
	CHECK(!run(1, self, big, env, out, sizeof out));

	// ---- what execve keeps and resets ----
	{
		CHECK(!pipe2(o, O_CLOEXEC));
		c = fork();
		CHECK(c >= 0);
		if (!c) {
			static char alt[1 << 16];
			stack_t ss = {.ss_sp = alt, .ss_size = sizeof alt};
			sigaltstack(&ss, NULL);
			signal(SIGUSR1, on_usr);
			signal(SIGUSR2, SIG_IGN);
			sigset_t m;
			sigemptyset(&m);
			sigaddset(&m, SIGHUP);
			sigprocmask(SIG_BLOCK, &m, NULL);
			raise(SIGHUP);
			umask(027);
			int a = open("/dev/null", O_RDONLY | O_CLOEXEC), b = open("/dev/null", O_RDONLY);
			char as[16], bs[16];
			snprintf(as, sizeof as, "%d", a);
			snprintf(bs, sizeof bs, "%d", b);
			dup2(o[1], 1);
			// a failed exec first: everything above must still be there
			execl(in_dir("noint"), "o", (char *)0);
			if (errno != ENOENT || fcntl(a, F_GETFD) != FD_CLOEXEC) _exit(3);
			struct sigaction sa;
			if (sigaction(SIGUSR1, NULL, &sa) || sa.sa_handler != on_usr) _exit(4);
			execl(self, "o", "kept", as, bs, (char *)0);
			_exit(5);
		}
		close(o[1]);
		drain(o[0], out, sizeof out);
		close(o[0]);
		CHECK(reap(c) == 0 && !strcmp(out, "kept\n"));
	}

	// ---- set-id bits: a script's are ignored, its interpreter's count; a failed exec changes no ids ----
	if (getuid() == 0 && !chown(dir, 100, 101)) {  // (a user namespace may lack the ids)
		snprintf(line, sizeof line, "#!%s ids\n", self);
		put("suid.sh", line, 0755);
		put("suid-noint", "#!/nonexistent/sh\n", 0755);
		CHECK(!chown(in_dir("suid.sh"), 100, 101) && !chmod(in_dir("suid.sh"), 04755));
		CHECK(!chown(in_dir("suid-noint"), 100, 101) && !chmod(in_dir("suid-noint"), 04755));
		struct stat st;
		if (!stat(in_dir("suid.sh"), &st) && st.st_uid == 100) {
			CHECK(!run(0, in_dir("suid.sh"), (char *[]){"o", NULL}, env0, out, sizeof out));
			expect(out, "ids", "0 0");
		}
		execl(in_dir("suid-noint"), "o", (char *)0);
		CHECK(errno == ENOENT && geteuid() == 0);
	}

	// ---- supplementary groups: kept sorted, inherited over fork and exec, only root sets them ----
	if (getuid() == 0 && !setgroups(3, (gid_t[]){5, 3, 3})) {  // (a user namespace may forbid it)
		check_groups("3 3 5 ");
		gid_t g[2];
		CHECK(getgroups(1, g) < 0 && errno == EINVAL);
		CHECK(!pipe2(o, O_CLOEXEC));
		int go[2];
		CHECK(!pipe2(go, O_CLOEXEC));
		c = fork();
		if (!c) {
			check_groups("3 3 5 ");
			(void)!write(o[1], "x", 1);
			char b;
			(void)!read(go[0], &b, 1);
			dup2(o[1], 1);
			execl(self, "o", "groups", (char *)0);
			_exit(5);
		}
		close(o[1]);
		struct pollfd pf = {o[0], POLLIN, 0};
		char b;
		CHECK(poll(&pf, 1, 10000) == 1 && read(o[0], &b, 1) == 1);
		groups_line(c, "3 3 5 ");  // another process's
		CHECK(write(go[1], "x", 1) == 1);
		drain(o[0], out, sizeof out);
		close(o[0]);
		close(go[0]);
		close(go[1]);
		CHECK(reap(c) == 0 && !strcmp(out, "groups\n"));
		c = fork();
		if (!c) {
			CHECK(!setresuid(1000, 1000, 1000));
			CHECK(setgroups(0, NULL) < 0 && errno == EPERM);
			check_groups("3 3 5 ");
			_exit(0);
		}
		CHECK(reap(c) == 0);
		CHECK(!setgroups(0, NULL) && getgroups(0, NULL) == 0);
		groups_line(getpid(), " ");
	}

	char cmd[600];
	snprintf(cmd, sizeof cmd, "rm -rf %s", dir);
	CHECK(!system(cmd));
	puts("execs ok");
	return 0;
}

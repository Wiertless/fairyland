// execve: every check that can fail comes first (path, permission, format, ELF interpreter, argument limits), with
// Linux's binfmt_script rules for "#!"; then the other threads end and the new image starts on the main host thread,
// so its tid is the pid. A vfork child's image starts in a new host process instead (process.c).
#include "lxk.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define MAX_ARG_STRLEN (128u << 10)  // one argument or variable, with its NUL
#define ARG_TOTAL (2u << 20)         // all of them and their pointers: a quarter of the 8 MiB stack
#define BINPRM_BUF 256               // what the kernel reads of a script's first line

// Copies a NULL-terminated string vector into one host allocation (execve's arguments live in the old image).
static char **dupvec(char *const *v) {
	size_t n = 0, bytes = 0;
	while (v && v[n]) bytes += strlen(v[n++]) + 1;
	char **out = malloc(sizeof *out * (n + 1) + bytes), *s = (char *)(out + n + 1);
	if (!out) return NULL;
	for (size_t i = 0; i < n; i++) {  // (as long as they were: another thread may be changing them)
		size_t l = bytes >= n - i ? strnlen(v[i], bytes - (n - i)) : 0;
		out[i] = memcpy(s, v[i], l);
		s[l] = 0, s += l + 1, bytes -= l + 1;
	}
	out[n] = NULL;
	return out;
}

// -E2BIG as Linux counts: strings and pointers, the file name included
static int too_big(const char *name, char *const *av, char *const *ev) {
	size_t total = strlen(name) + 1;
	for (int k = 0; k < 2; k++)
		for (char *const *v = k ? ev : av; v && *v; v++) {
			size_t l = strnlen(*v, MAX_ARG_STRLEN);
			if (l == MAX_ARG_STRLEN) return -7;
			total += l + 1 + sizeof(char *);
			if (total > ARG_TOTAL) return -7;
		}
	return 0;
}

static int blank(char c) { return c == ' ' || c == '\t'; }

// binfmt_script: buf (the file's first BINPRM_BUF bytes, zero filled) -> interpreter and its one argument (the
// rest of the line, outer blanks trimmed; "\r" is no blank). -ENOEXEC if it is no usable "#!" line.
static int script_line(char *buf, char **interp, char **arg) {
	if (buf[0] != '#' || buf[1] != '!') return -8;
	char *end = memchr(buf, '\n', strnlen(buf, BINPRM_BUF));
	if (!end) {  // cut off (or no newline at all): the interpreter's name must still be complete
		end = buf + BINPRM_BUF - 1;
		char *p = buf + 2;
		while (p < end && blank(*p)) p++;
		if (p == end) return -8;
		while (p <= end && *p && !blank(*p)) p++;
		if (p > end) return -8;
	}
	while (end > buf + 2 && blank(end[-1])) end--;
	*end = 0;
	char *p = buf + 2;
	while (blank(*p)) p++;
	if (!*p) return -8;
	*interp = p;
	while (*p && !blank(*p)) p++;
	*arg = NULL;
	if (*p) {
		*p++ = 0;
		while (blank(*p)) p++;
		if (*p) *arg = p;
	}
	return 0;
}

// The host file of guest path `file`; a /proc link (/proc/self/exe, /dev/fd/N) is followed to what it names, which
// replaces *file.
static int exec_path(char **file, char *hp, size_t cap) {
	if (!**file) return -2;
	int e = lx_path(-100, *file, hp, cap);
	if (e) return e;
	const char *g = lx_guest_of_host(hp);
	if (!g || strncmp(g, "/proc/", 6)) return 0;
	char t[1200];
	long n = lx_proc_readlink(g, t, sizeof t - 1);
	if (n == 1 || n == -22) return 0;  // no link
	if (n < 0) return (int)n;
	t[n] = 0;
	if (*t != '/') return -13;  // shortcut: a memfd or another file without a path cannot be run
	free(*file);
	*file = strdup(t);
	lx_perm_off(1);  // a magic link: no walk along the file's path
	int r = lx_path(-100, *file, hp, cap);
	lx_perm_off(0);
	return r;
}

// Not access(X_OK): EPERM inside the iOS sandbox.
int lx_exec_stat(const char *hp) {
	struct stat st;
	if (stat(hp, &st)) return (int)lx_err(errno);
	if (!S_ISREG(st.st_mode) || !(st.st_mode & 0111)) return -13;
	if (lx_privileged()) return 0;
	lx_meta_apply(&st, -1, hp, 0);
	return (int)lx_may(&st, 1);
}

// Checks the file to run and turns a script into interp [arg] name argv[1..] (Linux drops the script's argv[0]),
// repeatedly. name: what the next script level is passed as. On success *file is the ELF to load.
// inaccessible: name is a /dev/fd/N that will be gone (a close-on-exec fd).
static int prepare(char **file, const char *name, char ***av, int inaccessible) {
	char hp[1200];
	if (!**av) {  // as Linux: argv[0] is "" then, never missing
		char **v = dupvec((char *[]){"", NULL});
		if (!v) return -12;
		free(*av);
		*av = v;
	}
	for (int depth = 0;; depth++) {
		if (depth > 5) return -40;  // ELOOP
		int e = exec_path(file, hp, sizeof hp);
		if (e || (e = lx_exec_stat(hp)) || (e = lx_conv_maybe(hp))) return e;
		char head[BINPRM_BUF] = {0};
		int fd = open(hp, O_RDONLY | O_CLOEXEC);
		if (fd < 0) return (int)lx_err(errno);
		ssize_t k = read(fd, head, sizeof head);
		close(fd);
		if (k >= 4 && !memcmp(head, "\x7f" "ELF", 4)) return lx_elf_check(hp);
		char *interp, *arg;
		if ((e = script_line(head, &interp, &arg))) return e;
		if (inaccessible) return -2;
		size_t n = 0;
		while ((*av)[n]) n++;
		char **v = malloc(sizeof *v * (n + 4)), **o = v;
		if (!v) return -12;
		*o++ = interp;
		if (arg) *o++ = arg;
		*o++ = (char *)(depth ? *file : name);
		for (size_t i = 1; i < n; i++) *o++ = (*av)[i];
		*o = NULL;
		char **nv = dupvec(v);
		free(v);
		if (!nv) return -12;
		free(*av);
		*av = nv;
		free(*file);
		*file = strdup(interp);
	}
}

// The execve the main thread is to carry out (filled before lx_exiting becomes LX_EXECING).
static struct { char *file, *execfn, **av, **ev; uint64_t blocked, t0, checked; struct lx_sched sched; struct lx_filter *filter; uint8_t seccomp; } req;  // t0, checked: lx_now
static pthread_mutex_t req_lock = PTHREAD_MUTEX_INITIALIZER;

static void drop(char *file, char *execfn, char **av, char **ev) { free(file); free(execfn); free(av); free(ev); }

// Main thread, lx_exiting == LX_EXECING: ends the others, then the new image.
void lx_exec_take(struct lx_thread *t) {
	t->in_sys = 2;
	atomic_store(&lx_main_leaving, 1);
	if (lx_threads_join(1000)) {
		LOG("[lxk] execve %s: a thread did not end", req.file);
		atomic_store(&lx_exiting, 0);
		lx_exit_group(-1000 - 9);
	}
	lx_robust_release(t);
	t->blocked = req.blocked;
	t->sched = req.sched, t->seccomp = req.seccomp;
	atomic_store(&t->filter, req.filter);
	t->saved_mask_valid = 0;
	atomic_store(&lx_main_leaving, 0);
	atomic_store(&lx_exiting, 0);
	uint64_t t1 = lx_now();
	// past the point of no return: the old image goes (lxk itself runs on the host thread's stack)
	lx_vm_reset(0, 0);
	uint64_t entry, sp, t2 = lx_now();
	int e = lx_load(req.file, req.execfn, req.av, req.ev, &entry, &sp);
	if (e) { LOG("[lxk] execve %s: load failed %d after teardown", req.file, e); lx_exit_group(-1000 - 11); }
	extern char lx_exe_path[];
	snprintf(lx_exe_path, 1024, "%s", req.file);
	drop(req.file, req.execfn, req.av, req.ev);
	lx_fd_exec();
	lx_signal_exec();
	lx_timers_exec();
	lx_xsig = 17;  // SIGCHLD again, whatever clone asked for
	t->tp = t->x18 = t->clear_child_tid = 0;
	t->ss_sp = t->ss_size = 0;
	t->ss_flags = 0;
	t->unmap_len = 0;
	t->pad[1] = 0;
	lx_pt_exec(t, entry, sp);
	t->in_sys = 0;
	if (lx_timing)
		LOG("[lxk t] execve: checks %u us, threads %u us, teardown %u us, load and close %u us, total %u us",
		    lx_us(req.t0, req.checked), lx_us(req.checked, t1), lx_us(t1, t2), lx_us(t2, lx_now()), lx_us(req.t0, lx_now()));
	lxk_enter(sp, entry);
}

// execve of guest path `path`, known to the new image as execfn (execveat: /dev/fd/N...). Returns only on failure.
long lx_execve(const char *path, const char *execfn, char *const argv[], char *const envp[], int inaccessible) {
	struct lx_thread *t = lx_self();
	uint64_t t0 = lx_now();
	int e = too_big(execfn, argv, envp);
	if (e) return e;
	static char *const empty[] = {"", NULL};  // as Linux: a program always gets an argv[0]
	char *file = strdup(path), *name = strdup(execfn);
	char **av = dupvec(argv && argv[0] ? argv : empty), **ev = dupvec(envp);
	e = !file || !name || !av || !ev ? -12 : prepare(&file, name, &av, inaccessible);
	if (e) { drop(file, name, av, ev); return e; }
	if (t->vfork) {  // vfork child: the new image starts in a fresh process, the parent resumes
		long r = lx_vfork_exec(t, file, name, av, ev);
		drop(file, name, av, ev);
		return r;
	}
	pthread_mutex_lock(&req_lock);
	int won = 0, none = 0;
	if (!atomic_load(&lx_exiting)) {
		req.file = file; req.execfn = name; req.av = av; req.ev = ev;
		req.blocked = t->blocked;
		req.sched = t->sched, req.filter = atomic_load(&t->filter), req.seccomp = t->seccomp;
		req.t0 = t0, req.checked = lx_now();
		won = atomic_compare_exchange_strong(&lx_exiting, &none, LX_EXECING);
		if (won && t != lx_main_thread) lx_signal_move(t, lx_main_thread);
	}
	pthread_mutex_unlock(&req_lock);
	if (!won) {  // the guest is already ending, or another thread's execve got in first: this thread just goes
		drop(file, name, av, ev);
		lx_check_exiting(t);
		return -4;
	}
	if (t == lx_main_thread) lx_exec_take(t);
	while (!atomic_load(&lx_main_leaving)) {  // until the main thread has seen it (one KICK can be lost)
		lx_kick_main();
		usleep(2000);
	}
	lx_check_exiting(t);
	return -4;
}

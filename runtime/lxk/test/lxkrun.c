// macOS arm64 test driver: lxkrun [-s] ROOT CACHE GUEST_PATH [ARGS...]. Ad-hoc signs wrappers (no dev cert).
#include "lxk.h"
#include "macho.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <pthread.h>
#include <stdlib.h>
#include <unistd.h>

__attribute__((constructor(101))) static void claim(void) {
	if (lxk_claim_slot()) fprintf(stderr, "lxkrun: could not claim TSD slot %d\n", LX_IOS_TSD_SLOT);
}

static FILE *errf;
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

int main(int argc, char **argv) {
	int strace = argc > 1 && !strcmp(argv[1], "-s");
	if (strace) argv++, argc--;
	if (argc > 2 && !strcmp(argv[1], "-T")) { script = argv[2]; argv += 2; argc -= 2; }
	if (argc < 4) { fprintf(stderr, "usage: lxkrun [-s] ROOT CACHE GUEST_PATH [ARGS...]\n"); return 2; }
	mkdir(argv[2], 0755);
	static struct lx_signer adhoc;  // sign == NULL: ad-hoc
	adhoc.ident = "fairyland.lx";
	struct lxk_config cfg = {.root = argv[1], .cache = argv[2], .strace = strace, .log = logf_, .signer = &adhoc};
	char *envp[] = {"PATH=/usr/sbin:/usr/bin:/sbin:/bin", "HOME=/root", "TERM=xterm-256color", "LANG=C.UTF-8", NULL};
	pthread_t th[2];
	if (script) {
		int g;
		ui = lxk_tty_create(&g);
		int out = dup(1);
		errf = fdopen(dup(2), "w");
		for (int fd = 0; fd < 3; fd++) { dup2(g, fd); lx_fd_set_tty(fd, 1); }
		FILE *o = fdopen(out, "w");
		stdout = o;  // shortcut: test driver only; the guest owns fds 0-2
		pthread_create(&th[0], NULL, reader, NULL);
		pthread_create(&th[1], NULL, typist, NULL);
	}
	int st = lxk_run(&cfg, argv + 3, envp);
	if (script) { usleep(200000); fflush(stdout); }
	if (st < 0) fprintf(stderr, "lxkrun: guest status %d\n", st);
	return st < 0 ? 128 + (st <= -1000 ? -1000 - st : 1) : st;
}

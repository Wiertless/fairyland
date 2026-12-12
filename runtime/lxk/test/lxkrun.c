// macOS arm64 test driver: lxkrun [-s] ROOT CACHE GUEST_PATH [ARGS...]. Ad-hoc signs wrappers (no dev cert).
#include "lxk.h"
#include "macho.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

__attribute__((constructor(101))) static void claim(void) {
	if (lxk_claim_slot()) fprintf(stderr, "lxkrun: could not claim TSD slot %d\n", LX_IOS_TSD_SLOT);
}

static void logf_(const char *fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

int main(int argc, char **argv) {
	int strace = argc > 1 && !strcmp(argv[1], "-s");
	if (strace) argv++, argc--;
	if (argc < 4) { fprintf(stderr, "usage: lxkrun [-s] ROOT CACHE GUEST_PATH [ARGS...]\n"); return 2; }
	mkdir(argv[2], 0755);
	static struct lx_signer adhoc;  // sign == NULL: ad-hoc
	adhoc.ident = "fairyland.lx";
	struct lxk_config cfg = {.root = argv[1], .cache = argv[2], .strace = strace, .log = logf_, .signer = &adhoc};
	char *envp[] = {"PATH=/usr/sbin:/usr/bin:/sbin:/bin", "HOME=/root", "TERM=xterm-256color", "LANG=C.UTF-8", NULL};
	int st = lxk_run(&cfg, argv + 3, envp);
	if (st < 0) fprintf(stderr, "lxkrun: guest status %d\n", st);
	return st < 0 ? 128 + (st <= -1000 ? -1000 - st : 1) : st;
}

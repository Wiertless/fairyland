// On-device conversion: an aarch64 Linux ELF that reaches lxk unconverted (installed by apk, pip, a compiler...) is
// rewritten in place with lxconv the first time a guest opens or execs it. lxconv adds a segment, and ld.so reads
// a library's headers from the file itself, so the file on disk has to be the converted one; conversion happens
// before the guest sees the file. A file is marked with an extended attribute (converter version, mtime, size), so
// later opens cost one getxattr; files with nothing to rewrite (already converted, or no svc/x18/tpidr) are only
// marked. A file lxconv cannot convert is marked "failed" (retried when LXCONV_VERSION or the file changes) and is
// never run: exec and PROT_EXEC mmap of it fail with ENOEXEC (unconverted code crashes later in confusing ways).
#include "lxk.h"
#include "lxconv.h"
#include "meta.h"
#include "lx_abi.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>

#define XA "com.fairyland.lxconv"
#define MAX_ELF (768ull << 20)

static void mark_value(const struct stat *st, char *out, size_t cap, const char *state) {
	snprintf(out, cap, "%d %s %lld.%09ld %lld", LXCONV_VERSION, state, (long long)st->st_mtimespec.tv_sec,
	         st->st_mtimespec.tv_nsec, (long long)st->st_size);
}

// 0: not marked for this file version and converter, 1: converted (or nothing to do), 2: conversion failed
static int mark_of(const char *have, const struct stat *st) {
	char ok[96], failed[96];
	mark_value(st, ok, sizeof ok, "ok");
	mark_value(st, failed, sizeof failed, "failed");
	return !strcmp(have, ok) ? 1 : !strcmp(have, failed) ? 2 : 0;
}

static int marked(const char *hp, const struct stat *st) {
	char have[96] = {0};
	if (getxattr(hp, XA, have, sizeof have - 1, 0, 0) <= 0) return 0;
	return mark_of(have, st);
}

int lx_conv_failed_fd(int fd) {
	struct stat st;
	char have[96] = {0};
	if (fstat(fd, &st) || fgetxattr(fd, XA, have, sizeof have - 1, 0, 0) <= 0) return 0;
	return mark_of(have, &st) == 2;
}

static void mark(const char *hp, const char *state) {
	struct stat st;
	if (stat(hp, &st)) return;
	char v[96];
	mark_value(&st, v, sizeof v, state);
	setxattr(hp, XA, v, strlen(v), 0, 0);
}

static void conv_log(void *ctx, const char *msg) { (void)ctx; LOG("[lxk] lxconv: %s", msg); }

// One conversion at a time: the same file may be opened by several threads/processes at once; within a process this
// avoids double work, across processes the rename keeps it consistent (both write identical output).
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

int lx_conv_maybe(const char *hp) {
	struct stat st;
	if (stat(hp, &st) || !S_ISREG(st.st_mode) || st.st_size < 64 || (uint64_t)st.st_size > MAX_ELF) return 0;
	int m = marked(hp, &st);
	if (m) return m == 2 ? -8 : 0;
	int fd = open(hp, O_RDONLY | O_CLOEXEC);
	if (fd < 0) return 0;
	unsigned char h[20];
	int elf = pread(fd, h, sizeof h, 0) == (ssize_t)sizeof h && !memcmp(h, "\177ELF", 4) && h[4] == 2 && h[5] == 1 &&
	          (h[16] == 2 || h[16] == 3) && h[18] == 183 && h[19] == 0;  // ELF64 LE, EXEC/DYN, EM_AARCH64
	if (!elf) { close(fd); return 0; }  // not ours: no mark (non-ELF files are opened all the time; marks cost writes)
	pthread_mutex_lock(&lock);
	if ((m = marked(hp, &st))) { pthread_mutex_unlock(&lock); close(fd); return m == 2 ? -8 : 0; }
	uint8_t *in = malloc((size_t)st.st_size), *out = NULL;
	size_t outn = 0;
	if (!in || pread(fd, in, (size_t)st.st_size, 0) != st.st_size) { free(in); close(fd); pthread_mutex_unlock(&lock); return 0; }
	close(fd);
	struct lxconv_opts o = {.target = LX_TARGET_IOS, .log = conv_log};
	struct lxconv_stats s = {0};
	int r = lxconv_convert(in, (size_t)st.st_size, &o, &out, &outn, &s);
	free(in);
	const char *guest = lx_guest_of_host(hp);
	int rc = 0;
	if (r) {  // the reason went to conv_log just before
		LOG("[lxk] lxconv: %s: conversion failed, exec/mmap of it will fail with ENOEXEC", guest ? guest : hp);
		mark(hp, "failed");
		rc = -8;
	} else if (!(s.svc + s.mrs_tp + s.msr_tp + s.x18 + s.x18_branch + s.x18_pcrel + s.x18_renamed) && !s.rebase_from) {
		// x18 renamed in place counts too: a library with only renamed webs (libgtk-3) ran unconverted, on the
		// real x18 that XNU clobbers (phosh's shadow blur ran off its buffer; test/guest/sigweb.c)
		mark(hp, "ok");  // nothing to rewrite (already converted, or clean code)
	} else {
		char tmp[1200];
		snprintf(tmp, sizeof tmp, "%s.lxconv-%d", hp, getpid());
		int w = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, st.st_mode & 07777);
		int ok = w >= 0 && write(w, out, outn) == (ssize_t)outn;
		if (w >= 0) { fchmod(w, st.st_mode & 07777); ok = !close(w) && ok; }
		struct lx_meta meta;  // owner and set-id bits (sudo installed by the guest's apk)
		if (ok && lx_meta_read(-1, hp, 0, &meta)) ok = !lx_meta_write(-1, tmp, 0, &meta);
		if (ok && !rename(tmp, hp)) {
			mark(hp, "ok");
			LOG("[lxk] lxconv: converted %s (svc %zu, tpidr %zu, x18 %zu, renamed %zu%s)", guest ? guest : hp, s.svc,
			    s.mrs_tp + s.msr_tp, s.x18 + s.x18_branch + s.x18_pcrel, s.x18_renamed, s.rebase_from ? ", rebased ET_EXEC" : "");
		} else {
			unlink(tmp);
			LOG("[lxk] lxconv: %s: cannot write the converted file (%s)", guest ? guest : hp, strerror(errno));
			rc = -8;  // not marked: retried next time
		}
	}
	free(out);
	pthread_mutex_unlock(&lock);
	return rc;
}

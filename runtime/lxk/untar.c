// Minimal tar extractor for rootfs import: ustar + GNU long names ('L'/'K'); files, dirs, symlinks, hard links.
// Owners are ignored (lxk reports everything as root). Paths with ".." are rejected.
#include "untar.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static unsigned long long oct(const char *p, size_t n) {
	unsigned long long v = 0;
	for (size_t i = 0; i < n && p[i]; i++)
		if (p[i] >= '0' && p[i] <= '7') v = v * 8 + (unsigned)(p[i] - '0');
	return v;
}

static int unsafe(const char *p) {
	return !strcmp(p, "..") || !strncmp(p, "../", 3) || strstr(p, "/../") || (strlen(p) >= 3 && !strcmp(p + strlen(p) - 3, "/.."));
}

static void mkparents(char *path) {
	for (char *s = path + 1; *s; s++)
		if (*s == '/') { *s = 0; mkdir(path, 0755); *s = '/'; }
}

static int rd(int fd, void *b, size_t n) {
	size_t got = 0;
	while (got < n) {
		ssize_t k = read(fd, (char *)b + got, n - got);
		if (k <= 0) return -1;
		got += (size_t)k;
	}
	return 0;
}

int lx_untar(int fd, const char *dest, char *err, size_t errlen) {
	char h[512], name[4096], lnk[4096], full[8192], full2[8192];
	char *longname = NULL, *longlink = NULL;
	static char buf[1 << 16];
	int nfiles = 0;
	mkdir(dest, 0755);
	for (;;) {
		if (rd(fd, h, 512)) { snprintf(err, errlen, "truncated archive"); goto fail; }
		if (!h[0]) break;  // end-of-archive block
		unsigned long long size = oct(h + 124, 12), pad = (512 - size % 512) % 512;
		int mode = (int)oct(h + 100, 8) & 07777;
		char type = h[156];
		if (type == 'L' || type == 'K') {  // GNU long name/link: the data is the next entry's name
			char *s = malloc(size + 1);
			if (!s || rd(fd, s, size) || (pad && rd(fd, buf, pad))) { free(s); snprintf(err, errlen, "truncated long name"); goto fail; }
			s[size] = 0;
			if (type == 'L') { free(longname); longname = s; } else { free(longlink); longlink = s; }
			continue;
		}
		if (longname) snprintf(name, sizeof name, "%s", longname);
		else if (!memcmp(h + 257, "ustar", 5) && h[345]) snprintf(name, sizeof name, "%.155s/%.100s", h + 345, h);
		else snprintf(name, sizeof name, "%.100s", h);
		snprintf(lnk, sizeof lnk, "%s", longlink ? longlink : "");
		if (!longlink) snprintf(lnk, sizeof lnk, "%.100s", h + 157);
		free(longname); free(longlink); longname = longlink = NULL;
		char *n = name;
		while (!strncmp(n, "./", 2)) n += 2;
		while (*n == '/') n++;
		size_t nl = strlen(n);
		while (nl && n[nl - 1] == '/') n[--nl] = 0;
		if (unsafe(n) || (type == '1' && unsafe(lnk))) { snprintf(err, errlen, "unsafe path %s", n); goto fail; }
		snprintf(full, sizeof full, "%s/%s", dest, n);
		if (*n) mkparents(full);
		int ok = 1;
		if (!*n) ;  // "./" itself
		else if (type == '5') ok = !mkdir(full, (mode_t)(mode | 0700)) || errno == EEXIST;
		else if (type == '2') { unlink(full); ok = !symlink(lnk, full); }
		else if (type == '1') {
			char *l = lnk;
			while (!strncmp(l, "./", 2)) l += 2;
			snprintf(full2, sizeof full2, "%s/%s", dest, l);
			unlink(full);
			ok = !link(full2, full);
		} else if (type == '0' || type == '\0' || type == '7') {
			unlink(full);
			int o = open(full, O_WRONLY | O_CREAT | O_TRUNC, (mode_t)(mode | 0600));
			if (o < 0) ok = 0;
			for (unsigned long long left = size; left;) {
				size_t k = left < sizeof buf ? (size_t)left : sizeof buf;
				if (rd(fd, buf, k)) { if (o >= 0) close(o); snprintf(err, errlen, "truncated %s", n); goto fail; }
				if (o >= 0 && write(o, buf, k) != (ssize_t)k) ok = 0;
				left -= k;
			}
			if (o >= 0) { fchmod(o, (mode_t)mode); close(o); }
			size = 0;  // consumed
			nfiles++;
		}
		// other types (devices, fifos): skipped
		for (unsigned long long left = size + pad; left;) {
			size_t k = left < sizeof buf ? (size_t)left : sizeof buf;
			if (rd(fd, buf, k)) { snprintf(err, errlen, "truncated"); goto fail; }
			left -= k;
		}
		if (!ok) { snprintf(err, errlen, "%s: %s", n, strerror(errno)); goto fail; }
	}
	return nfiles;
fail:
	free(longname); free(longlink);
	return -1;
}

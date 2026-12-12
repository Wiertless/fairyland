// A static /sys for device discovery (libudev-zero, libdrm, wlroots), written into the guest root at startup:
// real directories, attribute files and relative symlinks, so readdir/readlink/realpath in the guest just work.
//   /sys/devices/platform/lxkdrm             the "GPU" (platform bus, OF-style uevent for libdrm)
//   /sys/devices/platform/lxkdrm/drm/card0   uevent MAJOR=226 MINOR=0 DEVNAME=dri/card0
//   /sys/class/drm/card0, /sys/dev/char/226:0 -> it
// plus an empty /dev/dri/card0 so scans of /dev/dri see the node (opening it is lxk's: drm.c); input devices:
// input.c (lx_input_sysfs).
// shortcut: contents are fixed at startup; devices that come and go would need real uevents (netlink).
#include "lxk.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static char base[1100];

static void mkdirs(const char *g) {  // guest path, parents too
	char p[1300];
	snprintf(p, sizeof p, "%s%s", base, g);
	for (char *s = p + strlen(base) + 1; *s; s++)
		if (*s == '/') { *s = 0; mkdir(p, 0755); *s = '/'; }
	mkdir(p, 0755);
}

void lx_sysfs_put(const char *g, const char *text) {
	char p[1300], d[1300];
	snprintf(p, sizeof p, "%s%s", base, g);
	snprintf(d, sizeof d, "%s", g);
	*strrchr(d, '/') = 0;
	mkdirs(d);
	unlink(p);  // read-only from a previous start
	int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0444);
	if (fd < 0) { LOG("[lxk] sysfs %s: %s", g, strerror(errno)); return; }
	(void)!write(fd, text, strlen(text));
	close(fd);
}

void lx_sysfs_link(const char *g, const char *target) {
	char p[1300], d[1300];
	snprintf(p, sizeof p, "%s%s", base, g);
	snprintf(d, sizeof d, "%s", g);
	*strrchr(d, '/') = 0;
	mkdirs(d);
	unlink(p);
	if (symlink(target, p)) LOG("[lxk] sysfs %s: %s", g, strerror(errno));
}

void lx_sysfs_init(const char *root) {
	snprintf(base, sizeof base, "%s", root);
	lx_sysfs_put("/sys/devices/platform/lxkdrm/uevent",
	    "DRIVER=lxkdrm\nOF_NAME=gpu\nOF_FULLNAME=/gpu\nOF_COMPATIBLE_0=fairyland,lxkdrm\nOF_COMPATIBLE_N=1\n"
	    "MODALIAS=of:NgpuT(null)Cfairyland,lxkdrm\n");
	mkdirs("/sys/bus/platform/drivers/lxkdrm");
	mkdirs("/sys/class/drm");
	lx_sysfs_link("/sys/devices/platform/lxkdrm/subsystem", "../../../bus/platform");
	lx_sysfs_link("/sys/devices/platform/lxkdrm/driver", "../../../bus/platform/drivers/lxkdrm");
	lx_sysfs_put("/sys/devices/platform/lxkdrm/drm/card0/uevent", "MAJOR=226\nMINOR=0\nDEVNAME=dri/card0\nDEVTYPE=drm_minor\n");
	lx_sysfs_put("/sys/devices/platform/lxkdrm/drm/card0/dev", "226:0\n");
	lx_sysfs_link("/sys/devices/platform/lxkdrm/drm/card0/subsystem", "../../../../../class/drm");
	lx_sysfs_link("/sys/devices/platform/lxkdrm/drm/card0/device", "../../../lxkdrm");
	lx_sysfs_put("/sys/devices/platform/lxkdrm/drm/card0/card0-eDP-1/uevent", "DEVTYPE=drm_connector\n");
	lx_sysfs_put("/sys/devices/platform/lxkdrm/drm/card0/card0-eDP-1/status", "connected\n");
	lx_sysfs_put("/sys/devices/platform/lxkdrm/drm/card0/card0-eDP-1/enabled", "enabled\n");
	lx_sysfs_link("/sys/devices/platform/lxkdrm/drm/card0/card0-eDP-1/subsystem", "../../../../../../class/drm");
	lx_sysfs_link("/sys/class/drm/card0", "../../devices/platform/lxkdrm/drm/card0");
	lx_sysfs_link("/sys/class/drm/card0-eDP-1", "../../devices/platform/lxkdrm/drm/card0/card0-eDP-1");
	lx_sysfs_link("/sys/dev/char/226:0", "../../devices/platform/lxkdrm/drm/card0");
	lx_sysfs_touch("/dev/dri/card0");
	mkdirs("/dev/shm");        // shm_open (musl: plain files here); wlroots keymaps, wl_shm pools
	mkdirs("/dev/pts");        // pty nodes themselves are lxk's (opened by name), the directory is for scans
	mkdirs("/sys/dev/block");  // empty, but libudev-zero's enumerate fails without it
	lx_input_sysfs();
}

// An empty placeholder node (guest path): directory scans see it, opening it is lxk's.
void lx_sysfs_touch(const char *g) {
	char p[1300], d[1300];
	snprintf(p, sizeof p, "%s%s", base, g);
	snprintf(d, sizeof d, "%s", g);
	*strrchr(d, '/') = 0;
	mkdirs(d);
	int fd = open(p, O_WRONLY | O_CREAT | O_CLOEXEC, 0666);
	if (fd >= 0) close(fd);
}

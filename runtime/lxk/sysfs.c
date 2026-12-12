// A static /sys for device discovery (libudev-zero, libdrm, wlroots), written into the guest root at startup:
// real directories, attribute files and relative symlinks, so readdir/readlink/realpath in the guest just work.
//   /sys/devices/platform/lxkdrm             the "GPU" (platform bus, OF-style uevent for libdrm)
//   /sys/devices/platform/lxkdrm/drm/card0   uevent MAJOR=226 MINOR=0 DEVNAME=dri/card0
//   /sys/class/drm/card0, /sys/dev/char/226:0 -> it
// plus an empty /dev/dri/card0 so scans of /dev/dri see the node (opening it is lxk's: drm.c).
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

static void put(const char *g, const char *text) {
	char p[1300], d[1300];
	snprintf(p, sizeof p, "%s%s", base, g);
	snprintf(d, sizeof d, "%s", g);
	*strrchr(d, '/') = 0;
	mkdirs(d);
	int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0444);
	if (fd < 0) { LOG("[lxk] sysfs %s: %s", g, strerror(errno)); return; }
	(void)!write(fd, text, strlen(text));
	close(fd);
}

static void link_(const char *g, const char *target) {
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
	put("/sys/devices/platform/lxkdrm/uevent",
	    "DRIVER=lxkdrm\nOF_NAME=gpu\nOF_FULLNAME=/gpu\nOF_COMPATIBLE_0=fairyland,lxkdrm\nOF_COMPATIBLE_N=1\n"
	    "MODALIAS=of:NgpuT(null)Cfairyland,lxkdrm\n");
	mkdirs("/sys/bus/platform/drivers/lxkdrm");
	mkdirs("/sys/class/drm");
	link_("/sys/devices/platform/lxkdrm/subsystem", "../../../bus/platform");
	link_("/sys/devices/platform/lxkdrm/driver", "../../../bus/platform/drivers/lxkdrm");
	put("/sys/devices/platform/lxkdrm/drm/card0/uevent", "MAJOR=226\nMINOR=0\nDEVNAME=dri/card0\nDEVTYPE=drm_minor\n");
	put("/sys/devices/platform/lxkdrm/drm/card0/dev", "226:0\n");
	link_("/sys/devices/platform/lxkdrm/drm/card0/subsystem", "../../../../../class/drm");
	link_("/sys/devices/platform/lxkdrm/drm/card0/device", "../../../lxkdrm");
	put("/sys/devices/platform/lxkdrm/drm/card0/card0-eDP-1/uevent", "DEVTYPE=drm_connector\n");
	put("/sys/devices/platform/lxkdrm/drm/card0/card0-eDP-1/status", "connected\n");
	put("/sys/devices/platform/lxkdrm/drm/card0/card0-eDP-1/enabled", "enabled\n");
	link_("/sys/devices/platform/lxkdrm/drm/card0/card0-eDP-1/subsystem", "../../../../../../class/drm");
	link_("/sys/class/drm/card0", "../../devices/platform/lxkdrm/drm/card0");
	link_("/sys/class/drm/card0-eDP-1", "../../devices/platform/lxkdrm/drm/card0/card0-eDP-1");
	link_("/sys/dev/char/226:0", "../../devices/platform/lxkdrm/drm/card0");
	mkdirs("/dev/dri");
	char p[1300];
	snprintf(p, sizeof p, "%s/dev/dri/card0", base);
	int fd = open(p, O_WRONLY | O_CREAT | O_CLOEXEC, 0666);
	if (fd >= 0) close(fd);
}

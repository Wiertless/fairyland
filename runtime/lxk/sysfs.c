// A static /sys for device discovery (libudev-zero, libdrm, wlroots), written into the guest root at startup:
// real directories, attribute files and relative symlinks, so readdir/readlink/realpath in the guest just work.
//   /sys/devices/platform/lxkdrm             the "GPU" (platform bus, OF-style uevent for libdrm)
//   /sys/devices/platform/lxkdrm/drm/card0   uevent MAJOR=226 MINOR=0 DEVNAME=dri/card0
//   /sys/class/drm/card0, /sys/dev/char/226:0 -> it
// plus an empty /dev/dri/card0 so scans of /dev/dri see the node (opening it is lxk's: drm.c); input devices:
// input.c (lx_input_sysfs).
// shortcut: contents are fixed at startup; devices that come and go would need real uevents (netlink).
#include "lxk.h"
#include <sys/sysctl.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static char base[1100];
static void cpu_sysfs(void);

static void mkdirs(const char *g) {  // guest path, parents too
	char p[1300];
	snprintf(p, sizeof p, "%s%s", base, g);
	for (char *s = p + strlen(base) + 1; *s; s++)
		if (*s == '/') { *s = 0; mkdir(p, 0755); *s = '/'; }
	mkdir(p, 0755);
}

static void chmod_guest(const char *g, mode_t mode) {
	char p[1300];
	snprintf(p, sizeof p, "%s%s", base, g);
	if (chmod(p, mode)) LOG("[lxk] sysfs %s: %s", g, strerror(errno));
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

// /run is a tmpfs on Linux: pid files and sockets of an earlier run must not survive (daemons take them for live
// ones). shortcut: directories stay, as there is no OpenRC here to make /run/dbus and the like again.
static int run_rm(const char *p, const struct stat *st, int type, struct FTW *f) {
	(void)st;
	if (f->level && type != FTW_D && type != FTW_DP && type != FTW_DNR && unlink(p)) LOG("[lxk] /run: %s: %s", p, strerror(errno));
	return 0;
}

void lx_sysfs_init(const char *root) {
	snprintf(base, sizeof base, "%s", root);
	char run[1300];
	snprintf(run, sizeof run, "%s/run", root);
	nftw(run, run_rm, 16, FTW_PHYS);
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
	// udev db: elogind calls seat0 graphical when a device has the master-of-seat tag
	lx_sysfs_put("/run/udev/data/c226:0", "I:1\nG:seat\nG:master-of-seat\nQ:seat\nQ:master-of-seat\nV:1\n");
	lx_sysfs_touch("/run/udev/tags/master-of-seat/c226:0");
	lx_sysfs_touch("/run/udev/tags/seat/c226:0");
	// names for scans and access(); opening them is fs.c's
	static const char *const nodes[] = {"null", "zero", "random", "urandom", "tty", "ptmx"};
	for (size_t i = 0; i < sizeof nodes / sizeof *nodes; i++) {
		char p[32];
		snprintf(p, sizeof p, "/dev/%s", nodes[i]);
		lx_sysfs_touch(p);
	}
	lx_sysfs_link("/dev/fd", "/proc/self/fd");
	lx_sysfs_link("/dev/stdin", "/proc/self/fd/0");
	lx_sysfs_link("/dev/stdout", "/proc/self/fd/1");
	lx_sysfs_link("/dev/stderr", "/proc/self/fd/2");
	mkdirs("/dev/shm");        // shm_open (musl: plain files here); wlroots keymaps, wl_shm pools
	chmod_guest("/dev/shm", 01777);  // every user's, as Linux mounts it
	mkdirs("/dev/pts");        // pty nodes themselves are lxk's (opened by name), the directory is for scans
	mkdirs("/sys/dev/block");  // empty, but libudev-zero's enumerate fails without it
	mkdirs("/sys/fs/cgroup");  // unified cgroup v2 mount point (mount.c)
	cpu_sysfs();
	lx_blk_init(root);
	lx_input_sysfs();
	lx_snd_sysfs();
	lx_sysfs_power_init();
	lx_sysfs_net_init(root);
	lx_backlight_init(root);
}

// /sys/devices/system/cpu as on Apple silicon Linux (Asahi), matching /proc/cpuinfo (proc.c): efficiency cores
// first, one cluster per core type. Read by glibc/Rust/Chromium CPU counts, lscpu, schedulers (cpu_capacity).
// shortcut: every CPU stays online and there is no cpufreq (iOS gives no frequencies).
static void cpu_sysfs(void) {
	int ncpu = 1, np = 0, ne = 0;
	size_t l = sizeof ncpu;
	sysctlbyname("hw.logicalcpu", &ncpu, &l, NULL, 0);
	l = sizeof np; sysctlbyname("hw.perflevel0.logicalcpu", &np, &l, NULL, 0);
	l = sizeof ne; sysctlbyname("hw.perflevel1.logicalcpu", &ne, &l, NULL, 0);
	if (ncpu < 1) ncpu = 1;
	if (np + ne != ncpu) { np = ncpu; ne = 0; }
	char g[128], v[64];
	snprintf(v, sizeof v, ncpu > 1 ? "0-%d\n" : "0\n", ncpu - 1);
	lx_sysfs_put("/sys/devices/system/cpu/possible", v);
	lx_sysfs_put("/sys/devices/system/cpu/present", v);
	lx_sysfs_put("/sys/devices/system/cpu/online", v);
	lx_sysfs_put("/sys/devices/system/cpu/offline", "\n");
	snprintf(v, sizeof v, "%d\n", ncpu - 1);
	lx_sysfs_put("/sys/devices/system/cpu/kernel_max", v);
	mkdirs("/sys/bus/cpu/devices");
	for (int i = 0; i < ncpu; i++) {
		int eff = i < ne;
		snprintf(g, sizeof g, "/sys/devices/system/cpu/cpu%d/online", i);
		lx_sysfs_put(g, "1\n");
		snprintf(g, sizeof g, "/sys/devices/system/cpu/cpu%d/cpu_capacity", i);
		lx_sysfs_put(g, eff ? "487\n" : "1024\n");  // Asahi M1's values
		snprintf(g, sizeof g, "/sys/devices/system/cpu/cpu%d/regs/identification/midr_el1", i);
		snprintf(v, sizeof v, "0x00000000611f%03x1\n", eff ? 0x022 : 0x023);  // implementer 0x61, variant 1, part, rev 1
		lx_sysfs_put(g, v);
		const char *t[][2] = {{"core_id", ""}, {"cluster_id", ""}, {"physical_package_id", "0"}};
		for (int k = 0; k < 3; k++) {
			snprintf(g, sizeof g, "/sys/devices/system/cpu/cpu%d/topology/%s", i, t[k][0]);
			if (k == 0) snprintf(v, sizeof v, "%d\n", eff ? i : i - ne);
			else if (k == 1) snprintf(v, sizeof v, "%d\n", eff ? 0 : 1);
			else snprintf(v, sizeof v, "0\n");
			lx_sysfs_put(g, v);
		}
		snprintf(g, sizeof g, "/sys/devices/system/cpu/cpu%d/topology/cluster_cpus_list", i);
		if (eff) snprintf(v, sizeof v, ne > 1 ? "0-%d\n" : "0\n", ne - 1);
		else snprintf(v, sizeof v, np > 1 ? "%d-%d\n" : "%d\n", ne, ncpu - 1);
		lx_sysfs_put(g, v);
		// sibling sets, as lists and as hex masks: one thread per core, every CPU in package 0 (lscpu counts these)
		const char *sib[][2] = {{"thread_siblings", "core_cpus"}, {"core_siblings", "package_cpus"}};
		for (int k = 0; k < 2; k++)
			for (int n = 0; n < 2; n++) {
				unsigned long long m = k ? (ncpu >= 64 ? ~0ull : (1ull << ncpu) - 1) : 1ull << i;
				snprintf(g, sizeof g, "/sys/devices/system/cpu/cpu%d/topology/%s", i, sib[k][n]);
				snprintf(v, sizeof v, "%llx\n", m);
				lx_sysfs_put(g, v);
				snprintf(g, sizeof g, "/sys/devices/system/cpu/cpu%d/topology/%s_list", i, sib[k][n]);
				if (k) snprintf(v, sizeof v, ncpu > 1 ? "0-%d\n" : "0\n", ncpu - 1);
				else snprintf(v, sizeof v, "%d\n", i);
				lx_sysfs_put(g, v);
			}
		snprintf(g, sizeof g, "/sys/devices/system/cpu/cpu%d/topology/die_id", i);
		lx_sysfs_put(g, "0\n");
		snprintf(g, sizeof g, "/sys/bus/cpu/devices/cpu%d", i);
		snprintf(v, sizeof v, "../../../devices/system/cpu/cpu%d", i);
		lx_sysfs_link(g, v);
	}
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

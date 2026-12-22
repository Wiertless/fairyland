// One virtual disk for storage UIs (GNOME Settings "Disk Capacity", udisks2/libudev, lsblk, df): the rootfs is a
// host directory, so there is no real block device. We publish vda (major 254, virtio-blk's dynamic major) with one
// partition vda1 holding the root ext4, sized from the host filesystem backing the guest root (statfs).
//   /sys/block/vda -> /sys/devices/virtual/block/vda (+ vda1, queue/, stat), /sys/class/block/*, /sys/dev/block/*
//   /run/udev/data/b254:{0,1}  the udev db entries (ID_FS_*) libudev/udisks read
//   /proc/partitions, /proc/diskstats (proc.c -> lx_blk_proc); /dev/vda, /dev/vda1 placeholder nodes
//   /proc/self/mountinfo + /proc/mounts name / as /dev/vda1 254:1 (mount.c)
// shortcut: capacity is fixed at startup; the /dev nodes are empty regular files (opening them reads nothing), I/O
// counters stay 0; udisksd itself is not run, so GNOME Settings sees the disk only through what libudev/sysfs reads.
#include "lxk.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/param.h>

#define BLK_MAJOR 254
#define PART_START 2048ULL  // sectors: 1 MiB, as fdisk aligns

static void node(const char *name, int minor, int part, unsigned long long start, unsigned long long sectors) {
	char d[200], p[300], v[600];
	snprintf(d, sizeof d, "/sys/devices/virtual/block/%s", part ? "vda/vda1" : "vda");
	const char *dn = part ? "vda1" : "vda";
	(void)name;
#define F(f, ...) do { snprintf(p, sizeof p, "%s/" f, d); snprintf(v, sizeof v, __VA_ARGS__); lx_sysfs_put(p, v); } while (0)
	F("dev", "%d:%d\n", BLK_MAJOR, minor);
	F("size", "%llu\n", sectors);
	F("ro", "0\n");
	F("alignment_offset", "0\n");
	F("discard_alignment", "0\n");
	F("stat", "%8d %8d %8d %8d %8d %8d %8d %8d %8d %8d %8d %8d %8d %8d %8d %8d %8d\n", 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
	F("inflight", "%8d %8d\n", 0, 0);
	F("uevent", "MAJOR=%d\nMINOR=%d\nDEVNAME=%s\nDEVTYPE=%s\n%s", BLK_MAJOR, minor, dn, part ? "partition" : "disk",
	  part ? "PARTN=1\n" : "");
	if (part) {
		F("partition", "1\n");
		F("start", "%llu\n", start);
		snprintf(p, sizeof p, "%s/subsystem", d);
		lx_sysfs_link(p, "../../../../../class/block");
		return;
	}
	snprintf(p, sizeof p, "%s/subsystem", d);
	lx_sysfs_link(p, "../../../../class/block");
	F("removable", "0\n");
	F("hidden", "0\n");
	F("capability", "0\n");
	F("ext_range", "16\n");
	F("range", "16\n");
	F("queue/rotational", "0\n");
	F("queue/logical_block_size", "512\n");
	F("queue/physical_block_size", "4096\n");
	F("queue/hw_sector_size", "512\n");
	F("queue/minimum_io_size", "4096\n");
	F("queue/optimal_io_size", "0\n");
	F("queue/discard_granularity", "0\n");
	F("queue/discard_max_bytes", "0\n");
	F("queue/write_cache", "write back\n");
	F("queue/zoned", "none\n");
	F("queue/read_ahead_kb", "128\n");
	F("queue/max_sectors_kb", "1280\n");
	F("queue/nr_requests", "256\n");
	F("queue/scheduler", "[none]\n");
	F("device/model", "Fairyland disk\n");
	F("device/vendor", "Fairyland\n");
#undef F
}

void lx_blk_init(const char *root) {
	struct statfs s;
	unsigned long long sectors = 2 * 1024 * 1024;  // 1 GiB if the host will not say
	if (!statfs(root, &s) && s.f_blocks) sectors = (unsigned long long)s.f_blocks * s.f_bsize / 512;
	if (sectors <= PART_START) sectors = PART_START + 1;
	node("vda", 0, 0, 0, sectors);
	node("vda1", 1, 1, PART_START, sectors - PART_START);
	lx_sysfs_link("/sys/block/vda", "../devices/virtual/block/vda");
	lx_sysfs_link("/sys/class/block/vda", "../../devices/virtual/block/vda");
	lx_sysfs_link("/sys/class/block/vda1", "../../devices/virtual/block/vda/vda1");
	lx_sysfs_link("/sys/dev/block/254:0", "../../devices/virtual/block/vda");
	lx_sysfs_link("/sys/dev/block/254:1", "../../devices/virtual/block/vda/vda1");
	lx_sysfs_put("/run/udev/data/b254:0",
	    "I:1\nE:ID_PART_TABLE_TYPE=gpt\nE:ID_MODEL=Fairyland_disk\nE:ID_SERIAL=fairyland-vda\n");
	lx_sysfs_put("/run/udev/data/b254:1",
	    "I:1\nE:ID_FS_TYPE=ext4\nE:ID_FS_USAGE=filesystem\nE:ID_PART_ENTRY_NUMBER=1\n"
	    "E:ID_PART_ENTRY_SCHEME=gpt\nE:ID_PART_ENTRY_OFFSET=2048\n");
	lx_sysfs_touch("/dev/vda");
	lx_sysfs_touch("/dev/vda1");
}

// /proc/partitions (diskstats=0) or /proc/diskstats; the size is read back from our own sysfs file.
void lx_blk_proc(FILE *f, int diskstats) {
	char hp[1200], b[64] = "";
	unsigned long long n = 0;
	if (!lx_path(-100, "/sys/block/vda/size", hp, sizeof hp)) {
		FILE *s = fopen(hp, "r");
		if (s) { if (fgets(b, sizeof b, s)) n = strtoull(b, NULL, 10); fclose(s); }
	}
	if (diskstats) {
		fprintf(f, "%4d %7d vda 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0\n", BLK_MAJOR, 0);
		fprintf(f, "%4d %7d vda1 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0\n", BLK_MAJOR, 1);
		return;
	}
	fprintf(f, "major minor  #blocks  name\n\n%4d %7d %10llu vda\n%4d %7d %10llu vda1\n", BLK_MAJOR, 0, n / 2, BLK_MAJOR, 1,
	        n > PART_START ? (n - PART_START) / 2 : 0);
}

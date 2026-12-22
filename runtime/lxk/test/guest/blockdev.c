// The virtual disk (sysfs_block.c): /sys/block/vda/size matches /proc/partitions and df-style statfs on /,
// /sys/class/block/vda1 and /sys/dev/block/254:1 resolve, the udev db entry exists, and / is /dev/vda1 254:1 in
// mountinfo. Prints "blockdev ok".
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <unistd.h>

static int fail(const char *w) { printf("blockdev FAIL %s\n", w); fflush(stdout); return 1; }

static ssize_t slurp(const char *path, char *buf, size_t cap) {
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) return -1;
	ssize_t n = read(fd, buf, cap - 1);
	close(fd);
	if (n >= 0) buf[n] = 0;
	return n;
}

int main(void) {
	char b[4096], t[256];
	struct stat st;
	struct statfs sf;
	if (slurp("/sys/block/vda/size", b, sizeof b) <= 0) return fail("size");
	unsigned long long sectors = strtoull(b, NULL, 10);
	if (statfs("/", &sf)) return fail("statfs");
	if (sectors != (unsigned long long)sf.f_blocks * sf.f_bsize / 512) return fail("size != statfs");
	if (slurp("/sys/block/vda/removable", b, sizeof b) < 1 || b[0] != '0') return fail("removable");
	if (slurp("/sys/block/vda/queue/rotational", b, sizeof b) < 1 || b[0] != '0') return fail("rotational");
	if (slurp("/sys/block/vda/stat", b, sizeof b) < 10) return fail("stat");
	if (slurp("/sys/class/block/vda1/partition", b, sizeof b) < 1) return fail("class/block/vda1");
	if (slurp("/sys/dev/block/254:1/uevent", b, sizeof b) < 0 || !strstr(b, "DEVNAME=vda1")) return fail("dev/block uevent");
	ssize_t l = readlink("/sys/block/vda", t, sizeof t - 1);
	if (l <= 0 || !strstr((t[l] = 0, t), "block/vda")) return fail("block link");
	if (slurp("/proc/partitions", b, sizeof b) <= 0 || !strstr(b, " vda1\n")) return fail("/proc/partitions");
	{
		unsigned long long blocks;
		char *p = strstr(b, "254       0");
		if (!p || sscanf(p, "254 0 %llu", &blocks) != 1 || blocks != sectors / 2) return fail("partitions size");
	}
	if (slurp("/proc/diskstats", b, sizeof b) <= 0 || !strstr(b, " vda ")) return fail("/proc/diskstats");
	if (slurp("/run/udev/data/b254:1", b, sizeof b) <= 0 || !strstr(b, "ID_FS_TYPE=ext4")) return fail("udev db");
	if (stat("/dev/vda1", &st)) return fail("/dev/vda1");
	if (slurp("/proc/self/mountinfo", b, sizeof b) <= 0 || !strstr(b, " 254:1 / / ") || !strstr(b, "/dev/vda1")) return fail("mountinfo");
	if (slurp("/proc/mounts", b, sizeof b) <= 0 || strncmp(b, "/dev/vda1 / ext4 ", 17)) return fail("mounts");
	puts("blockdev ok");
	return 0;
}

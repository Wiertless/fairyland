// Synthetic /proc files. Content is generated on open into an unlinked temp file (cfg->cache), so read/lseek/fstat
// work unchanged. CPU features come from Darwin's hw.optional sysctls and also feed AT_HWCAP/AT_HWCAP2.
#include "lxk.h"
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

static int has1(const char *name);
static int has(const char *name) {
	if (!strcmp(name, "hw.optional.AdvSIMD")) return has1(name) || has1("hw.optional.neon");
	return has1(name);
}

static int has1(const char *name) {
	int v = 0;
	size_t n = sizeof v;
	return !sysctlbyname(name, &v, &n, NULL, 0) && v;
}

// Linux arm64 hwcap bit, cpuinfo name, Darwin sysctl. Not advertised: cpuid (MRS of ID registers is not emulated),
// paca/pacg (no per-process PAC keys for guests), ssbs/evtstrm, sve (none on Apple cores).
static const struct { int word, bit; const char *name, *sysctl; } FEAT[] = {
	{1, 0, "fp", "hw.optional.floatingpoint"}, {1, 1, "asimd", "hw.optional.AdvSIMD"},
	{1, 3, "aes", "hw.optional.arm.FEAT_AES"}, {1, 4, "pmull", "hw.optional.arm.FEAT_PMULL"},
	{1, 5, "sha1", "hw.optional.arm.FEAT_SHA1"}, {1, 6, "sha2", "hw.optional.arm.FEAT_SHA256"},
	{1, 7, "crc32", "hw.optional.armv8_crc32"}, {1, 8, "atomics", "hw.optional.arm.FEAT_LSE"},
	{1, 9, "fphp", "hw.optional.arm.FEAT_FP16"}, {1, 10, "asimdhp", "hw.optional.arm.FEAT_FP16"},
	{1, 12, "asimdrdm", "hw.optional.arm.FEAT_RDM"}, {1, 13, "jscvt", "hw.optional.arm.FEAT_JSCVT"},
	{1, 14, "fcma", "hw.optional.arm.FEAT_FCMA"}, {1, 15, "lrcpc", "hw.optional.arm.FEAT_LRCPC"},
	{1, 16, "dcpop", "hw.optional.arm.FEAT_DPB"}, {1, 17, "sha3", "hw.optional.arm.FEAT_SHA3"},
	{1, 20, "asimddp", "hw.optional.arm.FEAT_DotProd"}, {1, 21, "sha512", "hw.optional.arm.FEAT_SHA512"},
	{1, 23, "asimdfhm", "hw.optional.arm.FEAT_FHM"}, {1, 24, "dit", "hw.optional.arm.FEAT_DIT"},
	{1, 25, "uscat", "hw.optional.arm.FEAT_LSE2"}, {1, 26, "ilrcpc", "hw.optional.arm.FEAT_LRCPC2"},
	{1, 27, "flagm", "hw.optional.arm.FEAT_FlagM"}, {1, 29, "sb", "hw.optional.arm.FEAT_SB"},
	{2, 0, "dcpodp", "hw.optional.arm.FEAT_DPB2"}, {2, 7, "flagm2", "hw.optional.arm.FEAT_FlagM2"},
	{2, 8, "frint", "hw.optional.arm.FEAT_FRINTTS"},
};

void lx_hwcaps(uint64_t *hwcap, uint64_t *hwcap2) {
	*hwcap = *hwcap2 = 0;
	for (size_t i = 0; i < sizeof FEAT / sizeof *FEAT; i++)
		if (has(FEAT[i].sysctl)) *(FEAT[i].word == 1 ? hwcap : hwcap2) |= 1ull << FEAT[i].bit;
}

static int sysint(const char *name, int dflt) {
	int v = 0;
	size_t n = sizeof v;
	return sysctlbyname(name, &v, &n, NULL, 0) ? dflt : v;
}

void lx_meminfo(uint64_t *total, uint64_t *avail) {
	uint64_t mem = 0;
	size_t n = sizeof mem;
	sysctlbyname("hw.memsize", &mem, &n, NULL, 0);
	*total = mem;
	vm_statistics64_data_t vs;
	mach_msg_type_number_t cnt = HOST_VM_INFO64_COUNT;
	vm_size_t pg = 16384;
	host_page_size(mach_host_self(), &pg);
	*avail = host_statistics64(mach_host_self(), HOST_VM_INFO64, (host_info64_t)&vs, &cnt) == KERN_SUCCESS
	             ? (uint64_t)(vs.free_count + vs.inactive_count + vs.purgeable_count) * pg : mem / 2;
	if (*avail > mem) *avail = mem;
}

static void gen_cpuinfo(FILE *f) {
	char feats[512] = "";
	for (size_t i = 0; i < sizeof FEAT / sizeof *FEAT; i++)
		if (has(FEAT[i].sysctl) && !strstr(feats, FEAT[i].name)) { strcat(feats, FEAT[i].name); strcat(feats, " "); }
	if (*feats) feats[strlen(feats) - 1] = 0;
	// Apple cores: implementer 0x61. Efficiency cores first (cpu0 is an E core on Apple silicon Linux).
	// Part numbers per core type are Asahi's (M1: 0x022 Icestorm, 0x023 Firestorm). [VERIFY: other chips]
	int ncpu = sysint("hw.logicalcpu", 1), np = sysint("hw.perflevel0.logicalcpu", 0), ne = sysint("hw.perflevel1.logicalcpu", 0);
	if (np + ne != ncpu) { np = ncpu; ne = 0; }
	for (int i = 0; i < ncpu; i++) {
		int eff = i < ne;
		fprintf(f, "processor\t: %d\nBogoMIPS\t: 48.00\nFeatures\t: %s\nCPU implementer\t: 0x61\n"
		           "CPU architecture: 8\nCPU variant\t: 0x1\nCPU part\t: 0x%03x\nCPU revision\t: 1\n\n",
		        i, feats, eff ? 0x022 : 0x023);
	}
	char brand[128] = "Apple", machine[64] = "";
	size_t n = sizeof brand;
	sysctlbyname("machdep.cpu.brand_string", brand, &n, NULL, 0);
	n = sizeof machine;
	sysctlbyname("hw.machine", machine, &n, NULL, 0);  // iPad13,16 on iOS; arm64 on macOS
	fprintf(f, "Model\t\t: %s%s%s%s\n", brand, *machine ? " (" : "", machine, *machine ? ")" : "");
}

static void gen_meminfo(FILE *f) {
	uint64_t total, avail;
	lx_meminfo(&total, &avail);
	fprintf(f, "MemTotal:       %8llu kB\nMemFree:        %8llu kB\nMemAvailable:   %8llu kB\nBuffers:               0 kB\n"
	           "Cached:                0 kB\nSwapCached:            0 kB\nSwapTotal:             0 kB\nSwapFree:              0 kB\n",
	        (unsigned long long)total / 1024, (unsigned long long)avail / 1024, (unsigned long long)avail / 1024);
}

// Returns an fd with the content of /proc path `g`, -2 (ENOENT) if lxk does not provide it, or 1 if `g` is not
// under /proc (the caller opens the real file).
long lx_proc_open(const char *g) {
	if (strncmp(g, "/proc/", 6)) return 1;
	const char *p = g + 6;
	char tmp[1200];
	snprintf(tmp, sizeof tmp, "%s/.proc.%d.%ld", lxk_cfg->cache, getpid(), (long)pthread_mach_thread_np(pthread_self()));
	int fd = open(tmp, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0444);
	if (fd < 0) return lx_err(errno);
	unlink(tmp);
	FILE *f = fdopen(dup(fd), "w");
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	extern char lx_exe_path[];
	if (!strcmp(p, "cpuinfo")) gen_cpuinfo(f);
	else if (!strcmp(p, "meminfo")) gen_meminfo(f);
	else if (!strcmp(p, "version")) fprintf(f, "Linux version 6.6.0-fairyland (lxk) #1 SMP\n");
	else if (!strcmp(p, "uptime")) fprintf(f, "%ld.%02ld 0.00\n", (long)ts.tv_sec, ts.tv_nsec / 10000000);
	else if (!strcmp(p, "loadavg")) {
		double l[3] = {0};
		getloadavg(l, 3);
		fprintf(f, "%.2f %.2f %.2f 1/1 %d\n", l[0], l[1], l[2], getpid());
	} else if (!strcmp(p, "mounts") || !strcmp(p, "self/mounts"))
		fprintf(f, "/dev/root / ext4 rw,relatime 0 0\nproc /proc proc rw 0 0\ndevtmpfs /dev devtmpfs rw 0 0\ntmpfs /dev/shm tmpfs rw 0 0\n");  // not "rootfs": df hides that
	else if (!strcmp(p, "filesystems")) fprintf(f, "nodev\tproc\n\text4\n");
	else if (!strcmp(p, "sys/kernel/overflowuid") || !strcmp(p, "sys/kernel/overflowgid")) fprintf(f, "65534\n");
	else if (!strcmp(p, "sys/kernel/osrelease")) fprintf(f, "6.6.0-fairyland\n");
	else if (!strcmp(p, "self/cmdline") || !strcmp(p, "self/comm")) {
		const char *b = strrchr(lx_exe_path, '/');
		b = b ? b + 1 : lx_exe_path;
		if (p[5] == 'c' && p[6] == 'o') fprintf(f, "%.15s\n", b);
		else fwrite(lx_exe_path, 1, strlen(lx_exe_path) + 1, f);
	} else {
		fclose(f);
		close(fd);
		return -2;
	}
	fclose(f);
	lseek(fd, 0, SEEK_SET);
	return fd;
}

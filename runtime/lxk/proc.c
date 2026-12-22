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

// /proc/self/maps and smaps from the vma records (dead code ranges are not shown). Dev/inode are 0: only the path is known.
static void gen_maps(FILE *f, int smaps) {
	for (int i = 0; i < lx_nvma; i++) {
		const struct lx_vma *v = &lx_vmas[i];
		if (v->kind == LX_VMA_DEAD) continue;
		const char *pt = v->path ? v->path : "";
		fprintf(f, "%08llx-%08llx %c%c%c%c %08llx 00:00 0 %s%s\n", (unsigned long long)v->start, (unsigned long long)v->end,
		        v->prot & 1 ? 'r' : '-', v->prot & 2 ? 'w' : '-', v->prot & 4 ? 'x' : '-', v->kind == LX_VMA_SHARED ? 's' : 'p',
		        (unsigned long long)(v->off < 0 ? 0 : v->off), *pt ? "                          " : "", pt);
		if (!smaps) continue;
		unsigned long kb = (unsigned long)((v->end - v->start) >> 10), rss = v->prot ? kb : 0;
		int ro = v->kind != LX_VMA_SHARED && !(v->prot & 2);
		fprintf(f, "Size:           %8lu kB\nKernelPageSize: %8d kB\nMMUPageSize:    %8d kB\nRss:            %8lu kB\n"
		           "Pss:            %8lu kB\nShared_Clean:          0 kB\nShared_Dirty:          0 kB\nPrivate_Clean:  %8lu kB\n"
		           "Private_Dirty:  %8lu kB\nReferenced:     %8lu kB\nAnonymous:      %8lu kB\nLazyFree:              0 kB\n"
		           "AnonHugePages:         0 kB\nShmemPmdMapped:        0 kB\nFilePmdMapped:         0 kB\nShared_Hugetlb:        0 kB\n"
		           "Private_Hugetlb:       0 kB\nSwap:                  0 kB\nSwapPss:               0 kB\nLocked:                0 kB\n"
		           "THPeligible:           0\nVmFlags: %s%s%s%s\n",
		        kb, 16, 16, rss, rss, ro ? rss : 0, ro ? 0 : rss, rss, v->file || v->path ? 0 : rss,
		        v->prot & 1 ? "rd " : "", v->prot & 2 ? "wr " : "", v->prot & 4 ? "ex " : "", v->kind == LX_VMA_SHARED ? "sh mr mw me ms" : "mr mw me");
	}
}

static void gen_meminfo(FILE *f) {
	uint64_t total, avail;
	lx_meminfo(&total, &avail);
	fprintf(f, "MemTotal:       %8llu kB\nMemFree:        %8llu kB\nMemAvailable:   %8llu kB\nBuffers:               0 kB\n"
	           "Cached:                0 kB\nSwapCached:            0 kB\nActive:                0 kB\nInactive:              0 kB\n"
	           "SwapTotal:             0 kB\nSwapFree:              0 kB\nDirty:                 0 kB\nWriteback:             0 kB\n"
	           "AnonPages:             0 kB\nMapped:                0 kB\nShmem:                 0 kB\nSlab:                  0 kB\n"
	           "CommitLimit:    %8llu kB\nCommitted_AS:          0 kB\nVmallocTotal:   %8llu kB\n"
	           "HugePages_Total:       0\nHugePages_Free:        0\nHugePages_Rsvd:        0\nHugePages_Surp:        0\nHugepagesize:      32768 kB\n",
	        (unsigned long long)total / 1024, (unsigned long long)avail / 1024, (unsigned long long)avail / 1024,
	        (unsigned long long)total / 1024, 1ull << 28);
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
	else if (!strcmp(p, "self/maps")) gen_maps(f, 0);
	else if (!strcmp(p, "self/smaps")) gen_maps(f, 1);
	else if (!strcmp(p, "version")) fprintf(f, "Linux version 6.6.0-fairyland (lxk) #1 SMP\n");
	else if (!strcmp(p, "uptime")) fprintf(f, "%ld.%02ld 0.00\n", (long)ts.tv_sec, ts.tv_nsec / 10000000);
	else if (!strcmp(p, "loadavg")) {
		double l[3] = {0};
		getloadavg(l, 3);
		fprintf(f, "%.2f %.2f %.2f 1/1 %d\n", l[0], l[1], l[2], getpid());
	} else if (!strcmp(p, "mounts") || !strcmp(p, "self/mounts"))
		fprintf(f, "rootfs / rootfs rw 0 0\nproc /proc proc rw 0 0\ndevtmpfs /dev devtmpfs rw 0 0\n");
	else if (!strcmp(p, "filesystems")) fprintf(f, "nodev\tproc\n\text4\n");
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

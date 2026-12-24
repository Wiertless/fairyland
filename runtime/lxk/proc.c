// Synthetic /proc files. Content is generated on open into an unlinked temp file (cfg->cache), so read/lseek/fstat
// work unchanged. CPU features come from Darwin's hw.optional sysctls and also feed AT_HWCAP/AT_HWCAP2.
#include "lxk.h"
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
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

// prctl(PR_SET_VMA) names of anonymous memory. shortcut: 64 of them, a line shows the first that overlaps it, and a
// fork child does not have them
static struct { uint64_t start, end; char name[80]; } vmnames[64];
static pthread_mutex_t vmname_lock = PTHREAD_MUTEX_INITIALIZER;
void lx_vma_name(uint64_t addr, uint64_t len, const char *name) {
	static unsigned next;
	pthread_mutex_lock(&vmname_lock);
	int at = -1;
	for (int i = 0; i < 64; i++) {
		if (vmnames[i].start < addr + len && vmnames[i].end > addr) vmnames[i].end = 0;
		if (!vmnames[i].end && at < 0) at = i;
	}
	if (at < 0) at = (int)(next++ % 64);
	vmnames[at].start = addr, vmnames[at].end = name ? addr + len : 0;
	snprintf(vmnames[at].name, sizeof vmnames[at].name, "%s", name ? name : "");
	pthread_mutex_unlock(&vmname_lock);
}

// /proc/self/maps and smaps from the vma records (dead code ranges are not shown). Dev/inode are 0: only the path is known.
static void gen_maps(FILE *f, int smaps) {
	for (int i = 0; i < lx_nvma; i++) {
		const struct lx_vma *v = &lx_vmas[i];
		if (v->kind == LX_VMA_DEAD) continue;
		const char *pt = v->path ? v->path : "";
		char anon[96];
		for (int k = 0; !v->path && k < 64; k++)
			if (vmnames[k].end > v->start && vmnames[k].start < v->end) {
				snprintf(anon, sizeof anon, "[anon:%s]", vmnames[k].name);
				pt = anon;
				break;
			}
		fprintf(f, "%08llx-%08llx %c%c%c%c %08llx 00:00 0 %s%s\n", (unsigned long long)v->start, (unsigned long long)v->end,
		        v->prot & 1 ? 'r' : '-', v->prot & 2 ? 'w' : '-', v->prot & 4 ? 'x' : '-', v->kind == LX_VMA_SHARED ? 's' : 'p',
		        (unsigned long long)(v->off < 0 ? 0 : v->off), *pt ? "                          " : "", pt);
		if (!smaps) continue;
		unsigned long kb = (unsigned long)((v->end - v->start) >> 10), rss = v->prot ? kb : 0;
		int ro = v->kind != LX_VMA_SHARED && !(v->prot & 2);
		// a fork child shares its private memory until it writes (shortcut: also after that). redis looks for this
		unsigned long cow = v->sparse == LX_SPARSE_IMG && !ro ? rss : 0;
		fprintf(f, "Size:           %8lu kB\nKernelPageSize: %8d kB\nMMUPageSize:    %8d kB\nRss:            %8lu kB\n"
		           "Pss:            %8lu kB\nShared_Clean:          0 kB\nShared_Dirty:   %8lu kB\nPrivate_Clean:  %8lu kB\n"
		           "Private_Dirty:  %8lu kB\nReferenced:     %8lu kB\nAnonymous:      %8lu kB\nLazyFree:              0 kB\n"
		           "AnonHugePages:         0 kB\nShmemPmdMapped:        0 kB\nFilePmdMapped:         0 kB\nShared_Hugetlb:        0 kB\n"
		           "Private_Hugetlb:       0 kB\nSwap:                  0 kB\nSwapPss:               0 kB\nLocked:                0 kB\n"
		           "THPeligible:           0\nVmFlags: %s%s%s%s\n",
		        kb, 16, 16, rss, rss, cow, ro ? rss : 0, ro || cow ? 0 : rss, rss, v->path ? 0 : rss,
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

// ---- processes: /proc/PID/..., /proc/self, /proc/stat ----
// What a process shows comes from the kernel server (kernel.c, lk_pinfo): pushed by each process at exec, chdir and
// PR_SET_NAME, copied from the parent at fork. A process's own CPU time, RSS, threads and cwd are read locally.

int lx_proc_tmp(void) {
	static _Atomic unsigned seq;
	char tmp[1200];
	snprintf(tmp, sizeof tmp, "%s/.proc.%d.%ld.%u", lxk_cfg->cache, getpid(), (long)pthread_mach_thread_np(pthread_self()), seq++);
	int fd = open(tmp, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0444);
	if (fd < 0) return (int)lx_err(errno);
	unlink(tmp);
	if (fd < 3) {  // host 0-2 can be free (spawned children): 1 would read as lx_proc_open's "not /proc"
		int d = fcntl(fd, F_DUPFD_CLOEXEC, 3);
		close(fd);
		fd = d < 0 ? (int)lx_err(errno) : d;
	}
	return fd;
}

// This process's last exec (for the server; pushed again after connecting, lx_proc_push) and its name
static uint8_t *execinfo;
static size_t execlen;
static char comm[16];

static size_t vec(char *const v[], uint8_t *out) {  // NUL-separated strings; out NULL: their size
	size_t n = 0;
	for (int i = 0; v && v[i]; i++) {
		size_t l = strlen(v[i]) + 1;
		if (out) memcpy(out + n, v[i], l);
		n += l;
	}
	return n;
}

void lx_proc_exec(const char *exe, const char *execfn, char *const argv[], char *const envp[]) {
	char hp[1200];
	const char *g = lx_path(-100, exe, hp, sizeof hp) ? NULL : lx_guest_of_host(hp);  // symlinks resolved
	// comm: the name execve was given (a script's, not its interpreter's); by fd alone, the loaded file's
	const char *named = !strncmp(execfn, "/dev/fd/", 8) && !strchr(execfn + 8, '/') && g ? g : execfn;
	const char *b = strrchr(named, '/');
	snprintf(comm, sizeof comm, "%s", b ? b + 1 : named);
	uint32_t len[5];  // comm, exe, cwd, cmdline, environ (kernel.c srv_setinfo)
	char *const strs[2][2] = {{(char *)(g ? g : exe), NULL}, {(char *)lx_fs_cwd(), NULL}};
	char *const *v[4] = {strs[0], strs[1], argv, envp};
	len[0] = (uint32_t)strlen(comm);
	size_t total = sizeof len + len[0];
	for (int k = 0; k < 4; k++) total += len[k + 1] = (uint32_t)vec(v[k], NULL);
	uint8_t *info = realloc(execinfo, total), *o;
	if (!info) return;
	execinfo = info;
	execlen = total;
	memcpy(info, len, sizeof len);
	memcpy(info + sizeof len, comm, len[0]);
	o = info + sizeof len + len[0];
	for (int k = 0; k < 4; k++) o += vec(v[k], o);
	lx_proc_push();
}

void lx_proc_forget(void) { comm[0] = 0; }

void lx_proc_push(void) { if (execlen) lk_setinfo(LK_INFO_EXEC, execinfo, execlen); }

void lx_proc_set_comm(const char *name) {
	snprintf(comm, sizeof comm, "%s", name);  // 15 characters, as Linux's TASK_COMM_LEN
	lk_setinfo(LK_INFO_COMM, comm, strlen(comm));
}

void lx_proc_cwd_changed(void) {
	const char *c = lx_fs_cwd();
	lk_setinfo(LK_INFO_CWD, c, strlen(c) + 1);
}

struct pinfo {
	struct lk_pinfo i;
	const char *s[4];  // exe, cwd, cmdline, environ (i.len[k] bytes)
	char *buf;
	int threads;
	uint64_t vsize;
};

static int is_self(int pid) { return pid == lx_getpid(); }

// Kernel-server records: of pid (0: all; full: with strings and host numbers). Returns the count, buffer in *out.
static long precs(int pid, int full, char **out, size_t *n) {
	int fd = -1;
	long c = lk_procinfo(pid, full, &fd);
	*out = NULL;
	if (c < 0 || fd < 0) { if (fd >= 0) close(fd); return c < 0 ? c : -5; }
	struct stat st;
	*n = fstat(fd, &st) ? 0 : (size_t)st.st_size;
	*out = malloc(*n + 1);
	if (!*out || pread(fd, *out, *n, 0) != (ssize_t)*n) c = -5;
	close(fd);
	if (c < 0) { free(*out); *out = NULL; }
	return c;
}

static void pfree(struct pinfo *p) { free(p->buf); }

static int pget(int pid, struct pinfo *p) {  // 0, or -ESRCH
	size_t n;
	memset(p, 0, sizeof *p);
	if (precs(pid, 1, &p->buf, &n) <= 0 || n < sizeof p->i) { pfree(p); return -3; }
	memcpy(&p->i, p->buf, sizeof p->i);
	size_t at = sizeof p->i;
	for (int k = 0; k < 4; k++) {
		if (p->i.len[k] > n - at) p->i.len[k] = (uint32_t)(n - at);
		p->s[k] = p->i.len[k] ? p->buf + at : "";
		at += p->i.len[k];
	}
	p->threads = 1;  // shortcut: other processes' thread counts are not tracked
	p->vsize = p->i.rss;  // shortcut: other processes' guest mappings are not known here
	if (is_self(pid)) {
		struct rusage ru;
		if (!getrusage(RUSAGE_SELF, &ru)) {
			p->i.utime_ns = (uint64_t)ru.ru_utime.tv_sec * 1000000000u + (uint64_t)ru.ru_utime.tv_usec * 1000;
			p->i.stime_ns = (uint64_t)ru.ru_stime.tv_sec * 1000000000u + (uint64_t)ru.ru_stime.tv_usec * 1000;
		}
		mach_task_basic_info_data_t ti;
		mach_msg_type_number_t cnt = MACH_TASK_BASIC_INFO_COUNT;
		if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, (task_info_t)&ti, &cnt) == KERN_SUCCESS) p->i.rss = ti.resident_size;
		p->threads = lx_thread_count();
		p->vsize = lx_vm_size();
		p->s[1] = lx_fs_cwd();
		p->i.len[1] = (uint32_t)strlen(p->s[1]) + 1;
	}
	return 0;
}

static int alive(int pid) {
	if (is_self(pid)) return 1;
	char *b;
	size_t n;
	long c = precs(pid, 0, &b, &n);
	free(b);
	return c > 0;
}

// ---- threads and fds (/proc/PID/syscall, wchan, fd/, task/): only the process itself knows them, so it writes
// them as text (lx_proc_dbg; other processes get it through the kernel server, K_PROCDBG):
//   T <tid> <wchan> <the syscall file's line>     per thread, main first
//   F <fd> <what /proc/PID/fd/<fd> links to>      per open fd

// The kernel function Linux would show a thread blocked in syscall sc[0] waiting in (symbolic, as wchan prints)
static const char *wchan_of(const uint64_t *sc) {
	switch ((long)sc[0]) {
	case 63: case 65: case 67: case 69: case 64: case 66: case 68: case 70: {  // read*, write* (odd: read)
		struct stat st;
		int h = lx_fd_host((int)sc[1]);
		if (h >= 0 && !fstat(h, &st) && S_ISFIFO(st.st_mode)) return sc[0] & 1 ? "pipe_read" : "pipe_write";
		return "wait_woken";  // tty, socket
	}
	case 95: case 260: return "do_wait";
	case 98: return "futex_wait_queue";
	case 22: case 441: return "ep_poll";
	case 101: case 115: return "hrtimer_nanosleep";
	case 73: return "do_sys_poll";
	case 72: return "do_select";
	case 133: return "sigsuspend";
	case 202: case 242: return "wait_woken";  // accept
	}
	return "0";
}

void lx_proc_dbg(FILE *f) {
	struct lx_tsnap *t = malloc(256 * sizeof *t);
	int n = t ? lx_thread_snap(t, 256) : 0;  // shortcut: 256 threads shown, upgrade with a guest that has more
	for (int i = 0; i < n; i++) {
		char name[16];
		if (t[i].tid != lx_main_thread->tid && !lx_thread_comm(t[i].tid, name))
			fprintf(f, "N %d %.*s\n", t[i].tid, (int)strcspn(name, "\n"), name);
		const uint64_t *c = t[i].sc;
		fprintf(f, "T %d %s ", t[i].tid, t[i].in_sys ? wchan_of(c) : "0");
		if (!t[i].in_sys) fprintf(f, "running\n");
		else fprintf(f, "%lld 0x%llx 0x%llx 0x%llx 0x%llx 0x%llx 0x%llx 0x%llx 0x%llx\n", (long long)c[0],
		             (unsigned long long)c[1], (unsigned long long)c[2], (unsigned long long)c[3],
		             (unsigned long long)c[4], (unsigned long long)c[5], (unsigned long long)c[6],
		             (unsigned long long)c[7], (unsigned long long)c[8]);
	}
	free(t);
	char g[1200];
	for (int i = 0; i < LX_MAXFD; i++)
		if (lx_fd_host(i) >= 0 && !lx_fd_guest_path(i, g, sizeof g) && !strchr(g, '\n')) fprintf(f, "F %d %s\n", i, g);
}

// pid's lx_proc_dbg text (malloc'd), NULL if it cannot be had
static char *dbg_get(int pid) {
	char *b = NULL;
	size_t n = 0, cap = 4096;
	if (is_self(pid)) {
		FILE *f = open_memstream(&b, &n);
		if (!f) return NULL;
		lx_proc_dbg(f);
		fclose(f);
		return b;
	}
	int fd = -1;
	if (lk_procdbg(pid, &fd) < 0 || fd < 0) { if (fd >= 0) close(fd); return NULL; }
	if (!(b = malloc(cap + 1))) { close(fd); return NULL; }
	for (;;) {
		struct pollfd pf = {fd, POLLIN, 0};
		// shortcut: a process that does not answer within 2 s (stopped, or suspended by iOS) shows what came so far
		if (poll(&pf, 1, 2000) <= 0) break;
		if (n == cap) {
			char *nb = cap < (1u << 20) ? realloc(b, (cap *= 2) + 1) : NULL;
			if (!nb) break;
			b = nb;
		}
		ssize_t k = read(fd, b + n, cap - n);
		if (k <= 0) break;
		n += (size_t)k;
	}
	close(fd);
	b[n] = 0;
	return b;
}

// The line of b starting with "<kind> <id> " (kind 'T': thread, 'F': fd), past that prefix; NULL if none
static const char *dbg_line(const char *b, char kind, int id) {
	char pre[24];
	int pl = snprintf(pre, sizeof pre, "%c %d ", kind, id);
	for (const char *l = b; l && *l; l = strchr(l, '\n'), l = l ? l + 1 : NULL)
		if (!strncmp(l, pre, (size_t)pl)) return l + pl;
	return NULL;
}

// Thread tid of process pid (tid 0: the main thread) in b, past "T <tid> ". A vfork child's pid is no thread of
// its host process: it gets the first (main) one. shortcut: a vfork child shows its host process's main thread,
// upgrade when a vfork child runs long enough to be debugged.
static const char *dbg_thread(const char *b, int pid, int tid) {
	const char *l = b ? dbg_line(b, 'T', tid ? tid : pid) : NULL;
	if (!l && (!tid || tid == pid) && b && !strncmp(b, "T ", 2)) l = strchr(b + 2, ' ') + 1;  // main comes first
	return l;
}

int lx_proc_tids(int pid, FILE *f) {
	char *b = dbg_get(pid);
	int n = 0;
	// no line of its own: a vfork child (b is its host process) or a process still starting
	if (b && dbg_line(b, 'T', pid))
		for (const char *l = b; l && *l; l = strchr(l, '\n'), l = l ? l + 1 : NULL)
			if (!strncmp(l, "T ", 2)) { n++; if (f) fprintf(f, "%d\n", atoi(l + 2)); }
	free(b);
	if (!n) { n = 1; if (f) fprintf(f, "%d\n", pid); }
	return n;
}

void lx_proc_usage(int pid, uint64_t use[3]) {
	struct pinfo p;
	if (pget(pid, &p)) return;
	use[0] += p.i.utime_ns;
	use[1] += p.i.stime_ns;
	use[2] += p.i.rss;
	pfree(&p);
}

static int exists(int pid, int tid) {  // process pid, and its thread tid unless 0
	if (!pid) return 1;
	if (!alive(pid)) return 0;
	if (!tid || tid == pid) return 1;
	char *b = dbg_get(pid);
	int ok = b && dbg_line(b, 'T', tid);
	free(b);
	return ok;
}

const char *lx_proc_comm(void) {
	if (!*comm) {  // a forked child before its own exec/PR_SET_NAME: the name the server copied from the parent
		struct pinfo p;
		if (!pget(lx_getpid(), &p)) snprintf(comm, sizeof comm, "%s", p.i.comm);
		pfree(&p);
	}
	return comm;
}

enum { P_NONE, P_FILE, P_DIR, P_LINK };
static const char *const PID_FILES[] = {"stat", "status", "cmdline", "comm", "statm", "environ", "mounts", "mountinfo",
                                         "cgroup", "auxv", "syscall", "wchan", "maps", "smaps", "limits"};
static const char *const TOP_FILES[] = {"cpuinfo", "meminfo", "version", "uptime", "loadavg", "mounts", "mountinfo",
                                         "cgroups", "filesystems", "stat", "partitions", "diskstats", "cmdline",
                                         "swaps", "devices", "net", "sysvipc", "asound"};

// Guest path g under /proc: -1 if not; else P_*, *pid the process it is about (0: none), *rest what follows "PID/"
// (or the top-level name), *tid the thread for task/TID/... and thread-self/... (else 0). task/TID/X is the
// process's X (threads share it) except syscall, wchan, and the pid in stat and status.
static int classify(const char *g, int *pid, int *tid, const char **rest) {
	if (strncmp(g, "/proc", 5) || (g[5] && g[5] != '/')) return -1;
	const char *p = g[5] ? g + 6 : "";
	char *end;
	*pid = *tid = 0;
	*rest = p;
	if (!*p) return P_DIR;
	if (!strcmp(p, "self") || !strcmp(p, "thread-self")) return P_LINK;
	if (!strncmp(p, "self/", 5)) { *pid = lx_getpid(); p += 5; }
	else if (!strncmp(p, "thread-self/", 12)) {
		struct lx_thread *th = lx_self();
		*pid = lx_getpid();
		*tid = th && !th->vfork ? th->tid : 0;
		p += 12;
	}
	else if (*p >= '1' && *p <= '9') {
		long v = strtol(p, &end, 10);
		if (*end && *end != '/') return P_NONE;
		*pid = (int)v;
		p = end + (*end == '/');
	} else return strcmp(p, "net") && strcmp(p, "sysvipc") && !lx_snd_proc_dir(p) ? P_FILE : P_DIR;  // top level: lx_proc_open knows which names exist
	if (!strncmp(p, "task/", 5) && p[5] >= '0' && p[5] <= '9') {
		*tid = (int)strtol(p + 5, &end, 10);
		if (*end && *end != '/') return P_NONE;
		p = end + (*end == '/');
	}
	*rest = p;
	if (!strcmp(p, "net")) { *pid = *tid = 0; return P_DIR; }  // one network namespace: every process's is /proc/net
	if (!strncmp(p, "net/", 4)) { *pid = *tid = 0; return P_FILE; }
	if (!*p || !strcmp(p, "fd") || !strcmp(p, "task") || !strcmp(p, "fdinfo") || !strcmp(p, "ns")) return P_DIR;
	if (!strcmp(p, "exe") || !strcmp(p, "cwd") || !strcmp(p, "root")) return P_LINK;
	if (!strncmp(p, "fd/", 3) && p[3] && !p[3 + strspn(p + 3, "0123456789")]) return P_LINK;
	if (!strncmp(p, "fdinfo/", 7) && p[7] && !p[7 + strspn(p + 7, "0123456789")]) return P_FILE;
	if (!strncmp(p, "ns/", 3) && lx_procsys_ns(p + 3)) return P_LINK;
	for (size_t i = 0; i < sizeof PID_FILES / sizeof *PID_FILES; i++) if (!strcmp(p, PID_FILES[i])) return P_FILE;
	if (lx_procsys_pid(p, NULL)) return P_FILE;
	return P_NONE;
}

// Linux's ptrace access check, which guards what /proc tells about a process's insides: root, or all of its ids are
// the caller's. shortcut: no dumpable flag (Linux also shuts a process that changed ids without exec)
static int may_inspect(int pid) {
	if (is_self(pid) || lx_capable(CAP_SYS_PTRACE)) return 1;
	struct pinfo p;
	if (pget(pid, &p)) return 1;  // gone: the caller reports that
	uint32_t u = lx_cred.u[3], g = lx_cred.g[3];
	int ok = p.i.u[0] == u && p.i.u[1] == u && p.i.u[2] == u && p.i.g[0] == g && p.i.g[1] == g && p.i.g[2] == g;
	pfree(&p);
	return ok;
}

static long link_target(int pid, const char *rest, char *t, size_t cap) {
	int self = lx_getpid();
	if (!pid) {  // self, thread-self
		struct lx_thread *th = lx_self();
		if (*rest == 't') snprintf(t, cap, "%d/task/%d", self, th && !th->vfork ? th->tid : self);
		else snprintf(t, cap, "%d", self);
		return 0;
	}
	if (!may_inspect(pid)) return -13;
	if (!strncmp(rest, "fd/", 3)) {
		if (pid == self) return lx_fd_guest_path(atoi(rest + 3), t, cap) ? -2 : 0;
		char *b = dbg_get(pid);
		const char *l = b ? dbg_line(b, 'F', atoi(rest + 3)) : NULL;
		if (l) snprintf(t, cap, "%.*s", (int)strcspn(l, "\n"), l);
		free(b);
		return l ? 0 : -2;
	}
	if (!strcmp(rest, "root")) { snprintf(t, cap, "/"); return 0; }
	if (!strncmp(rest, "ns/", 3)) { snprintf(t, cap, "%s:[%u]", rest + 3, lx_procsys_ns(rest + 3)); return 0; }
	struct pinfo p;
	if (pget(pid, &p)) return -2;
	int k = !strcmp(rest, "exe") ? 0 : 1;
	snprintf(t, cap, "%.*s", (int)p.i.len[k], p.s[k]);
	pfree(&p);
	return *t ? 0 : -2;
}

long lx_proc_readlink(const char *g, char *buf, size_t cap) {
	int pid, tid;
	const char *rest;
	int k = classify(g, &pid, &tid, &rest);
	if (k < 0) return 1;
	if (k != P_LINK) return k == P_NONE || !exists(pid, tid) ? -2 : -22;
	char t[1200];
	long e = link_target(pid, rest, t, sizeof t);
	if (e) return e;
	size_t n = strlen(t);
	if (n > cap) n = cap;
	memcpy(buf, t, n);
	return (long)n;
}

// ---- /proc directories: a temp file holding the directory's guest path (HDR bytes), then linux_dirent64 records
#define HDR 64

static void dent(FILE *f, const char *name, int type) {
	uint8_t d[64] = {0};
	size_t nl = strlen(name), rl = (19 + nl + 1 + 7) & ~(size_t)7;
	if (rl > sizeof d) return;
	int64_t off = ftell(f) + (int64_t)rl;  // d_off: where the next record starts (lseek / seekdir go there)
	uint64_t ino = (uint64_t)off;
	uint16_t r16 = (uint16_t)rl;
	memcpy(d, &ino, 8); memcpy(d + 8, &off, 8); memcpy(d + 16, &r16, 2);
	d[18] = (uint8_t)type;
	memcpy(d + 19, name, nl);
	fwrite(d, 1, rl, f);
}

static void gen_dir(FILE *f, int pid, int tid, const char *rest) {
	char path[HDR] = {0}, nm[24], tp[24] = "";
	if (tid) snprintf(tp, sizeof tp, "/task/%d", tid);
	if (!pid) snprintf(path, sizeof path, "/proc%s%s", *rest ? "/" : "", rest);
	else snprintf(path, sizeof path, "/proc/%d%s%s%s", pid, tp, *rest ? "/" : "", rest);
	fwrite(path, 1, HDR, f);
	dent(f, ".", 4);
	dent(f, "..", 4);
	if (!pid && !strcmp(rest, "net")) {
		dent(f, "dev", 8); dent(f, "route", 8); dent(f, "if_inet6", 8);
	} else if (!pid && !strcmp(rest, "sysvipc")) {
		dent(f, "msg", 8); dent(f, "sem", 8); dent(f, "shm", 8);
	} else if (!pid && lx_snd_proc_dir(rest)) {
		for (const char *c = lx_snd_proc_dir(rest); *c; c += strspn(c, " ")) {
			int l = (int)strcspn(c, " "), isdir = c[l - 1] == '/';
			snprintf(nm, sizeof nm, "%.*s", l - isdir, c);
			dent(f, nm, isdir ? 4 : 8);
			c += l;
		}
	} else if (!pid) {
		dent(f, "self", 10);
		dent(f, "thread-self", 10);
		for (size_t i = 0; i < sizeof TOP_FILES / sizeof *TOP_FILES; i++) dent(f, TOP_FILES[i], strcmp(TOP_FILES[i], "net") && strcmp(TOP_FILES[i], "sysvipc") && !lx_snd_proc_dir(TOP_FILES[i]) ? 8 : 4);
		char *b;
		size_t n;
		long c = precs(0, 0, &b, &n);
		for (long i = 0; i < c && (size_t)(i + 1) * sizeof(struct lk_pinfo) <= n; i++) {
			struct lk_pinfo r;
			memcpy(&r, b + (size_t)i * sizeof r, sizeof r);
			snprintf(nm, sizeof nm, "%d", r.pid);
			dent(f, nm, 4);
		}
		free(b);
	} else if (!*rest) {
		for (size_t i = 0; i < sizeof PID_FILES / sizeof *PID_FILES; i++) dent(f, PID_FILES[i], 8);
		for (size_t i = 0; lx_procsys_pidname(i); i++) dent(f, lx_procsys_pidname(i), 8);
		dent(f, "exe", 10); dent(f, "cwd", 10); dent(f, "root", 10);
		dent(f, "fd", 4); dent(f, "task", 4); dent(f, "fdinfo", 4); dent(f, "ns", 4);
	} else if (!strcmp(rest, "ns")) {
		for (size_t i = 0; lx_procsys_nsname(i); i++) dent(f, lx_procsys_nsname(i), 10);
	} else {  // fd, fdinfo, task: from the process's own account
		char *b = dbg_get(pid);
		int fd = *rest == 'f', id, own = 0;
		for (const char *l = b; l && *l; l = strchr(l, '\n'), l = l ? l + 1 : NULL)
			if (*l == (fd ? 'F' : 'T') && sscanf(l + 1, "%d", &id) == 1) {
				own |= id == pid;
				snprintf(nm, sizeof nm, "%d", id);
				dent(f, nm, !fd ? 4 : rest[2] ? 8 : 10);
			}
		if (!fd && !own) {  // a vfork child (its host process's threads are not its own), or no answer
			snprintf(nm, sizeof nm, "%d", pid);
			dent(f, nm, 4);
		}
		free(b);
	}
}

long lx_proc_getdents(int h, uint8_t *buf, size_t cap) {
	off_t pos = lseek(h, 0, SEEK_CUR);
	if (pos < HDR) pos = HDR;
	ssize_t k = pread(h, buf, cap, pos);
	if (k < 0) return lx_err(errno);
	size_t used = 0;
	while (used + 19 <= (size_t)k) {
		uint16_t rl;
		memcpy(&rl, buf + used + 16, 2);
		if (used + rl > (size_t)k) break;
		used += rl;
	}
	if (!used && k) return -22;  // buffer too small for the next record
	lseek(h, pos + (off_t)used, SEEK_SET);
	return (long)used;
}

int lx_proc_dirpath(int h, char *out, size_t cap) {
	char p[HDR + 1] = {0};
	if (pread(h, p, HDR, 0) != HDR || strncmp(p, "/proc", 5)) return -1;
	snprintf(out, cap, "%s", p);
	return 0;
}

// ---- files ----
static const char *state_name(char c) { return c == 'R' ? "running" : c == 'Z' ? "zombie" : c == 'T' ? "stopped" : "sleeping"; }

static void gen_pid(FILE *f, int pid, int tid, const char *what) {
	if (!strcmp(what, "cgroup")) { lx_cg_proc_line(pid, f); return; }
	if (!strcmp(what, "limits")) { lx_rlimit_proc(f, pid); return; }
	if (!strcmp(what, "maps") || !strcmp(what, "smaps")) { gen_maps(f, *what == 's'); return; }
	if (!strncmp(what, "fdinfo/", 7)) {  // flags through the guest's own F_GETFL
		struct lx_regs q = {0};
		int g = atoi(what + 7), hd;
		q.x[0] = (uint64_t)g; q.x[1] = 3;
		long fl = sys_fs(25, &q, &hd);
		off_t pos = lseek(lx_fd_host(g), 0, SEEK_CUR);
		fprintf(f, "pos:\t%lld\nflags:\t0%lo\nmnt_id:\t1\n", pos < 0 ? 0ll : (long long)pos,
		        (fl < 0 ? 0 : fl) | (lx_ftab()[g].cloexec ? 02000000 : 0));
		int pf = lx_fd_tty(g) == LX_DEV_PROCDIR ? -1 : lx_pidfd_pid(g);
		if (pf > 0) {  // a pidfd, also one from a socket: logind learns there whose it is
			if (lk_getpgid(pf) < 0) pf = -1;  // reaped
			fprintf(f, "Pid:\t%d\nNSpid:\t%d\n", pf, pf);
		}
		return;
	}
	if (!strcmp(what, "oom_score_adj")) { long v = lk_oom(pid, 0, 0); fprintf(f, "%ld\n", v < 0 ? 0 : v - 1000); return; }
	if (lx_procsys_pid(what, f)) return;
	if (!strcmp(what, "syscall") || !strcmp(what, "wchan")) {
		// shortcut: made at open, so a process reading its own thread's file sees that open (Linux: the read)
		char *b = dbg_get(pid);
		const char *l = dbg_thread(b, pid, tid);  // "<wchan> <syscall line>"
		if (*what == 'w') fprintf(f, "%.*s", l ? (int)strcspn(l, " \n") : 1, l ? l : "0");
		else if (l && (l = strchr(l, ' '))) fprintf(f, "%.*s\n", (int)strcspn(l + 1, "\n"), l + 1);
		else fprintf(f, "running\n");
		free(b);
		return;
	}
	struct pinfo p;
	if (pget(pid, &p)) return;
	struct lk_pinfo *i = &p.i;
	if (tid && tid != pid && (!strcmp(what, "comm") || !strcmp(what, "stat") || !strcmp(what, "status"))) {
		char *b = dbg_get(pid);
		const char *l = b ? dbg_line(b, 'N', tid) : NULL;
		if (l) snprintf(i->comm, sizeof i->comm, "%.*s", (int)strcspn(l, "\n"), l);
		free(b);
	}
	char st = i->state ? (char)i->state : is_self(pid) ? 'R' : 'S';
	unsigned long long ut = i->utime_ns / 10000000, stt = i->stime_ns / 10000000, start = i->start_ns / 10000000;
	unsigned long long pg = 16384, rss = i->rss / pg, vsz = p.vsize;  // pages of AT_PAGESZ; 100 Hz ticks (AT_CLKTCK)
#define C(k, n) (is_self(pid) ? lx_cred.k[n] : i->k[n])
	const struct lx_thread *self = is_self(pid) ? lx_self() : NULL;
	// shortcut: another process's sets are guessed from its ids
#define CAP(n) (unsigned long long)(self ? lx_cred.cap[n] : n < 2 && !i->u[n ? 0 : 1] ? LX_CAP_ALL : 0)
	char groups[LX_NGROUPS * 11 + 2] = "";  // "g g g " (" " when there are none, as Linux)
	int ng = is_self(pid) ? lx_cred.ngroups : i->ngroups, gl = 0;
	const uint32_t *gv = is_self(pid) ? lx_cred.groups : i->groups;
	for (int k = 0; k < ng; k++) gl += snprintf(groups + gl, sizeof groups - (size_t)gl, "%s%u", k ? " " : "", gv[k]);
	strcat(groups, " ");
	if (!strcmp(what, "stat"))
		fprintf(f, "%d (%s) %c %d %d %d 0 -1 4194304 0 0 0 0 %llu %llu 0 0 %d %d %d 0 %llu %llu %llu "
		           "18446744073709551615 0 0 0 0 0 0 0 0 0 0 0 0 17 0 0 0 0 0 0 0 0 0 0 0 0 0 0\n",
		        tid ? tid : i->pid, i->comm, st, i->ppid, i->pgid, i->sid, ut, stt, 20 + i->nice, i->nice, p.threads, start, vsz, rss);
	else if (!strcmp(what, "status"))
		fprintf(f, "Name:\t%s\nUmask:\t0022\nState:\t%c (%s)\nTgid:\t%d\nNgid:\t0\nPid:\t%d\nPPid:\t%d\nTracerPid:\t0\n"
		           "Uid:\t%u\t%u\t%u\t%u\nGid:\t%u\t%u\t%u\t%u\nFDSize:\t%d\nGroups:\t%s\nNStgid:\t%d\nNSpid:\t%d\nNSpgid:\t%d\n"
		           "NSsid:\t%d\nVmPeak:\t%8llu kB\nVmSize:\t%8llu kB\nVmLck:\t       0 kB\nVmHWM:\t%8llu kB\n"
		           "VmRSS:\t%8llu kB\nThreads:\t%d\nSigQ:\t0/0\nSigPnd:\t0000000000000000\nShdPnd:\t0000000000000000\n"
		           "SigBlk:\t0000000000000000\nSigIgn:\t0000000000000000\nSigCgt:\t0000000000000000\n"
		           "CapInh:\t%016llx\nCapPrm:\t%016llx\nCapEff:\t%016llx\nCapBnd:\t%016llx\nCapAmb:\t%016llx\n"
		           "NoNewPrivs:\t%d\nSeccomp:\t%d\nSeccomp_filters:\t%d\nCpus_allowed_list:\t0-%d\n",
		        i->comm, st, state_name(st), i->pid, tid ? tid : i->pid, i->ppid, C(u, 0), C(u, 1), C(u, 2), C(u, 3),
		        C(g, 0), C(g, 1), C(g, 2), C(g, 3), LX_MAXFD, groups, i->pid,
		        tid ? tid : i->pid, i->pgid, i->sid,
		        vsz / 1024, vsz / 1024, i->rss / 1024, i->rss / 1024, p.threads,
		        CAP(2), CAP(1), CAP(0), (unsigned long long)(LX_CAP_ALL & ~(self ? self->sched.capdrop : 0)), CAP(3),
		        self ? lx_prctl_nnp(self) : 0, self ? self->seccomp : 0, self ? lx_seccomp_filters(self) : 0,  // shortcut: others' read 0
		        sysint("hw.logicalcpu", 1) - 1);
	if (!strcmp(what, "status") && lx_jit_on && is_self(pid)) {  // lxk's own line: JIT mode store emulation counters
		char b[128];
		lx_jit_stats(b, sizeof b);
		fprintf(f, "LxkJit:\t%s\n", b);
	}
	else if (!strcmp(what, "statm")) fprintf(f, "%llu %llu 0 0 0 %llu 0\n", vsz / pg, rss, vsz / pg);
	else if (!strcmp(what, "comm")) fprintf(f, "%s\n", i->comm);
	else if (!strcmp(what, "cmdline")) fwrite(p.s[2], 1, i->len[2], f);
	else if (!strcmp(what, "environ")) fwrite(p.s[3], 1, i->len[3], f);
	else if (!strcmp(what, "auxv")) {  // busybox ps reads AT_CLKTCK here (garbage ELAPSED without it)
		// shortcut: the value entries every process shares; no address ones (AT_PHDR, AT_ENTRY, AT_RANDOM...)
		uint64_t hw, hw2;
		lx_hwcaps(&hw, &hw2);
		uint64_t v[] = {6, 16384, 17, 100, 11, 0, 12, 0, 13, 0, 14, 0, 23, 0, 16, hw, 26, hw2, 0, 0};
		fwrite(v, sizeof v, 1, f);  // PAGESZ CLKTCK UID EUID GID EGID SECURE HWCAP HWCAP2 NULL
	}
	pfree(&p);
}

static void gen_stat(FILE *f) {  // /proc/stat: CPU ticks (100 Hz) per CPU, boot time, process counts
	natural_t ncpu = 0;
	processor_info_array_t info = NULL;
	mach_msg_type_number_t cnt = 0;
	unsigned long long tot[4] = {0};  // user, nice, system, idle
	// [VERIFY] iOS: host_processor_info is allowed in the app sandbox (all zeros if refused)
	int ok = host_processor_info(mach_host_self(), PROCESSOR_CPU_LOAD_INFO, &ncpu, &info, &cnt) == KERN_SUCCESS;
	processor_cpu_load_info_t ld = (processor_cpu_load_info_t)info;
	for (natural_t c = 0; ok && c < ncpu; c++) {
		tot[0] += ld[c].cpu_ticks[CPU_STATE_USER]; tot[1] += ld[c].cpu_ticks[CPU_STATE_NICE];
		tot[2] += ld[c].cpu_ticks[CPU_STATE_SYSTEM]; tot[3] += ld[c].cpu_ticks[CPU_STATE_IDLE];
	}
	fprintf(f, "cpu  %llu %llu %llu %llu 0 0 0 0 0 0\n", tot[0], tot[1], tot[2], tot[3]);
	for (natural_t c = 0; ok && c < ncpu; c++)
		fprintf(f, "cpu%u %u %u %u %u 0 0 0 0 0 0\n", c, ld[c].cpu_ticks[CPU_STATE_USER], ld[c].cpu_ticks[CPU_STATE_NICE],
		        ld[c].cpu_ticks[CPU_STATE_SYSTEM], ld[c].cpu_ticks[CPU_STATE_IDLE]);
	if (ok) vm_deallocate(mach_task_self(), (vm_address_t)info, cnt * sizeof *info);
	struct timespec mono, real;
	clock_gettime(CLOCK_MONOTONIC, &mono);
	clock_gettime(CLOCK_REALTIME, &real);
	char *b;
	size_t n;
	long np = precs(0, 0, &b, &n);
	free(b);
	fprintf(f, "intr 0\nctxt 0\nbtime %ld\nprocesses %ld\nprocs_running 1\nprocs_blocked 0\nsoftirq 0 0 0 0 0 0 0 0 0 0 0\n",
	        (long)(real.tv_sec - mono.tv_sec), np > 0 ? np : 1);
}

static long proc_open(const char *g, long fl, int *dir);

// st for a /proc path (follow: through self, exe, cwd, fd/N)
long lx_proc_stat(const char *g, int follow, struct stat *st) {
	int pid, tid, d;
	const char *rest;
	int k = classify(g, &pid, &tid, &rest);
	if (k < 0) return 1;
	if (k == P_NONE || !exists(pid, tid)) return -2;
	memset(st, 0, sizeof *st);
	if (k == P_LINK && follow) {
		if (!pid) k = P_DIR;
		else {
			char t[1200], hp[1200];
			long e = link_target(pid, rest, t, sizeof t);
			if (e) return e;
			if (!strncmp(rest, "fd/", 3) && is_self(pid)) {
				if (fstat(lx_fd_host(atoi(rest + 3)), st)) return lx_err(errno);
				lx_meta_apply(st, lx_fd_host(atoi(rest + 3)), NULL, 0);
				return 0;
			}
			if (*t != '/') {  // another process's pipe:[N], socket:[N], anon_inode:[...]
				const char *br = strchr(t, '[');
				st->st_mode = !strncmp(t, "pipe:", 5) ? S_IFIFO | 0600 : !strncmp(t, "socket:", 7) ? S_IFSOCK | 0777 : S_IFREG | 0600;
				st->st_nlink = 1;
				st->st_ino = br ? (ino_t)strtoull(br + 1, NULL, 10) : 0;
				st->st_dev = makedev(0, 4);
				return 0;
			}
			lx_perm_off(1);  // a magic link: Linux goes to the file, not along its path
			e = lx_path(-100, t, hp, sizeof hp);
			lx_perm_off(0);
			if (e) return e;
			if (stat(hp, st)) return lx_err(errno);
			lx_meta_apply(st, -1, hp, 0);
			return 0;
		}
	}
	if (k == P_FILE) {
		long fd = proc_open(g, 0, &d);
		if (fd < 0) return fd;
		fstat((int)fd, st);
		close((int)fd);
		st->st_mode = S_IFREG | 0444;
		if (!strcmp(g, "/proc/sys/kernel/hostname") || !strcmp(g, "/proc/sys/kernel/domainname")) st->st_mode |= 0200;
	} else st->st_mode = k == P_DIR ? S_IFDIR | 0555 : S_IFLNK | 0777;
	st->st_nlink = k == P_DIR ? 2 : 1;
	st->st_uid = st->st_gid = 0;
	int op = 0;  // /proc/PID and what is under it belong to the process's effective ids (ps, top: USER)
	if (!strncmp(g, "/proc/", 6) && sscanf(g + 6, "%d", &op) == 1 && op > 0) {
		long c = is_self(op) ? (long)((uint64_t)(lx_cred.u[1] & 0x7fffffffu) << 32 | lx_cred.g[1]) : lk_getcred(op);
		if (c > 0) st->st_uid = (uid_t)(c >> 32), st->st_gid = (gid_t)(uint32_t)c;
	}
	uint64_t h = 1469598103934665603ull;  // FNV-1a of the path: stable inode numbers
	for (const char *c = g; *c; c++) h = (h ^ (uint8_t)*c) * 1099511628211ull;
	st->st_ino = (ino_t)h;
	st->st_dev = makedev(0, 4);
	clock_gettime(CLOCK_REALTIME, &st->st_mtimespec);
	st->st_atimespec = st->st_ctimespec = st->st_mtimespec;
	return 0;
}

// Returns an fd with the content of /proc path `g`, -2 (ENOENT) if lxk does not provide it, or 1 if `g` is not
// under /proc (the caller opens the real file). A directory (*dir set) is a temp file for lx_proc_getdents.
// An opened host fd for a function whose result 1 means "not mine": host 0-2 can be free (spawned children)
long lx_above_std(int fd) {
	if (fd < 0) return lx_err(errno);
	if (fd > 2) return fd;
	int d = fcntl(fd, F_DUPFD_CLOEXEC, 3), e = errno;
	close(fd);
	return d < 0 ? lx_err(e) : d;
}

static long proc_open(const char *g, long fl, int *dir) {
	int pid, tid;
	const char *p;
	*dir = 0;
	int k = classify(g, &pid, &tid, &p);
	if (k < 0) return 1;
	if (k == P_NONE || !exists(pid, tid)) return -2;
	if (k == P_LINK && !pid) { pid = lx_getpid(); p = ""; k = P_DIR; }  // self, thread-self
	if (pid && k != P_LINK && (!strcmp(p, "environ") || !strcmp(p, "auxv") || !strcmp(p, "syscall") || !strcmp(p, "fd") ||
	                           !strcmp(p, "fdinfo") || !strncmp(p, "fdinfo/", 7) || !strcmp(p, "maps") || !strcmp(p, "smaps")) &&
	    !may_inspect(pid)) return -13;
	if (k == P_LINK) {  // exe, cwd, root, fd/N: the file itself
		if (!strncmp(p, "fd/", 3)) {
			if (!is_self(pid)) return -13;
			int h = lx_fd_host(atoi(p + 3));
			if (h < 0) return -2;
			// a regular file is opened anew, as Linux does (own offset, O_TRUNC applies): `cat /dev/fd/3` reads all of
			// it, a script run by fd starts at its first line. Pipes, sockets, deleted files: a dup.
			struct stat a, b;
			char path[1024];
			if (!fstat(h, &a) && S_ISREG(a.st_mode) && !fcntl(h, F_GETPATH, path) && !stat(path, &b) && a.st_dev == b.st_dev &&
			    a.st_ino == b.st_ino && lx_guest_of_host(path)) {
				long e = lx_may_path(path, (fl & 3) == 0 ? 4 : (fl & 3) == 1 ? 2 : 6);
				if (e) return e;
				return lx_above_std(open(path, lx_open_flags(fl & ~0100L)));
			}
			return lx_above_std(fcntl(h, F_DUPFD_CLOEXEC, 3));
		}
		if (!strncmp(p, "ns/", 3)) return lx_proc_tmp();  // only its identity matters (setns is EPERM)
		char t[1200], hp[1200];
		long e = link_target(pid, p, t, sizeof t);
		if (e) return e;
		lx_perm_off(1);
		e = lx_path(-100, t, hp, sizeof hp);
		lx_perm_off(0);
		if (e) return e;
		return lx_above_std(open(hp, lx_open_flags(fl & ~0100L)));  // never O_CREAT
	}
	if (k == P_FILE && (fl & 040000)) return -20;  // O_DIRECTORY
	if (k == P_FILE && !strncmp(p, "fdinfo/", 7) && is_self(pid) && lx_fd_host(atoi(p + 7)) < 0) return -2;
	// shortcut: another process's maps and fdinfo are refused (they need its own account), as Linux does across users
	if (k == P_FILE && pid && !is_self(pid) && (!strcmp(p, "maps") || !strcmp(p, "smaps") || !strncmp(p, "fdinfo/", 7))) return -13;
	int fd = lx_proc_tmp();
	if (fd < 0) return fd;
	if (k == P_FILE && pid && !strcmp(p, "comm") && (fl & 3)) {  // pthread_setname_np writes another thread's
		// only the process's own threads may be renamed (tid 0: the write fails)
		int32_t id = is_self(pid) && !lx_self()->vfork ? (tid ? tid : pid) : 0;
		(void)!pwrite(fd, &id, sizeof id, 0);
		*dir = 2;
		return fd;
	}
	if (k == P_FILE && !pid && (fl & 3) && (!strcmp(p, "sys/kernel/hostname") || !strcmp(p, "sys/kernel/domainname"))) {
		if (lx_cred.u[1]) { close(fd); return -13; }  // the only /proc/sys files that keep what is written
		*dir = p[11] == 'h' ? 3 : 4;
	}
	FILE *f = fdopen(dup(fd), "w");
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	if (k == P_DIR) { *dir = 1; gen_dir(f, pid, tid, p); }
	else if (pid && strcmp(p, "mounts") && strcmp(p, "mountinfo")) gen_pid(f, pid, tid, p);  // PID/mounts{,info}: top-level
	else if (!strcmp(p, "stat")) gen_stat(f);
	else if (!strcmp(p, "cpuinfo")) gen_cpuinfo(f);
	else if (!strcmp(p, "meminfo")) gen_meminfo(f);
	else if (!strcmp(p, "version")) fprintf(f, "Linux version 6.6.0-fairyland (lxk) #1 SMP\n");
	else if (!strcmp(p, "uptime")) fprintf(f, "%ld.%02ld 0.00\n", (long)ts.tv_sec, ts.tv_nsec / 10000000);
	else if (!strcmp(p, "loadavg")) {
		double l[3] = {0};
		getloadavg(l, 3);
		fprintf(f, "%.2f %.2f %.2f 1/1 %d\n", l[0], l[1], l[2], getpid());
	} else if (!strcmp(p, "mounts") || !strcmp(p, "self/mounts"))
		lx_mnt_write_mounts(f, 0);
	else if (!strcmp(p, "mountinfo") || !strcmp(p, "self/mountinfo"))
		lx_mnt_write_mounts(f, 1);
	else if (!strcmp(p, "partitions") || !strcmp(p, "diskstats")) lx_blk_proc(f, *p == 'd');
	else if (!strcmp(p, "cgroups"))
		fprintf(f, "#subsys_name\thierarchy\tnum_cgroups\tenabled\n");
	else if (!strcmp(p, "filesystems"))
		fprintf(f, "nodev\tproc\nnodev\tsysfs\nnodev\ttmpfs\nnodev\tdevtmpfs\nnodev\tdevpts\nnodev\tcgroup2\n\text4\n");
	else if (!(!strncmp(p, "net/", 4) && lx_proc_net(p + 4, f)) && !(!strncmp(p, "sysvipc/", 8) && lx_sysv_proc(p + 8, f)) &&
	         !(!strncmp(p, "asound/", 7) && lx_snd_proc(p, f)) && !lx_procsys_top(p, f)) {
		fclose(f);
		close(fd);
		return -2;
	}
	fclose(f);
	lseek(fd, 0, SEEK_SET);
	if (pid && (fl & 3) && !strcmp(p, "oom_score_adj")) {  // for lx_comm_write; the file's time says whose it is
		struct timespec whose[2] = {{pid, 0}, {pid, 0}};
		futimens(fd, whose);
		*dir = 2;
	}
	return fd;
}

long lx_comm_write(int host, const void *buf, size_t n) {
	int32_t tid = 0;
	char name[16] = {0};
	struct stat st;
	if (!fstat(host, &st) && st.st_mtimespec.tv_sec < 1 << 22) {  // oom_score_adj
		char *end;
		memcpy(name, buf, n < 15 ? n : 15);
		name[strcspn(name, "\n")] = 0;
		long v = strtol(name, &end, 10);
		if (end == name || *end || v < -1000 || v > 1000) return -22;
		v = lk_oom((int)st.st_mtimespec.tv_sec, 1, (int)v);
		return v < 0 ? v : (long)n;
	}
	if (pread(host, &tid, sizeof tid, 0) != sizeof tid || !tid) return -22;
	memcpy(name, buf, n < 15 ? n : 15);
	name[strcspn(name, "\n")] = 0;  // shortcut: Linux keeps the newline of `echo name > comm`
	return lx_thread_set_comm(tid, name) ? -22 : (long)n;
}

// As Linux's strict sysctl writes: a string written at the fd's offset, ending at a newline, cut to 64 bytes
long lx_uts_write(int which, int host, const void *buf, size_t n) {
	char names[2][65];
	lk_uts(names);
	off_t at = lseek(host, 0, SEEK_CUR);
	if (at >= 0 && at <= (off_t)strlen(names[which])) {
		size_t len = (size_t)at;
		for (const char *c = buf; len < 64 && c < (const char *)buf + n && *c && *c != '\n'; c++) names[which][len++] = *c;
		lk_uts_set(which, names[which], len);
	}
	lseek(host, (off_t)n, SEEK_CUR);
	return (long)n;
}

long lx_proc_open(const char *g, long fl, int *dir) {
	long r = proc_open(g, fl, dir);
	if (lx_strace && r != 1) LOG("[lxk %d] /proc open %s = %ld%s", lx_getpid(), g, r, *dir ? " (dir)" : "");
	return r;
}

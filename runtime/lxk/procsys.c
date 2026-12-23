// Constant /proc files (proc.c asks here for names it does not generate itself): top-level ones, /proc/sys, the
// per-process ones that never change under lxk, and /proc/PID/ns. Also the ids made at startup: boot_id, machine-id.
#include "lxk.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static const struct { const char *name, *text; } TOP[] = {
	{"cmdline", "root=/dev/vda1 rw\n"},
	{"swaps", "Filename\t\t\t\tType\t\tSize\t\tUsed\t\tPriority\n"},
	{"devices", "Character devices:\n  1 mem\n  5 /dev/tty\n  5 /dev/ptmx\n 13 input\n136 pts\n116 alsa\n226 drm\n\nBlock devices:\n254 virtblk\n"},
	{"sys/kernel/ostype", "Linux\n"},
	{"sys/kernel/osrelease", "6.6.0-fairyland\n"},  // osrelease, version: as uname (misc.c)
	{"sys/kernel/version", "#1 SMP\n"},
	{"sys/kernel/overflowuid", "65534\n"},
	{"sys/kernel/overflowgid", "65534\n"},
	{"sys/kernel/cap_last_cap", "40\n"},
	{"sys/kernel/pid_max", "4194304\n"},
	{"sys/kernel/threads-max", "65536\n"},
	{"sys/kernel/ngroups_max", "65536\n"},
	{"sys/kernel/msgmax", "8192\n"},  // System V limits: sysv.c
	{"sys/kernel/msgmnb", "16384\n"},
	{"sys/kernel/msgmni", "32000\n"},
	{"sys/kernel/sem", "1024\t32768000\t500\t32000\n"},
	{"sys/kernel/shmmax", "17179869184\n"},
	{"sys/kernel/shmmni", "4096\n"},
	{"sys/kernel/shmall", "1048576\n"},
	{"sys/kernel/core_pattern", "core\n"}, {"sys/kernel/core_uses_pid", "0\n"},  // (lx_wait_status)
	{"sys/kernel/tainted", "0\n"}, {"sys/kernel/printk", "4\t4\t1\t7\n"}, {"sys/kernel/dmesg_restrict", "0\n"},
	{"sys/kernel/randomize_va_space", "2\n"}, {"sys/kernel/panic", "0\n"}, {"sys/kernel/sched_rr_timeslice_ms", "100\n"},
	{"sys/kernel/random/entropy_avail", "256\n"},
	{"sys/kernel/random/poolsize", "256\n"},
	{"sys/fs/file-max", "1048576\n"},
	{"sys/fs/pipe-max-size", "1048576\n"}, {"sys/fs/pipe-user-pages-soft", "16384\n"}, {"sys/fs/pipe-user-pages-hard", "0\n"},
	{"sys/fs/protected_hardlinks", "1\n"}, {"sys/fs/protected_symlinks", "1\n"}, {"sys/fs/protected_fifos", "0\n"},
	{"sys/fs/protected_regular", "0\n"}, {"sys/fs/suid_dumpable", "0\n"}, {"sys/fs/file-nr", "1024\t0\t1048576\n"},
	{"sys/fs/mqueue/msg_max", "10\n"}, {"sys/fs/mqueue/msgsize_max", "8192\n"}, {"sys/fs/mqueue/queues_max", "256\n"},
	{"sys/fs/mqueue/msg_default", "10\n"}, {"sys/fs/mqueue/msgsize_default", "8192\n"},
	{"sys/fs/inotify/max_user_instances", "128\n"},  // events.c
	{"sys/fs/inotify/max_user_watches", "8192\n"},
	{"sys/fs/inotify/max_queued_events", "16384\n"},
	{"sys/vm/overcommit_memory", "0\n"}, {"sys/vm/overcommit_ratio", "50\n"}, {"sys/vm/swappiness", "60\n"},
	{"sys/vm/nr_hugepages", "0\n"}, {"sys/vm/drop_caches", "0\n"}, {"sys/vm/panic_on_oom", "0\n"},
	{"sys/net/core/somaxconn", "128\n"}, {"sys/net/core/rmem_max", "8388608\n"}, {"sys/net/core/wmem_max", "8388608\n"},
	{"sys/net/ipv4/ip_local_port_range", "49152\t65535\n"},  // Darwin's (kern.ipc.somaxconn, maxsockbuf, portrange)
	{"sys/vm/max_map_count", "65530\n"},
	{"sys/vm/mmap_min_addr", "65536\n"},
}, PIDF[] = {
	{"oom_score_adj", "0\n"},  // (proc.c; writes to the others are accepted and forgotten)
	{"oom_score", "0\n"},
	{"uid_map", "         0          0 4294967295\n"},
	{"gid_map", "         0          0 4294967295\n"},
	{"setgroups", "allow\n"},
	{"loginuid", "4294967295\n"},
	{"sessionid", "4294967295\n"},
};
// The initial namespaces' inode numbers on Linux; everything runs in them (setns and unshare are EPERM)
static const struct { const char *name; unsigned ino; } NS[] = {
	{"cgroup", 4026531835u}, {"ipc", 4026531839u}, {"mnt", 4026531841u}, {"net", 4026531840u},
	{"pid", 4026531836u}, {"time", 4026531834u}, {"user", 4026531837u}, {"uts", 4026531838u},
};
#define N(a) (sizeof(a) / sizeof *(a))

static void uuid(char out[37]) {
	uint8_t u[16];
	arc4random_buf(u, sizeof u);
	u[6] = (u[6] & 0x0f) | 0x40;
	u[8] = (u[8] & 0x3f) | 0x80;
	for (int i = 0, o = 0; i < 16; i++) o += snprintf(out + o, 4, "%s%02x", i == 4 || i == 6 || i == 8 || i == 10 ? "-" : "", u[i]);
}

int lx_procsys_top(const char *p, FILE *f) {
	for (size_t i = 0; i < N(TOP); i++) if (!strcmp(p, TOP[i].name)) { fputs(TOP[i].text, f); return 1; }
	int domain = !strcmp(p, "sys/kernel/domainname");
	if (domain || !strcmp(p, "sys/kernel/hostname")) {
		char names[2][65];
		lk_uts(names);
		fprintf(f, "%s\n", names[domain]);
		return 1;
	}
	if (!strcmp(p, "sys/fs/nr_open")) { fprintf(f, "%d\n", LX_MAXFD); return 1; }
	if (!strcmp(p, "sys/kernel/random/uuid")) {
		char u[37];
		uuid(u);
		fprintf(f, "%s\n", u);
		return 1;
	}
	if (!strcmp(p, "sys/kernel/random/boot_id")) {
		char hp[1200], b[40] = "";
		snprintf(hp, sizeof hp, "%s/boot_id", lxk_cfg->cache);
		FILE *s = fopen(hp, "r");
		if (!s) return 0;
		if (fgets(b, sizeof b, s)) fputs(b, f);
		fclose(s);
		return 1;
	}
	return 0;
}

int lx_procsys_pid(const char *p, FILE *f) {  // f NULL: only whether p is one
	for (size_t i = 0; i < N(PIDF); i++) if (!strcmp(p, PIDF[i].name)) { if (f) fputs(PIDF[i].text, f); return 1; }
	return 0;
}
const char *lx_procsys_pidname(size_t i) { return i < N(PIDF) ? PIDF[i].name : NULL; }
const char *lx_procsys_nsname(size_t i) { return i < N(NS) ? NS[i].name : NULL; }
unsigned lx_procsys_ns(const char *name) {  // 0: no such namespace
	for (size_t i = 0; i < N(NS); i++) if (!strcmp(name, NS[i].name)) return NS[i].ino;
	return 0;
}

// Root process, at startup: a new boot_id (every guest process reads the same file), and /etc/machine-id if the
// rootfs has none (empty counts as none, machine-id(5)): GDBus, polkit, elogind and GNOME Settings need one.
void lx_procsys_init(void) {
	char hp[1200], u[37];
	snprintf(hp, sizeof hp, "%s/boot_id", lxk_cfg->cache);
	uuid(u);
	FILE *f = fopen(hp, "w");
	if (f) { fprintf(f, "%s\n", u); fclose(f); }
	else LOG("[lxk] boot_id: %s", strerror(errno));
	struct stat st;
	if (lx_path(-100, "/etc/machine-id", hp, sizeof hp) < 0 || (!stat(hp, &st) && st.st_size)) return;
	uuid(u);
	if (!(f = fopen(hp, "w"))) { LOG("[lxk] machine-id: %s", strerror(errno)); return; }
	for (const char *c = u; *c; c++) if (*c != '-') fputc(*c, f);
	fputc('\n', f);
	fclose(f);
}

// mount(2), umount2(2), /proc/mounts + /proc/self/mountinfo, and unified cgroup v2 emulation (for elogind,
// containers, libmount). Mount and cgroup state live in the kernel server so all guest processes see one tree.
//
// Cgroup v2 backing: each cgroup is a real directory under <root>/<cg_mount> with real control files.
// - cgroup.events is rewritten IN PLACE (O_WRONLY|O_TRUNC, same inode) whenever `populated` flips 0<->1, so
//   events.c's inotify (O_EVTONLY + NOTE_WRITE) wakes watchers such as elogind automatically.
// - cgroup.procs / cgroup.threads / cgroup.kill / cgroup.subtree_control are tagged LX_DEV_CGROUP on open so
//   reads return live PIDs and writes route to the kernel server (attach / kill subtree). cpu.stat, memory.current
//   and pids.current are tagged too and computed on each read. Controllers are only recorded: nothing is limited.
// - Host modes are 0644 so the server can always rewrite them; guest stat masks read-only files to 0444.
#include "lxk.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

// Linux aarch64 mount(2) flags
#define LX_MS_RDONLY      1UL
#define LX_MS_NOSUID      2UL
#define LX_MS_NODEV       4UL
#define LX_MS_NOEXEC      8UL
#define LX_MS_REMOUNT     32UL
#define LX_MS_NOATIME     1024UL
#define LX_MS_NODIRATIME  2048UL
#define LX_MS_BIND        4096UL
#define LX_MS_MOVE        8192UL
#define LX_MS_REC         16384UL
#define LX_MS_RELATIME    (1UL << 21)
#define LX_MS_STRICTATIME (1UL << 24)

// Linux statfs f_type magic numbers (include/uapi/linux/magic.h)
#define LX_EXT4_MAGIC    0xef53ULL
#define LX_PROC_MAGIC    0x9fa0ULL
#define LX_SYSFS_MAGIC   0x62656572ULL
#define LX_TMPFS_MAGIC   0x01021994ULL
#define LX_DEVPTS_MAGIC  0x1cd1ULL
#define LX_CGROUP_MAGIC  0x27e0ebULL
#define LX_CGROUP2_MAGIC 0x63677270ULL

// Linux statfs f_flags (ST_*)
#define LX_ST_RDONLY     1ULL
#define LX_ST_NOSUID     2ULL
#define LX_ST_NODEV      4ULL
#define LX_ST_NOEXEC     8ULL
#define LX_ST_NOATIME    1024ULL
#define LX_ST_NODIRATIME 2048ULL
#define LX_ST_RELATIME   4096ULL

#define MAX_MOUNTS 32
#define MAX_CGROUPS 256

struct mnt {
	int used, id, parent, builtin;
	uint32_t dev_minor;  // st_dev = makedev(0, dev_minor); 0 = keep host st_dev (root ext4)
	uint64_t magic, flags;
	char target[256], fstype[32], source[64], opts[128];
};

struct cgrp {
	int used, id, parent;
	int nprocs;     // live processes directly in this cgroup
	unsigned subtree;  // controllers enabled for children (cgroup.subtree_control), bits of cg_ctls
	int populated;  // last written value of cgroup.events `populated` (live procs in self or descendants)
	char path[256]; // relative to cgroup2 mount: "/" or "/c1" or "/user/c1"
};

// Server state (ml protects mounts + cgroups; never acquires kernel.c's sl while held — always sl then ml, or ml alone).
static pthread_mutex_t ml = PTHREAD_MUTEX_INITIALIZER;
static struct mnt srv_mnts[MAX_MOUNTS];
static int next_mnt_id = 1;
static struct cgrp cgrps[MAX_CGROUPS];
static const char *const cg_ctls[] = {"cpuset", "cpu", "io", "memory", "pids"};  // in Linux's print order
#define NCTL 5
#define CTL_ALL ((1u << NCTL) - 1)
#define CTL_MEMORY (1u << 3)
#define CTL_PIDS (1u << 4)
#define CTL_DOMAIN (1u << 2 | CTL_MEMORY)  // io, memory: not usable in threaded cgroups
static int next_cg_id = 1;
static char srv_root[1024];
// Cgroup hierarchy roots (guest mount points). [0] is the unified v2 mount; [1..] are cgroup v1 "name=X" mounts
// (elogind's name=elogind) emulated as extra views of the SAME tree: files are mirrored into every root.
// shortcut: v1 views have no release_agent callbacks (files exist, nothing runs); populated is only in v2 cgroup.events.
#define MAX_ROOTS 4
static struct { char path[256], name[64]; } croots[MAX_ROOTS];

// Client-side mount cache (refreshed from <cache>/.mounts when mtime changes, or via K_MNTINFO).
static pthread_mutex_t cl_ml = PTHREAD_MUTEX_INITIALIZER;
static struct mnt cli_mnts[MAX_MOUNTS];
static int cli_n;
static struct timespec cli_mt;

static uint64_t fs_magic_of(const char *t) {
	if (!strcmp(t, "ext4")) return LX_EXT4_MAGIC;
	if (!strcmp(t, "proc")) return LX_PROC_MAGIC;
	if (!strcmp(t, "sysfs")) return LX_SYSFS_MAGIC;
	if (!strcmp(t, "tmpfs") || !strcmp(t, "devtmpfs")) return LX_TMPFS_MAGIC;
	if (!strcmp(t, "devpts")) return LX_DEVPTS_MAGIC;
	if (!strcmp(t, "cgroup2")) return LX_CGROUP2_MAGIC;
	if (!strcmp(t, "cgroup")) return LX_CGROUP_MAGIC;
	return 0;
}

static uint64_t st_flags_of(uint64_t mf) {
	uint64_t f = 0;
	if (mf & LX_MS_RDONLY) f |= LX_ST_RDONLY;
	if (mf & LX_MS_NOSUID) f |= LX_ST_NOSUID;
	if (mf & LX_MS_NODEV) f |= LX_ST_NODEV;
	if (mf & LX_MS_NOEXEC) f |= LX_ST_NOEXEC;
	if (mf & LX_MS_NOATIME) f |= LX_ST_NOATIME;
	if (mf & LX_MS_NODIRATIME) f |= LX_ST_NODIRATIME;
	if (mf & LX_MS_RELATIME) f |= LX_ST_RELATIME;
	return f;
}

static void fmt_opts(uint64_t mf, const char *extra, char *out, size_t cap) {
	int n = snprintf(out, cap, "%s", (mf & LX_MS_RDONLY) ? "ro" : "rw");
	if (mf & LX_MS_NOSUID && n < (int)cap) n += snprintf(out + n, cap - (size_t)n, ",nosuid");
	if (mf & LX_MS_NODEV && n < (int)cap) n += snprintf(out + n, cap - (size_t)n, ",nodev");
	if (mf & LX_MS_NOEXEC && n < (int)cap) n += snprintf(out + n, cap - (size_t)n, ",noexec");
	if (mf & LX_MS_NOATIME && n < (int)cap) n += snprintf(out + n, cap - (size_t)n, ",noatime");
	if (mf & LX_MS_RELATIME && n < (int)cap) n += snprintf(out + n, cap - (size_t)n, ",relatime");
	if (extra && *extra && n < (int)cap) snprintf(out + n, cap - (size_t)n, ",%s", extra);
}

static int path_under(const char *path, const char *mnt) {
	if (!strcmp(mnt, "/")) return 1;
	size_t l = strlen(mnt);
	return !strncmp(path, mnt, l) && (!path[l] || path[l] == '/');
}

static void norm_guest(const char *in, char *out, size_t cap) {
	size_t n = strlen(in);
	if (n >= cap) n = cap - 1;
	memcpy(out, in, n);
	out[n] = 0;
	while (n > 1 && out[n - 1] == '/') out[--n] = 0;
}

// <cache>/.mntgen, mapped by every process and counted up at each publish: whether the table changed is read from
// memory, not asked of the host at every stat. NULL: it could not be mapped (then the file's mtime is looked at)
// The second page counts the sleepers on futexes that processes share (thread.c), by the futex's place in its page
#define SHARED 32768
static _Atomic uint64_t *mnt_gen;
static _Atomic int mnt_gen_tried;
static void mnt_gen_map(void) {
	if (mnt_gen || !lxk_cfg || !lxk_cfg->cache || atomic_exchange(&mnt_gen_tried, 1)) return;
	char p[1200];
	snprintf(p, sizeof p, "%s/.mntgen", lxk_cfg->cache);
	int fd = open(p, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
	if (fd < 0) return;
	struct stat st;  // grown once: truncating in every process would write the inode each time
	void *m = (fstat(fd, &st) || st.st_size < SHARED) && ftruncate(fd, SHARED) ? MAP_FAILED : mmap(NULL, SHARED, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	close(fd);
	if (m != MAP_FAILED) mnt_gen = m;
}

_Atomic uint32_t *lx_futex_sleepers(uint64_t a) {
	mnt_gen_map();
	return mnt_gen ? (_Atomic uint32_t *)((char *)mnt_gen + SHARED / 2 + (a & (SHARED / 2 - 1) & ~3ull)) : NULL;
}

static void mnt_publish_locked(void) {
	if (!lxk_cfg || !lxk_cfg->cache) return;
	mnt_gen_map();
	char p[1200], tmp[1220];
	snprintf(p, sizeof p, "%s/.mounts", lxk_cfg->cache);
	snprintf(tmp, sizeof tmp, "%s.tmp.%d", p, getpid());
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0) return;
	for (int i = 0; i < MAX_MOUNTS; i++) {
		if (!srv_mnts[i].used) continue;
		(void)!write(fd, &srv_mnts[i], sizeof srv_mnts[i]);
	}
	close(fd);
	rename(tmp, p);
	if (mnt_gen) atomic_fetch_add(mnt_gen, 1);  // after the rename: whoever sees the count finds the new table
}

static int find_parent_mnt_locked(const char *target) {
	int best = 1;
	size_t best_len = 0;
	for (int i = 0; i < MAX_MOUNTS; i++) {
		if (!srv_mnts[i].used || !strcmp(srv_mnts[i].target, target)) continue;
		if (path_under(target, srv_mnts[i].target)) {
			size_t l = strlen(srv_mnts[i].target);
			if (l > best_len) { best_len = l; best = srv_mnts[i].id; }
		}
	}
	return best;
}

static int add_mnt_locked(const char *target, const char *fstype, const char *source, uint64_t flags,
                          const char *opts, uint32_t dev_minor, int builtin) {
	int slot = -1;
	for (int i = 0; i < MAX_MOUNTS; i++) {
		if (!srv_mnts[i].used) { if (slot < 0) slot = i; continue; }
		// Same target stacks (tmpfs over the cgroup2 mount, as OpenRC/elogind do for hybrid cgroups); "/" cannot.
		if (!strcmp(srv_mnts[i].target, target) && !strcmp(target, "/")) return -16;  // EBUSY
	}
	if (slot < 0) return -28;  // ENOSPC
	struct mnt *m = &srv_mnts[slot];
	memset(m, 0, sizeof *m);
	m->used = 1;
	m->id = next_mnt_id++;
	m->parent = strcmp(target, "/") ? find_parent_mnt_locked(target) : 0;
	m->builtin = builtin;
	m->dev_minor = dev_minor ? dev_minor : (uint32_t)(200 + slot);
	m->magic = fs_magic_of(fstype);
	m->flags = flags;
	norm_guest(target, m->target, sizeof m->target);
	snprintf(m->fstype, sizeof m->fstype, "%s", fstype);
	snprintf(m->source, sizeof m->source, "%s", source && *source ? source : fstype);
	fmt_opts(flags, opts, m->opts, sizeof m->opts);
	return slot;
}

static void write_mounts_from(FILE *f, const struct mnt *arr, int n, int mountinfo) {
	for (int i = 0; i < n; i++) {
		const struct mnt *m = &arr[i];
		if (!m->used) continue;
		if (!mountinfo) {
			fprintf(f, "%s %s %s %s 0 0\n", m->source, m->target, m->fstype, m->opts);
		} else {
			uint32_t dm = m->dev_minor ? m->dev_minor : 1;
			char dev[24];  // the root is the virtual disk's partition (sysfs_block.c): 254:1
			snprintf(dev, sizeof dev, m->builtin && !strcmp(m->target, "/") ? "254:1" : "0:%u", dm);
			fprintf(f, "%d %d %s / %s %s - %s %s %s\n",
			        m->id, m->parent, dev, m->target, m->opts, m->fstype, m->source, m->opts);
		}
	}
}

// ---- cgroup v2 backing helpers (caller holds ml) ----
static int root_used(int r) { return croots[r].path[0] != 0; }
static int root_v1(int r) { return r > 0; }
static int cg_any_root(void) { for (int r = 0; r < MAX_ROOTS; r++) if (root_used(r)) return 1; return 0; }

static void host_cg_path_r(int r, const char *rel, char *out, size_t cap) {
	if (!strcmp(rel, "/")) snprintf(out, cap, "%s%s", srv_root, croots[r].path);
	else snprintf(out, cap, "%s%s%s", srv_root, croots[r].path, rel);
}

static void cg_mkdirs_host(const char *p) {
	char tmp[1300];
	snprintf(tmp, sizeof tmp, "%s", p);
	for (char *s = tmp + strlen(srv_root) + 1; *s; s++)
		if (*s == '/') { *s = 0; mkdir(tmp, 0755); *s = '/'; }
	mkdir(tmp, 0755);
}

// Write file IN PLACE (never unlink) so kqueue/inotify watches stay attached to the same inode.
static void cg_write_inplace(const char *dir, const char *name, const char *text) {
	char p[1400];
	snprintf(p, sizeof p, "%s/%s", dir, name);
	int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0) return;
	size_t l = strlen(text);
	if (l) (void)!write(fd, text, l);
	close(fd);
}

static struct cgrp *cg_by_id_locked(int id);
static struct cgrp *cg_by_path_locked(const char *rel);

// Writes c's controller state into its v2 directory: cgroup.controllers, cgroup.subtree_control, and the files that
// exist only while the parent has that controller enabled.
static void cg_sync_ctls_locked(int r, struct cgrp *c) {
	struct cgrp *p = c->id ? cg_by_id_locked(c->parent) : NULL;
	unsigned sets[2] = {p ? p->subtree : CTL_ALL, c->subtree};
	char hp[1300], f[1400];
	host_cg_path_r(r, c->path, hp, sizeof hp);
	for (int k = 0; k < 2; k++) {
		char t[64] = "";
		for (int i = 0; i < NCTL; i++) if (sets[k] & 1u << i) { if (*t) strcat(t, " "); strcat(t, cg_ctls[i]); }
		if (*t) strcat(t, "\n");
		cg_write_inplace(hp, k ? "cgroup.subtree_control" : "cgroup.controllers", t);
	}
	if (!c->id) return;  // the root cgroup has no memory.current / pids.current
	static const struct { unsigned ctl; const char *name; } files[] = {{CTL_MEMORY, "memory.current"}, {CTL_PIDS, "pids.current"}};
	for (int i = 0; i < 2; i++) {
		if (sets[0] & files[i].ctl) { cg_write_inplace(hp, files[i].name, ""); continue; }
		snprintf(f, sizeof f, "%s/%s", hp, files[i].name);
		unlink(f);
	}
}

static void cg_create_files_r(int r, const char *rel, int populated) {
	char hp[1300], ev[64];
	host_cg_path_r(r, rel, hp, sizeof hp);
	cg_mkdirs_host(hp);
	cg_write_inplace(hp, "cgroup.procs", "");
	if (root_v1(r)) {  // cgroup v1 file set
		cg_write_inplace(hp, "tasks", "");
		cg_write_inplace(hp, "notify_on_release", "0\n");
		cg_write_inplace(hp, "cgroup.clone_children", "0\n");
		if (!strcmp(rel, "/")) cg_write_inplace(hp, "release_agent", "");
		return;
	}
	snprintf(ev, sizeof ev, "populated %d\nfrozen 0\n", populated ? 1 : 0);
	cg_write_inplace(hp, "cgroup.events", ev);
	cg_write_inplace(hp, "cgroup.threads", "");
	struct cgrp *c = cg_by_path_locked(rel);
	if (c) cg_sync_ctls_locked(r, c);
	cg_write_inplace(hp, "cpu.stat", "");
	cg_write_inplace(hp, "cgroup.type", "domain\n");
	cg_write_inplace(hp, "cgroup.max.depth", "max\n");
	cg_write_inplace(hp, "cgroup.max.descendants", "max\n");
	cg_write_inplace(hp, "cgroup.stat", "nr_descendants 0\nnr_dying_descendants 0\n");
	cg_write_inplace(hp, "cgroup.kill", "");
}

static void cg_create_files(const char *rel, int populated) {
	for (int r = 0; r < MAX_ROOTS; r++) if (root_used(r)) cg_create_files_r(r, rel, populated);
}

static void cg_remove_files_r(int r, const char *rel);
static void cg_remove_files(const char *rel) {
	for (int r = 0; r < MAX_ROOTS; r++) if (root_used(r)) cg_remove_files_r(r, rel);
}

static void cg_remove_files_r(int r, const char *rel) {
	static const char *const files[] = {
		"cgroup.events", "cgroup.procs", "cgroup.threads", "cgroup.controllers",
		"cgroup.subtree_control", "cgroup.type", "cgroup.kill", "cgroup.max.depth", "cgroup.max.descendants",
		"cgroup.stat", "cpu.stat", "memory.current", "pids.current", "tasks", "notify_on_release", "cgroup.clone_children", "release_agent"
	};
	char hp[1300], p[1400];
	host_cg_path_r(r, rel, hp, sizeof hp);
	for (size_t i = 0; i < sizeof files / sizeof *files; i++) {
		snprintf(p, sizeof p, "%s/%s", hp, files[i]);
		unlink(p);
	}
	if (strcmp(rel, "/")) rmdir(hp);  // the mount point itself is a guest directory; the guest rmdirs it
}

static struct cgrp *cg_by_id_locked(int id) {
	for (int i = 0; i < MAX_CGROUPS; i++) if (cgrps[i].used && cgrps[i].id == id) return &cgrps[i];
	return NULL;
}

static struct cgrp *cg_by_path_locked(const char *rel) {
	for (int i = 0; i < MAX_CGROUPS; i++) if (cgrps[i].used && !strcmp(cgrps[i].path, rel)) return &cgrps[i];
	return NULL;
}

static int cg_subtree_populated_locked(int id) {
	struct cgrp *c = cg_by_id_locked(id);
	if (!c) return 0;
	if (c->nprocs > 0) return 1;
	for (int i = 0; i < MAX_CGROUPS; i++)
		if (cgrps[i].used && cgrps[i].parent == id && cg_subtree_populated_locked(cgrps[i].id)) return 1;
	return 0;
}

static void cg_update_events_locked(int id) {
	while (id >= 0) {
		struct cgrp *c = cg_by_id_locked(id);
		if (!c) break;
		int pop = cg_subtree_populated_locked(id);
		if (pop != c->populated) {
			c->populated = pop;
			char hp[1300], ev[64];
			snprintf(ev, sizeof ev, "populated %d\nfrozen 0\n", pop);
			for (int r = 0; r < MAX_ROOTS; r++) {
				if (!root_used(r) || root_v1(r)) continue;
				host_cg_path_r(r, c->path, hp, sizeof hp);
				cg_write_inplace(hp, "cgroup.events", ev);
			}
		}
		if (id == 0) break;
		id = c->parent;
	}
}

// Linux's "no internal processes" rule: a non-root cgroup that hands controllers ctl to its children may not hold
// processes itself, unless they are all threaded ones and no child is populated.
// shortcut: threaded cgroups (cgroup.type "threaded") do not exist here, upgrade if a guest writes that type
static int cg_no_tasks_locked(struct cgrp *c, unsigned ctl) {
	if (!c->id || !ctl) return 0;
	if (ctl & CTL_DOMAIN) return 1;
	for (int i = 0; i < MAX_CGROUPS; i++) if (cgrps[i].used && cgrps[i].parent == c->id && cgrps[i].populated) return 1;
	return 0;
}

// cgroup.subtree_control write: controllers to enable / disable for c's children
static long cg_set_subtree_locked(struct cgrp *c, unsigned en, unsigned dis) {
	struct cgrp *p = c->id ? cg_by_id_locked(c->parent) : NULL;
	en &= ~c->subtree;
	dis &= c->subtree;
	if (en & ~(p ? p->subtree : CTL_ALL)) return -2;  // ENOENT: not in cgroup.controllers
	for (int i = 0; i < MAX_CGROUPS; i++)
		if (cgrps[i].used && cgrps[i].parent == c->id && cgrps[i].subtree & dis) return -16;  // EBUSY: a child passes it on
	if (en && c->nprocs > 0 && cg_no_tasks_locked(c, c->subtree | en)) return -16;
	if (!en && !dis) return 0;
	c->subtree = (c->subtree | en) & ~dis;
	if (!root_used(0)) return 0;
	cg_sync_ctls_locked(0, c);
	for (int i = 0; i < MAX_CGROUPS; i++) if (cgrps[i].used && cgrps[i].parent == c->id) cg_sync_ctls_locked(0, &cgrps[i]);
	return 0;
}

static int cg_is_descendant_locked(int id, int anc) {
	for (int cur = id, guard = 0; guard < MAX_CGROUPS; guard++) {
		if (cur == anc) return 1;
		if (cur == 0) return 0;
		struct cgrp *c = cg_by_id_locked(cur);
		if (!c) return 0;
		cur = c->parent;
	}
	return 0;
}

static int cg_add_dir_locked(const char *rel) {
	if (cg_by_path_locked(rel)) return 0;  // already exists
	int slot = -1;
	for (int i = 0; i < MAX_CGROUPS; i++) if (!cgrps[i].used) { slot = i; break; }
	if (slot < 0) return -28;  // ENOSPC
	char par[256];
	snprintf(par, sizeof par, "%s", rel);
	char *sl = strrchr(par, '/');
	if (sl && sl != par) *sl = 0; else strcpy(par, "/");
	struct cgrp *p = cg_by_path_locked(par);
	if (!p) return -2;  // ENOENT
	struct cgrp *c = &cgrps[slot];
	memset(c, 0, sizeof *c);
	c->used = 1;
	c->id = next_cg_id++;
	c->parent = p->id;
	snprintf(c->path, sizeof c->path, "%s", rel);
	cg_create_files(rel, 0);
	return 0;
}

static void cg_remove_tree(const char *hp) {
	DIR *d = opendir(hp);
	if (!d) return;
	struct dirent *de;
	while ((de = readdir(d))) {
		if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
		char p[1400];
		if (snprintf(p, sizeof p, "%s/%s", hp, de->d_name) >= (int)sizeof p) continue;
		struct stat st;
		if (!lstat(p, &st) && S_ISDIR(st.st_mode)) { cg_remove_tree(p); rmdir(p); }
		else unlink(p);
	}
	closedir(d);
}

// Attach hierarchy root `r` (mount point `target`) to the one cgroup tree, creating the tree if no root exists yet.
static void cg_init_root_locked(int r, const char *target, const char *name, int clean) {
	if (!cg_any_root()) {
		memset(cgrps, 0, sizeof cgrps);
		next_cg_id = 1;
		cgrps[0].used = 1;
		cgrps[0].id = 0;
		cgrps[0].parent = -1;
		strcpy(cgrps[0].path, "/");
		// Count any live processes already in the server (they all start in cg_id 0).
		int total = lx_kproc_cg_count(0);
		cgrps[0].nprocs = total;
		cgrps[0].populated = total > 0 ? 1 : 0;
	}
	snprintf(croots[r].path, sizeof croots[r].path, "%s", target);
	snprintf(croots[r].name, sizeof croots[r].name, "%s", name ? name : "");
	if (clean) {
		char hp[1300];
		host_cg_path_r(r, "/", hp, sizeof hp);
		cg_remove_tree(hp);
	}
	// Mirror every existing cgroup (parents first: shorter paths sort before their children).
	for (size_t len = 1; len < 256; len++)
		for (int i = 0; i < MAX_CGROUPS; i++)
			if (cgrps[i].used && strlen(cgrps[i].path) == len) cg_create_files_r(r, cgrps[i].path, cgrps[i].populated);
}

static void cg_rel_from_guest(const char *g, char *rel, size_t cap, char *base, size_t bcap) {
	size_t rl = 0;
	int found = 0;
	for (int r = 0; r < MAX_ROOTS; r++) {
		size_t l = strlen(croots[r].path);
		if (l && !strncmp(g, croots[r].path, l) && (!g[l] || g[l] == '/') && l >= rl) { rl = l; found = 1; }
	}
	if (!found) {
		rel[0] = 0;
		if (base) base[0] = 0;
		return;
	}
	const char *sub = g + rl;
	char tmp[256];
	norm_guest(*sub ? sub : "/", tmp, sizeof tmp);
	if (base) {
		char *sl = strrchr(tmp, '/');
		const char *nm = sl ? sl + 1 : tmp;
		snprintf(base, bcap, "%s", nm);
		if (sl && sl != tmp) *sl = 0; else strcpy(tmp, "/");
	}
	snprintf(rel, cap, "%s", tmp);
}

// ---- server init & process lifecycle hooks ----
void lx_mnt_server_init(const char *root) {
	pthread_mutex_lock(&ml);
	if (!realpath(root, srv_root)) strncpy(srv_root, root, sizeof srv_root - 1);
	size_t rl = strlen(srv_root);
	while (rl > 1 && srv_root[rl - 1] == '/') srv_root[--rl] = 0;
	memset(srv_mnts, 0, sizeof srv_mnts);
	atomic_store(&lx_ro_mounts, 0);
	if (lx_futex_sleepers(0)) memset((void *)lx_futex_sleepers(0), 0, SHARED / 2);  // an earlier guest's, if it was killed
	next_mnt_id = 1;
	memset(croots, 0, sizeof croots);
	// Built-in mounts (order matches parent-child hierarchy).
	add_mnt_locked("/", "ext4", "/dev/vda1", LX_MS_RELATIME, NULL, 1, 1);
	srv_mnts[0].dev_minor = 0;  // keep host st_dev for root
	add_mnt_locked("/proc", "proc", "proc", LX_MS_NOSUID | LX_MS_NODEV | LX_MS_NOEXEC, NULL, 4, 1);
	add_mnt_locked("/sys", "sysfs", "sysfs", LX_MS_NOSUID | LX_MS_NODEV | LX_MS_NOEXEC, NULL, 6, 1);
	add_mnt_locked("/dev", "devtmpfs", "devtmpfs", 0, NULL, 5, 1);
	add_mnt_locked("/dev/shm", "tmpfs", "tmpfs", LX_MS_NOSUID | LX_MS_NODEV, NULL, 7, 1);
	add_mnt_locked("/dev/pts", "devpts", "devpts", LX_MS_NOSUID | LX_MS_NOEXEC, NULL, 8, 1);
	add_mnt_locked("/sys/fs/cgroup", "cgroup2", "cgroup2", LX_MS_NOSUID | LX_MS_NODEV | LX_MS_NOEXEC, "nsdelegate", 9, 1);
	cg_init_root_locked(0, "/sys/fs/cgroup", "", 1);
	mnt_publish_locked();
	pthread_mutex_unlock(&ml);
}

void lx_cg_proc_add(int cg_id) {
	pthread_mutex_lock(&ml);
	struct cgrp *c = cg_by_id_locked(cg_id);
	if (c) { c->nprocs++; cg_update_events_locked(cg_id); }
	pthread_mutex_unlock(&ml);
}

void lx_cg_proc_del(int cg_id) {
	pthread_mutex_lock(&ml);
	struct cgrp *c = cg_by_id_locked(cg_id);
	if (c && c->nprocs > 0) { c->nprocs--; cg_update_events_locked(cg_id); }
	pthread_mutex_unlock(&ml);
}

// ---- server IPC handlers ----
// K_MOUNT data: NUL-separated "target\0fstype\0source\0opts\0"
static long mnt_op(int op, uint64_t a, const char *d, int *fd_out);
long lx_mnt_op(int op, uint64_t a, const char *d, int *fd_out) {
	long r = mnt_op(op, a, d, fd_out);
	if (op == 2) return r;
	int n = 0;
	pthread_mutex_lock(&ml);
	for (int i = 0; i < MAX_MOUNTS; i++) n += srv_mnts[i].used && srv_mnts[i].flags & LX_MS_RDONLY;
	pthread_mutex_unlock(&ml);
	if (n != atomic_load(&lx_ro_mounts)) lx_kproc_ro_mounts(n);  // before the caller hears of the mount
	return r;
}

static long mnt_op(int op, uint64_t a, const char *d, int *fd_out) {
	if (op == 2) {  // K_MNTINFO: a = 0 (/proc/mounts), 1 (/proc/self/mountinfo)
		int fd = lx_proc_tmp();
		if (fd < 0) return fd;
		FILE *f = fdopen(dup(fd), "w");
		if (!f) { close(fd); return -12; }
		pthread_mutex_lock(&ml);
		write_mounts_from(f, srv_mnts, MAX_MOUNTS, (int)a);
		pthread_mutex_unlock(&ml);
		fclose(f);
		lseek(fd, 0, SEEK_SET);
		*fd_out = fd;
		return 0;
	}
	if (op == 1) {  // K_UMOUNT: a = flags, d = target
		char tgt[256];
		norm_guest(d, tgt, sizeof tgt);
		pthread_mutex_lock(&ml);
		long r = -22;  // EINVAL: not a mount point
		for (int i = 0; i < MAX_MOUNTS; i++) {
			if (!srv_mnts[i].used || strcmp(srv_mnts[i].target, tgt)) continue;
			if (srv_mnts[i].builtin && !strcmp(tgt, "/")) { r = -16; break; }
			int busy = 0;
			// Only the topmost mount on a target can be unmounted (mounts stack like on Linux).
			for (int j = 0; j < MAX_MOUNTS; j++)
				if (srv_mnts[j].used && !strcmp(srv_mnts[j].target, tgt) && srv_mnts[j].id > srv_mnts[i].id) { busy = 2; break; }
			if (busy) continue;
			// Refuse if another mount sits underneath it.
			for (int j = 0; j < MAX_MOUNTS; j++)
				if (j != i && srv_mnts[j].used && path_under(srv_mnts[j].target, tgt) &&
				    !(!strcmp(srv_mnts[j].target, tgt) && srv_mnts[j].id < srv_mnts[i].id)) { busy = 1; break; }
			if (busy) { r = -16; break; }
			if (srv_mnts[i].magic == LX_CGROUP2_MAGIC || srv_mnts[i].magic == LX_CGROUP_MAGIC) {
				int ri = -1, nroots = 0;
				for (int k = 0; k < MAX_ROOTS; k++) {
					if (root_used(k)) nroots++;
					if (root_used(k) && !strcmp(croots[k].path, tgt)) ri = k;
				}
				if (ri >= 0) {
					if (nroots == 1)
						for (int j = 0; j < MAX_CGROUPS; j++)
							if (cgrps[j].used && cgrps[j].id != 0) { busy = 1; break; }
					if (busy) { r = -16; break; }
					for (size_t len = 256; len > 0; len--)  // children before parents
						for (int j = 0; j < MAX_CGROUPS; j++)
							if (cgrps[j].used && strlen(cgrps[j].path) == len) cg_remove_files_r(ri, cgrps[j].path);
					croots[ri].path[0] = 0;
					if (nroots == 1) cgrps[0].used = 0;
				}
			}
			srv_mnts[i].used = 0;
			mnt_publish_locked();
			r = 0;
			break;
		}
		pthread_mutex_unlock(&ml);
		return r;
	}
	// K_MOUNT
	if (a & (LX_MS_BIND | LX_MS_MOVE)) return -95;  // EOPNOTSUPP
	const char *target = d;
	const char *fstype = target + strlen(target) + 1;
	const char *source = fstype + strlen(fstype) + 1;
	const char *opts = source + strlen(source) + 1;
	if ((size_t)(opts - d) >= 256) return -22;
	char tgt[256];
	norm_guest(target, tgt, sizeof tgt);
	// Remount existing mount.
	if (a & LX_MS_REMOUNT) {
		pthread_mutex_lock(&ml);
		long r = -22;
		for (int i = 0; i < MAX_MOUNTS; i++) {
			if (!srv_mnts[i].used || strcmp(srv_mnts[i].target, tgt)) continue;
			srv_mnts[i].flags = a & ~LX_MS_REMOUNT;
			fmt_opts(srv_mnts[i].flags, opts, srv_mnts[i].opts, sizeof srv_mnts[i].opts);
			mnt_publish_locked();
			r = 0;
			break;
		}
		pthread_mutex_unlock(&ml);
		return r;
	}
	// Verify target exists and is a directory on the host.
	char hp[1300];
	struct stat st;
	if (snprintf(hp, sizeof hp, "%s%s", srv_root, tgt) >= (int)sizeof hp) return -36;
	if (stat(hp, &st)) return lx_err(errno);
	if (!S_ISDIR(st.st_mode)) return -20;  // ENOTDIR
	if (strcmp(fstype, "tmpfs") && strcmp(fstype, "cgroup2") && strcmp(fstype, "proc") &&
	    strcmp(fstype, "sysfs") && strcmp(fstype, "devtmpfs") && strcmp(fstype, "devpts") && strcmp(fstype, "cgroup"))
		return -19;  // ENODEV
	pthread_mutex_lock(&ml);
	int ri = -1;
	const char *vname = NULL;
	if (!strcmp(fstype, "cgroup2")) {
		if (root_used(0)) { pthread_mutex_unlock(&ml); return -16; }  // EBUSY: unified hierarchy already mounted
		ri = 0;
	} else if (!strcmp(fstype, "cgroup")) {
		// v1 hierarchy: only named ("none,name=X") ones; there are no controllers to bind.
		vname = strstr(opts, "name=");
		if (!vname) { pthread_mutex_unlock(&ml); return -22; }
		vname += 5;
		for (int k = 1; k < MAX_ROOTS && ri < 0; k++) if (!root_used(k)) ri = k;
		if (ri < 0) { pthread_mutex_unlock(&ml); return -28; }
	}
	int slot = add_mnt_locked(tgt, fstype, source, a, opts, 0, 0);
	if (slot >= 0) {
		if (ri >= 0) {
			char nm[64];
			snprintf(nm, sizeof nm, "%.63s", vname ? vname : "");
			char *cm = strchr(nm, ',');
			if (cm) *cm = 0;
			cg_init_root_locked(ri, tgt, nm, 0);
		}
		mnt_publish_locked();
	}
	pthread_mutex_unlock(&ml);
	return slot < 0 ? slot : 0;
}

long lx_cg_op(int op, int caller, int pid, char *d, int *fd_out) {
	if (op == LX_CG_PIDPATH) {
		// Reply: the whole /proc/PID/cgroup text (v1 name=X lines first, as Linux lists them, then "0::").
		int cid = pid == 1 ? 0 : lx_kproc_get_cg(pid ? pid : caller);
		if (cid < 0) return -3;  // ESRCH
		pthread_mutex_lock(&ml);
		struct cgrp *c = cg_by_id_locked(cid);
		const char *path = c ? c->path : "/";
		int n = 0;
		for (int k = MAX_ROOTS - 1; k > 0; k--)
			if (root_used(k) && n < 200) n += snprintf(d + n, 256 - (size_t)n, "%d:name=%s:%s\n", k, croots[k].name, path);
		snprintf(d + n, 256 - (size_t)n, "0::%s\n", path);
		pthread_mutex_unlock(&ml);
		return 0;
	}
	char rel[256];
	pthread_mutex_lock(&ml);
	cg_rel_from_guest(d, rel, sizeof rel, NULL, 0);
	if (!rel[0]) { pthread_mutex_unlock(&ml); return -2; }  // ENOENT: not under cgroup2
	if (op == LX_CG_MKDIR) {
		long r = cg_add_dir_locked(rel);
		pthread_mutex_unlock(&ml);
		return r;
	}
	if (op == LX_CG_RMDIR) {
		if (!strcmp(rel, "/")) { pthread_mutex_unlock(&ml); return -16; }
		struct cgrp *c = cg_by_path_locked(rel);
		if (!c) { pthread_mutex_unlock(&ml); return -2; }
		if (c->nprocs > 0) { pthread_mutex_unlock(&ml); return -16; }  // EBUSY
		for (int i = 0; i < MAX_CGROUPS; i++)
			if (cgrps[i].used && cgrps[i].parent == c->id) { pthread_mutex_unlock(&ml); return -16; }  // EBUSY
		cg_remove_files(rel);
		c->used = 0;
		pthread_mutex_unlock(&ml);
		return 0;
	}
	struct cgrp *c = cg_by_path_locked(rel);
	if (!c) { pthread_mutex_unlock(&ml); return -2; }
	int cid = c->id;
	if (op == LX_CG_SUBTREE) {
		long r = cg_set_subtree_locked(c, (unsigned)pid & CTL_ALL, (unsigned)pid >> 8 & CTL_ALL);
		pthread_mutex_unlock(&ml);
		return r;
	}
	int ids[MAX_CGROUPS], nids = 0;
	if (op == LX_CG_KILL || (op == LX_CG_PROCS && pid)) {
		for (int i = 0; i < MAX_CGROUPS; i++)
			if (cgrps[i].used && cg_is_descendant_locked(cgrps[i].id, cid)) ids[nids++] = cgrps[i].id;
	} else ids[nids++] = cid;
	if (op == LX_CG_PROCS) {  // pid != 0: with all descendants' processes
		pthread_mutex_unlock(&ml);
		int fd = lx_proc_tmp();
		if (fd < 0) return fd;
		FILE *f = fdopen(dup(fd), "w");
		if (f) {
			for (int i = 0; i < nids; i++) lx_kproc_write_cg_pids(ids[i], f);
			fclose(f);
		}
		lseek(fd, 0, SEEK_SET);
		*fd_out = fd;
		return 0;
	}
	if (op == LX_CG_ATTACH) {
		int full = cg_no_tasks_locked(c, c->subtree);
		pthread_mutex_unlock(&ml);
		int target = pid ? pid : caller;
		if (full && lx_kproc_get_cg(target) >= 0) return -16;  // EBUSY
		int old_id = lx_kproc_set_cg(target, cid);
		if (old_id < 0) return -3;  // ESRCH
		if (old_id != cid) {
			pthread_mutex_lock(&ml);
			struct cgrp *oc = cg_by_id_locked(old_id);
			struct cgrp *nc = cg_by_id_locked(cid);
			if (oc && oc->nprocs > 0) oc->nprocs--;
			if (nc) nc->nprocs++;
			cg_update_events_locked(old_id);
			cg_update_events_locked(cid);
			pthread_mutex_unlock(&ml);
		}
		return 0;
	}
	if (op == LX_CG_KILL) {
		pthread_mutex_unlock(&ml);
		lx_kproc_kill_cg_pids(ids, nids, 9 /* SIGKILL */);
		return 0;
	}
	pthread_mutex_unlock(&ml);
	return -22;
}

// ---- client mount cache ----
// A new guest in this host process, before it has threads: the cache directory may have been made again since
void lx_mnt_forget(void) {
	if (mnt_gen) munmap((void *)mnt_gen, SHARED);
	mnt_gen = NULL;
	mnt_gen_tried = 0;
	cli_n = 0;
}

static void cli_refresh_locked(void) {
	static uint64_t seen;
	mnt_gen_map();
	uint64_t g = mnt_gen ? atomic_load(mnt_gen) : 0;  // before the table is read: a change after that is seen next time
	if (mnt_gen && cli_n && g == seen) return;
	if (lk_is_server()) {
		pthread_mutex_lock(&ml);
		memcpy(cli_mnts, srv_mnts, sizeof cli_mnts);
		cli_n = MAX_MOUNTS;
		pthread_mutex_unlock(&ml);
		seen = g;
		return;
	}
	if (lxk_cfg && lxk_cfg->cache) {
		char p[1200];
		struct stat st;
		snprintf(p, sizeof p, "%s/.mounts", lxk_cfg->cache);
		if (!stat(p, &st)) {
			if (!mnt_gen && cli_n && st.st_mtimespec.tv_sec == cli_mt.tv_sec && st.st_mtimespec.tv_nsec == cli_mt.tv_nsec) return;
			int fd = open(p, O_RDONLY | O_CLOEXEC);
			if (fd >= 0) {
				ssize_t k = read(fd, cli_mnts, sizeof cli_mnts);
				close(fd);
				if (k > 0) {
					cli_n = (int)((size_t)k / sizeof cli_mnts[0]);
					cli_mt = st.st_mtimespec;
					seen = g;
					return;
				}
			}
		}
	}
	if (!cli_n) {  // fallback defaults if cache/.mounts isn't reachable
		memset(cli_mnts, 0, sizeof cli_mnts);
		cli_mnts[0] = (struct mnt){.used = 1, .id = 1, .dev_minor = 0, .magic = LX_EXT4_MAGIC, .flags = LX_MS_RELATIME,
		                           .target = "/", .fstype = "ext4", .source = "/dev/vda1", .opts = "rw,relatime"};
		cli_mnts[1] = (struct mnt){.used = 1, .id = 2, .dev_minor = 9, .magic = LX_CGROUP2_MAGIC,
		                           .flags = LX_MS_NOSUID | LX_MS_NODEV | LX_MS_NOEXEC,
		                           .target = "/sys/fs/cgroup", .fstype = "cgroup2", .source = "cgroup2",
		                           .opts = "rw,nosuid,nodev,noexec,nsdelegate"};
		cli_n = 2;
	}
}

void lx_mnt_client_refresh(void) {  // after this process's mount or umount: the count has moved
	pthread_mutex_lock(&cl_ml);
	cli_mt.tv_sec = cli_mt.tv_nsec = 0;
	cli_refresh_locked();
	pthread_mutex_unlock(&cl_ml);
}

static int find_mnt_for(const char *guest_path, struct mnt *out) {
	char norm[256];
	norm_guest(guest_path, norm, sizeof norm);
	pthread_mutex_lock(&cl_ml);
	cli_refresh_locked();
	int found = -1;
	size_t best = 0;
	for (int i = 0; i < cli_n; i++) {
		if (!cli_mnts[i].used || !path_under(norm, cli_mnts[i].target)) continue;
		size_t l = strlen(cli_mnts[i].target);
		if (l > best || (l == best && found >= 0 && cli_mnts[i].id > cli_mnts[found].id)) { best = l; found = i; }
	}
	if (found >= 0 && out) *out = cli_mnts[found];
	pthread_mutex_unlock(&cl_ml);
	return found >= 0;
}

static int is_cg_path(const char *g, struct mnt *mout, const char **sub_out) {
	struct mnt m;
	if (!find_mnt_for(g, &m) || (m.magic != LX_CGROUP2_MAGIC && m.magic != LX_CGROUP_MAGIC)) return 0;
	if (mout) *mout = m;
	if (sub_out) {
		size_t l = strlen(m.target);
		const char *s = g + l;
		while (*s == '/') s++;
		*sub_out = s;
	}
	return 1;
}

static int cg_ctl_kind(const char *g) {
	const char *sub;
	if (!is_cg_path(g, NULL, &sub) || !*sub) return 0;
	const char *b = strrchr(sub, '/');
	b = b ? b + 1 : sub;
	if (!strcmp(b, "cgroup.procs") || !strcmp(b, "tasks")) return 1;
	if (!strcmp(b, "cgroup.kill")) return 2;
	if (!strcmp(b, "cgroup.subtree_control")) return 3;
	if (!strcmp(b, "cgroup.threads")) return 4;
	if (!strcmp(b, "cpu.stat")) return 5;
	if (!strcmp(b, "memory.current")) return 6;
	if (!strcmp(b, "pids.current")) return 7;
	return 0;
}

static int cg_ro_file(const char *g) {
	const char *sub;
	if (!is_cg_path(g, NULL, &sub) || !*sub) return 0;
	const char *b = strrchr(sub, '/');
	b = b ? b + 1 : sub;
	return !strcmp(b, "cgroup.events") || !strcmp(b, "cgroup.controllers") || !strcmp(b, "cgroup.stat") ||
	       cg_ctl_kind(g) >= 5;
}

int lx_cg_is_ctl(const char *g) { return cg_ctl_kind(g) != 0; }

int lx_mnt_stat(const char *g, struct stat *st) {
	if (!g) return 0;
	struct mnt m;
	if (!find_mnt_for(g, &m)) return 0;
	if (!m.dev_minor && m.magic != LX_CGROUP2_MAGIC && m.magic != LX_CGROUP_MAGIC) return 1;
	if (m.dev_minor && !S_ISCHR(st->st_mode) && !S_ISBLK(st->st_mode))
		st->st_dev = makedev(0, m.dev_minor);
	if ((m.magic == LX_CGROUP2_MAGIC || m.magic == LX_CGROUP_MAGIC) && S_ISREG(st->st_mode)) {
		st->st_size = 0;  // virtual cgroupfs files report size 0 on Linux
		if (cg_ro_file(g)) st->st_mode = (st->st_mode & ~0222) | 0444;
		else if (cg_ctl_kind(g) == 2) st->st_mode = (st->st_mode & ~0777) | 0200;  // cgroup.kill
	}
	return 0;
}

_Atomic int lx_ro_mounts;
int lx_mnt_readonly(const char *g) {
	struct mnt m;
	return find_mnt_for(g, &m) && m.flags & LX_MS_RDONLY;
}

int lx_mnt_id(const char *g, int *top) {
	struct mnt m;
	if (!g || !find_mnt_for(g, &m)) return 0;
	if (top) *top = !strcmp(m.target, g);
	return m.id;
}

int lx_mnt_statfs(const char *g, uint64_t *o) {
	struct mnt m;
	if (!g || !find_mnt_for(g, &m)) return 0;
	o[0] = m.magic;
	o[10] = st_flags_of(m.flags);
	return 1;
}

static int cg_parent_guest(const char *g, char *dir, size_t cap) {
	snprintf(dir, cap, "%s", g);
	char *sl = strrchr(dir, '/');
	if (!sl || sl == dir) { snprintf(dir, cap, "/"); return 0; }
	*sl = 0;
	return 0;
}

long lx_cg_open(const char *hp, const char *g, long fl, int *is_cg) {
	*is_cg = 0;
	int kind = cg_ctl_kind(g);
	if (!kind) return 1;  // not a special cgroup control file
	if (kind == 2 && (fl & 3) == 0) return -13;  // cgroup.kill is write-only (EACCES)
	int dfl = lx_open_flags(fl & ~01000L);  // ignore O_TRUNC on virtual files
	long fd = lx_above_std(open(hp, dfl, 0644));
	if (fd < 0) return fd;
	*is_cg = 1;
	return fd;
}

// Text of cgroup.threads (kind 4: the cgroup's own thread ids, 0: its subtree's), or cpu.stat, memory.current, pids.current (5..7, over
// the whole subtree) of guest directory dir, in a temp file. Runs in the reader: the threads of a process are asked
// from that process, which the kernel server must not wait for.
// shortcut: cpu.stat has no time of exited processes, so it can go down; upgrade by reporting it to the server at exit
static long cg_live(int kind, char *dir) {
	int pfd = -1;
	long r = lk_cg(LX_CG_PROCS, kind != 4, dir, &pfd);
	if (r < 0 || pfd < 0) { if (pfd >= 0) close(pfd); return r < 0 ? r : -5; }
	FILE *in = fdopen(pfd, "r");
	if (!in) { close(pfd); return -12; }
	int fd = lx_proc_tmp();
	FILE *f = fd < 0 ? NULL : fdopen(dup(fd), "w");
	if (!f) { fclose(in); if (fd >= 0) close(fd); return fd < 0 ? fd : -12; }
	uint64_t use[3] = {0};  // user ns, system ns, rss
	int pid, nthr = 0;
	while (fscanf(in, "%d", &pid) == 1) {
		if (kind == 5 || kind == 6) lx_proc_usage(pid, use);
		else nthr += lx_proc_tids(pid, kind == 7 ? NULL : f);
	}
	fclose(in);
	if (kind == 5)
		fprintf(f, "usage_usec %llu\nuser_usec %llu\nsystem_usec %llu\n", (unsigned long long)(use[0] / 1000 + use[1] / 1000),
		        (unsigned long long)(use[0] / 1000), (unsigned long long)(use[1] / 1000));
	else if (kind == 6) fprintf(f, "%llu\n", (unsigned long long)use[2]);
	else if (kind == 7) fprintf(f, "%d\n", nthr);
	fclose(f);
	return fd;
}

static int cg_has_tid(char *dir, int kind, int tid) {  // tid is in cg_live's list; -errno on failure
	long fd = cg_live(kind, dir);
	if (fd < 0) return (int)fd;
	lseek((int)fd, 0, SEEK_SET);
	FILE *f = fdopen((int)fd, "r");
	if (!f) { close((int)fd); return -12; }
	int t, hit = 0;
	while (!hit && fscanf(f, "%d", &t) == 1) hit = t == tid;
	fclose(f);
	return hit;
}

long lx_cg_read(int hfd, void *buf, size_t n) {
	char hp[1200];
	if (fcntl(hfd, F_GETPATH, hp) < 0) return lx_err(errno);
	const char *g = lx_guest_of_host(hp);
	if (!g) return -22;
	int kind = cg_ctl_kind(g);
	if (kind == 2) return -13;  // cgroup.kill
	if (kind == 3) {            // cgroup.subtree_control: the server keeps the file current
		ssize_t k = read(hfd, buf, n);
		return k < 0 ? lx_err(errno) : (long)k;
	}
	char dir[256];
	cg_parent_guest(g, dir, sizeof dir);
	int tfd = -1;
	long r = kind >= 4 ? cg_live(kind, dir) : lk_cg(LX_CG_PROCS, 0, dir, &tfd);
	if (kind >= 4) tfd = (int)r;
	if (r < 0 || tfd < 0) { if (tfd >= 0) close(tfd); return r < 0 ? r : -5; }
	off_t cur = lseek(hfd, 0, SEEK_CUR);
	if (cur < 0) cur = 0;
	ssize_t k = pread(tfd, buf, n, cur);
	close(tfd);
	if (k < 0) return lx_err(errno);
	lseek(hfd, cur + k, SEEK_SET);
	return (long)k;
}

// A thread can only move within its process's threaded subtree; there is none here, so only its own cgroup accepts it.
static long cg_thread_write(char *dir, int tid, size_t n) {
	if (!tid) tid = lx_self()->tid;
	int r = cg_has_tid(dir, 4, tid);
	if (r) return r < 0 ? r : (long)n;
	struct mnt m;
	if (!is_cg_path(dir, &m, NULL)) return -22;
	r = cg_has_tid(m.target, 0, tid);
	return r < 0 ? r : r ? -95 : -3;  // EOPNOTSUPP: it runs in another cgroup; ESRCH
}

long lx_cg_write(int hfd, const void *buf, size_t n) {
	char hp[1200];
	if (fcntl(hfd, F_GETPATH, hp) < 0) return lx_err(errno);
	const char *g = lx_guest_of_host(hp);
	if (!g) return -22;
	int kind = cg_ctl_kind(g);
	char dir[256], s[256];
	cg_parent_guest(g, dir, sizeof dir);
	size_t l = n < sizeof s - 1 ? n : sizeof s - 1;
	memcpy(s, buf, l);
	s[l] = 0;
	while (l && (s[l - 1] == '\n' || s[l - 1] == ' ' || s[l - 1] == '\t' || s[l - 1] == '\r')) s[--l] = 0;
	if (kind == 1 || kind == 4) {  // cgroup.procs / cgroup.threads
		char *end;
		long pid = strtol(s, &end, 10);
		if (!*s || *end || pid < 0 || pid > INT_MAX) return -22;  // EINVAL
		if (kind == 4) return cg_thread_write(dir, (int)pid, n);
		long r = lk_cg(LX_CG_ATTACH, (int)pid, dir, NULL);
		return r < 0 ? r : (long)n;
	}
	if (kind == 2) {  // cgroup.kill
		if (strcmp(s, "1")) return -22;
		long r = lk_cg(LX_CG_KILL, 0, dir, NULL);
		return r < 0 ? r : (long)n;
	}
	if (kind == 3) {  // cgroup.subtree_control: "+cpu -memory ...", a later word wins
		unsigned en = 0, dis = 0;
		if (n >= sizeof s) return -22;
		char *sv = NULL;
		for (char *w = strtok_r(s, " \n", &sv); w; w = strtok_r(NULL, " \n", &sv)) {
			int i = 0;
			while (i < NCTL && strcmp(w + 1, cg_ctls[i])) i++;
			if (i == NCTL || (*w != '+' && *w != '-')) return -22;
			if (*w == '+') en |= 1u << i, dis &= ~(1u << i); else dis |= 1u << i, en &= ~(1u << i);
		}
		long r = lk_cg(LX_CG_SUBTREE, (int)(en | dis << 8), dir, NULL);
		return r < 0 ? r : (long)n;
	}
	return -22;
}

long lx_cg_mkdir(const char *g) {
	if (!is_cg_path(g, NULL, NULL)) return 1;
	char p[256];
	if (snprintf(p, sizeof p, "%s", g) >= (int)sizeof p) return -36;
	return lk_cg(LX_CG_MKDIR, 0, p, NULL);
}

long lx_cg_rmdir(const char *g) {
	if (!is_cg_path(g, NULL, NULL)) return 1;
	char p[256];
	if (snprintf(p, sizeof p, "%s", g) >= (int)sizeof p) return -36;
	return lk_cg(LX_CG_RMDIR, 0, p, NULL);
}

long lx_cg_unlink_check(const char *g) {
	if (!is_cg_path(g, NULL, NULL)) return 0;
	return -1;  // EPERM: cgroup control files cannot be unlinked
}

long lx_cg_proc_line(int pid, FILE *f) {
	char path[256] = "0::/\n";
	long r = lk_cg(LX_CG_PIDPATH, pid, path, NULL);
	if (r < 0) return r;
	fputs(path, f);
	return 0;
}

void lx_mnt_write_mounts(FILE *f, int mountinfo) {
	int fd = -1;
	long r = lk_mntinfo(mountinfo, &fd);
	if (r >= 0 && fd >= 0) {
		char buf[4096];
		ssize_t k;
		while ((k = read(fd, buf, sizeof buf)) > 0) fwrite(buf, 1, (size_t)k, f);
		close(fd);
		return;
	}
	if (fd >= 0) close(fd);
	fprintf(f, mountinfo ? "1 0 254:1 / / rw,relatime - ext4 /dev/vda1 rw,relatime\n"
	                     : "/dev/vda1 / ext4 rw,relatime 0 0\n");
}

// A new tmpfs's root belongs to uid= and gid= with mode= (root, 1777): elogind's /run/user/N is its user's.
// shortcut: set on the directory underneath, which keeps them after umount
static void tmpfs_root(const char *hp, const char *data) {
	uint32_t uid = 0, gid = 0;
	mode_t mode = 01777;
	for (const char *o = data; o && *o; o = strchr(o, ','), o = o ? o + 1 : NULL) {
		if (!strncmp(o, "uid=", 4)) uid = (uint32_t)strtoul(o + 4, NULL, 10);
		if (!strncmp(o, "gid=", 4)) gid = (uint32_t)strtoul(o + 4, NULL, 10);
		if (!strncmp(o, "mode=", 5)) mode = (mode_t)strtoul(o + 5, NULL, 8) & 07777;
	}
	lx_perm_off(1);  // a read-only one too
	long e = lx_chown(-1, hp, 0, uid, gid);
	if (!e) e = lx_chmod(-1, hp, mode);
	lx_perm_off(0);
	if (e) LOG("[lxk] tmpfs %s: %ld", hp, e);
}

// ---- syscalls: umount2 (39), mount (40) ----
long sys_mount(long nr, struct lx_regs *r, int *handled) {
	if (nr != 39 && nr != 40) { *handled = 0; return 0; }
	*handled = 1;
	if (!lx_capable(CAP_SYS_ADMIN)) return -1;
	if (nr == 39) {  // umount2(target, flags)
		const char *t = (const char *)r->x[0];
		char hp[1200];
		long e = lx_path_file(-100, t, hp, sizeof hp);
		if (e < 0) return e;
		const char *g = lx_guest_of_host(hp);
		if (!g) return -22;
		long v = lk_umount(g, (int)r->x[1]);
		if (!v) lx_mnt_client_refresh();
		return v;
	}
	// mount(source, target, fstype, flags, data)
	const char *src = (const char *)r->x[0], *tgt = (const char *)r->x[1], *fst = (const char *)r->x[2];
	uint64_t fl = r->x[3];
	const char *data = (const char *)r->x[4];
	if (!tgt) return -14;  // EFAULT
	char hp[1200];
	long e = lx_path_file(-100, tgt, hp, sizeof hp);  // systemd and elogind mount on /proc/self/fd/N
	if (e < 0) return e;
	const char *g = lx_guest_of_host(hp);
	if (!g) return -22;
	long v = lk_mount(src ? src : "", g, fst ? fst : "", fl, data ? data : "");
	if (!v && fst && !strcmp(fst, "tmpfs") && !(fl & (LX_MS_REMOUNT | LX_MS_BIND | LX_MS_MOVE))) tmpfs_root(hp, data);
	if (!v) lx_mnt_client_refresh();
	return v;
}

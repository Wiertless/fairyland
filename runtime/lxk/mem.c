// Memory syscalls. Executable file mappings go through lx_map_exec (signed wrapper); no anonymous PROT_EXEC.
#include "lxk.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define PG 0x4000ull
#define L_MAP_SHARED 0x01
#define L_MAP_PRIVATE 0x02
#define L_MAP_FIXED 0x10
#define L_MAP_ANON 0x20
#define L_MAP_FIXED_NOREPLACE 0x100000

// RLIMIT_AS and RLIMIT_DATA: may `more` bytes be mapped? data: private and writable
static int over_limit(uint64_t more, int data) {
	uint64_t as = lx_rlim_cur(9), d = lx_rlim_cur(2);
	if (as != ~0ull && (more > as || lx_vm_size() + more > as)) return 1;
	return data && d != ~0ull && (more > d || lx_vm_data() + more > d);
}

long sys_mem(long nr, struct lx_regs *r, int *handled) {
	*handled = 1;
	uint64_t addr = r->x[0], len = r->x[1];
	int prot = (int)r->x[2] & 7;
	switch (nr) {
	case 222: {  // mmap
		long fl = (long)r->x[3];
		int fd = (int)r->x[4];
		uint64_t off = r->x[5];
		int fixed = (fl & (L_MAP_FIXED | L_MAP_FIXED_NOREPLACE)) != 0;
		if (!(fl & 3) || !len) return -22;  // needs SHARED, PRIVATE or SHARED_VALIDATE; MAP_NORESERVE/GROWSDOWN/STACK/POPULATE etc. are accepted and ignored
		if ((fl & 3) == 3 && (fl & L_MAP_ANON || fl & ~0xfc17f933l)) return fl & L_MAP_ANON ? -22 : -95;  // SHARED_VALIDATE: of files, with no flags we do not know (MAP_SYNC)
		if (!(fl & L_MAP_ANON) && (off & (PG - 1))) return -22;
		if (fixed && (addr & (PG - 1))) return -22;
		if ((fl & L_MAP_FIXED_NOREPLACE) && !(fl & L_MAP_FIXED) && lx_vm_overlaps(addr, addr + ((len + PG - 1) & ~(PG - 1))))
			return -17;  // EEXIST
		// (a fixed mapping replaces what is there)
		if (!fixed && over_limit(len, !(fl & L_MAP_SHARED) && prot & PROT_WRITE)) return -12;
		if (!(fl & L_MAP_ANON) && lx_fd_tty(fd) == LX_DEV_DRM) {  // a dumb buffer (MAP_DUMB offset)
			uint64_t fo;
			long b = lx_drm_mmap_fd(off, &fo);
			if (b < 0) return b;
			long a = lx_vm_map(addr, len, prot & ~PROT_EXEC, 1, (int)b, (int64_t)fo, fixed, LX_VMA_SHARED, NULL);
			close((int)b);
			return a;
		}
		if (!(fl & L_MAP_ANON) && (lx_fd_tty(fd) == LX_DEV_SND + LX_SND_PLAYBACK || lx_fd_tty(fd) == LX_DEV_SND + LX_SND_CAPTURE))
			return lx_snd_mmap(lx_fd_host(fd), addr, len, prot, off, fixed);
		if (!(fl & L_MAP_ANON) && (fd = lx_fd_host(fd)) < 0) return -9;
		// JIT mode: anonymous PROT_EXEC, and anything MAP_FIXED into the window, comes from the window
		if (lx_jit_on && (fl & L_MAP_ANON) && ((prot & PROT_EXEC) || (fixed && lx_jit_owns(addr, len))))
			return lx_jit_mmap(addr, len, prot, fixed);
		// ... and private ones hinted near it, as they may become executable later (mmap RW, mprotect RX: LuaJIT)
		long jw = lx_jit_on && (fl & L_MAP_ANON) && !fixed && !(fl & L_MAP_SHARED) && lx_jit_near(addr) ? lx_jit_mmap(addr, len, prot, 0) : -1;
		if (jw >= 0) return jw;  // window full: an ordinary mapping
		if (fixed && lx_jit_owns(addr, len)) return -22;  // shortcut: no file mappings in the JIT window
		if (prot & PROT_EXEC) {
			if ((fl & L_MAP_ANON) || (prot & PROT_WRITE)) return -13;  // EACCES: no JIT in default mode
			return lx_map_exec(fd, addr, len, off, fixed);
		}
		int sh = (fl & L_MAP_SHARED) != 0;  // 3 = SHARED_VALIDATE
		int sealed = 0;  // a memfd with F_SEAL_WRITE: read-only shared mappings only
		if (sh && !(fl & L_MAP_ANON) && lx_files[(int)r->x[4]].anon) {
			int s = lx_seals(fd);
			sealed = s > 0 && s & (8 | 0x10);
			if (sealed && prot & PROT_WRITE) return -1;
		}
		if (sh && (fl & L_MAP_ANON)) {  // backed by an unlinked file, so that fork children can map the same memory
			if (len > lx_arena_hi - lx_arena_lo) return -12;
			int f = lx_proc_tmp();
			if (f < 0) return f;
			long a = ftruncate(f, (off_t)((len + PG - 1) & ~(PG - 1))) ? lx_err(errno)
			         : lx_vm_map(addr, len, prot, 1, f, 0, fixed, LX_VMA_SHARED, NULL);
			close(f);
			return a;
		}
		long a = prot == PROT_READ && !sh && !(fl & L_MAP_ANON) && !fixed && !addr && !off ? lx_map_head(fd, len, prot) : -1;
		if (a > 0) return a;
		a = lx_vm_map(addr, len, prot, sh, fl & L_MAP_ANON ? -1 : fd, (int64_t)off, fixed, sh ? LX_VMA_SHARED : LX_VMA_ANON, NULL);
		struct stat st, z;
		if (a < 0 && !(fl & L_MAP_ANON) && !fstat(fd, &st) && !S_ISREG(st.st_mode)) {
			if (S_ISCHR(st.st_mode) && !stat("/dev/zero", &z) && st.st_rdev == z.st_rdev) {
				struct lx_regs q = *r;  // Darwin does not map /dev/zero: that is anonymous memory
				q.x[3] |= L_MAP_ANON;
				return sys_mem(222, &q, handled);
			}
			if (a == -22) a = -19;  // pipes, sockets, directories: ENODEV
		}
		if (a >= 0 && sealed) lx_vm_set_nowrite((uint64_t)a);
		return a;
	}
	case 215: {
		// musl's __unmapself unmaps the running thread's stack, then exits: the svc stub still needs that stack.
		if (lx_jit_owns(addr, len)) return lx_jit_unmap(addr, len);
		struct lx_thread *t = lx_self();
		if (t != lx_main_thread && r->sp >= addr && r->sp - addr < len) { t->unmap_addr = addr; t->unmap_len = len; return 0; }
		return lx_vm_unmap(addr, len);
	}
	case 226:
		if (r->x[2] & ~0x1000007ull) return -22;  // unknown bits
		return lx_jit_owns(addr, len) ? lx_jit_protect(addr, len, prot) : lx_vm_protect(addr, len, prot);
	case 233: {  // madvise
		int adv = (int)r->x[2];
		if (addr & (PG - 1)) return -22;
		if (!((adv >= 0 && adv <= 25) || adv == 100 || adv == 101)) return -22;
		if (!len) return 0;
		if (addr + len < addr || addr + len > -PG) return -12;
		if (lx_jit_owns(addr, len)) return 0;
		if (!lx_vm_covered(addr, (addr + len + PG - 1) & ~(PG - 1))) return -12;
		if (adv == 8 || adv == 9 || adv == 18 || adv == 19) return lx_vm_advise(addr, len, adv);
		// WILLNEED, HUGEPAGE, COLD, ...: no-ops
		return adv == 4 ? lx_vm_dontneed(addr, len) : 0;
	}
	case 227: {  // msync(addr, len, flags): MS_ASYNC 1, MS_INVALIDATE 2, MS_SYNC 4
		int fl = (int)r->x[2];
		if ((addr & (PG - 1)) || (fl & ~7) || ((fl & 1) && (fl & 4))) return -22;
		if (!len) return 0;
		if (addr + len < addr || addr + len > -PG) return -12;
		if (!lx_vm_covered(addr, (addr + len + PG - 1) & ~(PG - 1))) return -12;
		// shared pages are the file's anyway; a database that wants them on disk gets that (anonymous ones: nothing to do)
		if (fl & 4) msync((void *)addr, len, MS_SYNC);
		return 0;
	}
	case 228: case 229: case 284: {  // mlock, munlock, mlock2: pages are never evicted from our side; just check the range
		if (nr == 284 && r->x[2] & ~1ull) return -22;
		if (!len) return 0;
		// shortcut: RLIMIT_MEMLOCK holds for each call, not their sum
		if (nr != 229 && !lx_capable(14 /* CAP_IPC_LOCK */) && len > lx_rlim_cur(8)) return lx_rlim_cur(8) ? -12 : -1;
		if (addr + len < addr || addr + len > -PG) return -12;
		uint64_t a = addr & ~(PG - 1);
		return lx_vm_covered(a, (addr + len + PG - 1) & ~(PG - 1)) ? 0 : -12;
	}
	case 230: return (addr & ~7ull) || !(addr & 3) ? -22 : lx_capable(14) || lx_rlim_cur(8) == ~0ull ? 0 : lx_rlim_cur(8) ? -12 : -1;  // mlockall: MCL_CURRENT 1, MCL_FUTURE 2, MCL_ONFAULT 4
	case 231: return 0;  // munlockall
	case 232: {  // mincore(addr, len, vec): one byte per 16K page
		if (addr & (PG - 1)) return -22;
		if (addr + len < addr || addr + len > -PG) return -12;
		uint64_t e = (addr + len + PG - 1) & ~(PG - 1);
		if (!lx_vm_covered(addr, e)) return -12;
		if (!len) return 0;
		uint8_t *v = (uint8_t *)r->x[2];
		if (mincore((void *)addr, e - addr, (void *)v)) return lx_err(errno);
		for (uint64_t i = 0; i < (e - addr) / PG; i++) v[i] &= 1;  // Darwin says more (referenced, anonymous...)
		return 0;
	}
	case 214:  // brk: a fixed fake break that can never grow; Linux semantics for a refused request are "return the
		   // current break", which glibc and mallocng then treat as failure and use mmap instead
		return (long)((lx_arena_lo + PG - 1) & ~(PG - 1));
	case 216:
		if (r->x[2] > len && over_limit(r->x[2] - len, 1)) return -12;
		return lx_vm_remap(addr, len, r->x[2], (int)r->x[3], r->x[4]);
	}
	*handled = 0;
	return 0;
}

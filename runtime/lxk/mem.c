// Memory syscalls. Executable file mappings go through lx_map_exec (signed wrapper); no anonymous PROT_EXEC.
#include "lxk.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>

#define PG 0x4000ull
#define L_MAP_SHARED 0x01
#define L_MAP_PRIVATE 0x02
#define L_MAP_FIXED 0x10
#define L_MAP_ANON 0x20
#define L_MAP_FIXED_NOREPLACE 0x100000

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
		if (!(fl & L_MAP_ANON) && (off & (PG - 1))) return -22;
		if (fixed && (addr & (PG - 1))) return -22;
		if ((fl & L_MAP_FIXED_NOREPLACE) && !(fl & L_MAP_FIXED) && lx_vm_overlaps(addr, addr + ((len + PG - 1) & ~(PG - 1))))
			return -17;  // EEXIST
		if (!(fl & L_MAP_ANON) && (fd = lx_fd_host(fd)) < 0) return -9;
		if (prot & PROT_EXEC) {
			if ((fl & L_MAP_ANON) || (prot & PROT_WRITE)) return -13;  // EACCES: no JIT in default mode
			return lx_map_exec(fd, addr, len, off, fixed);
		}
		int sh = (fl & L_MAP_SHARED) != 0;  // 3 = SHARED_VALIDATE
		return lx_vm_map(addr, len, prot, sh, fl & L_MAP_ANON ? -1 : fd, (int64_t)off, fixed,
		                 sh ? LX_VMA_SHARED : LX_VMA_ANON, NULL);
	}
	case 215: {
		// musl's __unmapself unmaps the running thread's stack, then exits: the svc stub still needs that stack.
		struct lx_thread *t = lx_self();
		if (t != lx_main_thread && r->sp >= addr && r->sp - addr < len) { t->unmap_addr = addr; t->unmap_len = len; return 0; }
		return lx_vm_unmap(addr, len);
	}
	case 226:
		if ((r->x[2] & ~0x7ull & ~0x1000000ull) ) return -22;  // unknown bits (PROT_GROWSDOWN/UP are not emulated)
		if ((prot & PROT_EXEC) && len && addr + len > addr && addr < lx_arena_hi) {  // only signed code may be executable
			for (uint64_t a = addr & ~(PG - 1); a < addr + len; a += PG) {
				const struct lx_vma *v = lx_vm_find(a);
				if (v && v->kind != LX_VMA_EXEC) return -13;
			}
		}
		return lx_vm_protect(addr, len, prot);
	case 233: {  // madvise
		int adv = (int)r->x[2];
		if (addr & (PG - 1)) return -22;
		if (!((adv >= 0 && adv <= 25) || adv == 100 || adv == 101)) return -22;
		if (!len) return 0;
		if (addr + len < addr || addr + len > -PG) return -12;
		uint64_t e = (addr + len + PG - 1) & ~(PG - 1);
		if (!lx_vm_covered(addr, e)) return -12;
		// DONTNEED/DONTNEED_LOCKED: anonymous private pages come back zeroed. FREE, WILLNEED, HUGEPAGE, COLD, ...: no-ops
		// (FREE may keep the contents). shortcut: DONTNEED on a private file mapping keeps its modified pages.
		if (adv == 4) return lx_vm_zero(addr, e);
		return 0;
	}
	case 227: {  // msync(addr, len, flags): MS_ASYNC 1, MS_INVALIDATE 2, MS_SYNC 4
		int fl = (int)r->x[2];
		if ((addr & (PG - 1)) || (fl & ~7) || ((fl & 1) && (fl & 4))) return -22;
		if (!len) return 0;
		if (addr + len < addr || addr + len > -PG) return -12;
		return lx_vm_covered(addr, (addr + len + PG - 1) & ~(PG - 1)) ? 0 : -12;
	}
	case 228: case 229: case 284: {  // mlock, munlock, mlock2: pages are never evicted from our side; just check the range
		if (nr == 284 && r->x[2] & ~1ull) return -22;
		if (!len) return 0;
		if (addr + len < addr || addr + len > -PG) return -12;
		uint64_t a = addr & ~(PG - 1);
		return lx_vm_covered(a, (addr + len + PG - 1) & ~(PG - 1)) ? 0 : -12;
	}
	case 230: return (addr & ~7ull) || !(addr & 3) ? -22 : 0;  // mlockall: MCL_CURRENT 1, MCL_FUTURE 2, MCL_ONFAULT 4
	case 231: return 0;  // munlockall
	case 232: {  // mincore(addr, len, vec): one byte per 16K page
		if (addr & (PG - 1)) return -22;
		if (addr + len < addr || addr + len > -PG) return -12;
		uint64_t e = (addr + len + PG - 1) & ~(PG - 1);
		if (!lx_vm_covered(addr, e)) return -12;
		memset((void *)r->x[2], 1, (e - addr) / PG);  // shortcut: reports everything resident
		return 0;
	}
	case 279: {  // memfd_create(name, flags): MFD_CLOEXEC 1, MFD_ALLOW_SEALING 2
		if (r->x[1] & ~3ull) return -22;
		char tmp[1200];
		snprintf(tmp, sizeof tmp, "%s/.memfd.%d.%ld", lxk_cfg->cache, getpid(), (long)pthread_mach_thread_np(pthread_self()));
		int fd = open(tmp, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
		if (fd < 0) return lx_err(errno);
		unlink(tmp);
		return lx_fd_install(fd, 0, -1, (int)(r->x[1] & 1), 0);
	}
	case 214:  // brk: a fixed fake break that can never grow; Linux semantics for a refused request are "return the
		   // current break", which glibc and mallocng then treat as failure and use mmap instead
		return (long)((lx_arena_lo + PG - 1) & ~(PG - 1));
	case 216: return lx_vm_remap(addr, len, r->x[2], (int)r->x[3], r->x[4]);
	}
	*handled = 0;
	return 0;
}

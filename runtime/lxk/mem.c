// Memory syscalls. Executable file mappings go through lx_map_exec (signed wrapper); no anonymous PROT_EXEC.
#include "lxk.h"
#include <errno.h>
#include <sys/mman.h>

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
		if (!(fl & L_MAP_ANON) && (fd = lx_fd_host(fd)) < 0) return -9;
		if (prot & PROT_EXEC) {
			if ((fl & L_MAP_ANON) || (prot & PROT_WRITE)) return -13;  // EACCES: no JIT in default mode
			return lx_map_exec(fd, addr, len, off, fixed);
		}
		int f = (fl & L_MAP_SHARED ? MAP_SHARED : MAP_PRIVATE) | (fl & L_MAP_ANON ? MAP_ANON : 0) | (fixed ? MAP_FIXED : 0);
		// shortcut: MAP_FIXED_NOREPLACE treated as MAP_FIXED (only used by ldso into its own reservation)
		void *p = mmap((void *)addr, len, prot, f, fl & L_MAP_ANON ? -1 : fd, (off_t)off);
		return p == MAP_FAILED ? lx_err(errno) : (long)p;
	}
	case 215: {
		// musl's __unmapself unmaps the running thread's stack, then exits: the svc stub still needs that stack.
		struct lx_thread *t = lx_self();
		if (t != lx_main_thread && r->sp >= addr && r->sp - addr < len) { t->unmap_addr = addr; t->unmap_len = len; return 0; }
		return munmap((void *)addr, len) ? lx_err(errno) : 0;
	}
	case 226: return mprotect((void *)addr, len, prot) ? lx_err(errno) : 0;
	case 233: return 0;    // madvise: advisory
	case 214: return -12;  // brk: ENOMEM, musl falls back to mmap
	case 216: return -12;  // mremap: ENOMEM, callers fall back to copy
	}
	*handled = 0;
	return 0;
}

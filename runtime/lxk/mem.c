// Memory syscalls. Executable file mappings go through lx_map_exec (signed wrapper); no anonymous PROT_EXEC.
#include "lxk.h"
#include <errno.h>
#include <sys/mman.h>
#include <unistd.h>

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
		if (!(fl & L_MAP_ANON) && lx_fd_tty(fd) == LX_DEV_DRM) {  // a dumb buffer (MAP_DUMB offset)
			uint64_t fo;
			long b = lx_drm_mmap_fd(off, &fo);
			if (b < 0) return b;
			long a = lx_vm_map(addr, len, prot & ~PROT_EXEC, 1, (int)b, (int64_t)fo, fixed, LX_VMA_SHARED, NULL);
			close((int)b);
			return a;
		}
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
		// shortcut: MAP_FIXED_NOREPLACE treated as MAP_FIXED (only used by ldso into its own reservation)
		int sh = (fl & L_MAP_SHARED) != 0;
		return lx_vm_map(addr, len, prot, sh, fl & L_MAP_ANON ? -1 : fd, (int64_t)off, fixed,
		                 sh ? LX_VMA_SHARED : LX_VMA_ANON, NULL);
	}
	case 215: {
		// musl's __unmapself unmaps the running thread's stack, then exits: the svc stub still needs that stack.
		if (lx_jit_owns(addr, len)) return lx_jit_unmap(addr, len);
		struct lx_thread *t = lx_self();
		if (t != lx_main_thread && r->sp >= addr && r->sp - addr < len) { t->unmap_addr = addr; t->unmap_len = len; return 0; }
		return lx_vm_unmap(addr, len);
	}
	case 226: return lx_jit_owns(addr, len) ? lx_jit_protect(addr, len, prot) : lx_vm_protect(addr, len, prot);
	case 233:  // madvise: advisory, except MADV_DONTNEED (4), which zeroes private anonymous memory on Linux
		return r->x[2] == 4 && !lx_jit_owns(addr, len) ? lx_vm_dontneed(addr, len) : 0;
	case 214: return -12;  // brk: ENOMEM, musl falls back to mmap
	case 216:  // mremap: ENOMEM (callers fall back to copy). As Linux, EFAULT for a range that isn't mapped: node
		// probes downward with mremap until EFAULT, and an ENOMEM-only answer had it walk the whole address space
		if (addr & 16383) return -22;
		if (!len || !lx_vm_find(addr) || !lx_vm_find(addr + len - 1)) return -14;
		return -12;
	}
	*handled = 0;
	return 0;
}

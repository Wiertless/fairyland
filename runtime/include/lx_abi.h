// Contract between lxconv-generated stubs and the runtime (lxk on iOS, the passthrough harness on Linux).
// Stubs are signed and immutable: changing anything here requires reconverting every binary.
#ifndef LX_ABI_H
#define LX_ABI_H

#define LX_ABI_VERSION 2

// struct lx_thread field offsets (bytes). One lx_thread per guest thread.
#define LX_THREAD_X18 0       // virtual x18
#define LX_THREAD_TP 8        // virtual TPIDR_EL0 (guest thread pointer)
#define LX_THREAD_SYSCALL 16  // runtime syscall entry; called by svc stubs (see below)
#define LX_THREAD_SIZE 64

// How a stub finds the current lx_thread (into scratch register T):
//   LX_TARGET_LINUX: mrs xT, tpidr_el0                    (the harness owns the real TPIDR_EL0)
//   LX_TARGET_IOS:   mrs xT, tpidrro_el0; ldr xT, [xT, #LX_IOS_TSD_SLOT*8]
#define LX_TARGET_LINUX 0
#define LX_TARGET_IOS 1
// Fixed pthread key / TSD slot. The runtime claims it in a constructor by creating keys until this one comes up
// and deleting the rest. "First key created" was not stable: 262 in S3c, 264 once ANGLE was linked (S4).
#define LX_IOS_TSD_SLOT 300

// Bytes below the guest sp where stubs keep their scratch saves. Linux never writes below a thread's sp on a
// syscall, and code relies on it: Go's runtime·clone stores m/g/fn at -8..-32 of the child's new stack, the child
// does `svc gettid` and reloads them. So stubs save at sp - LX_STUB_SP and leave sp-112..sp-1 alone; neither the
// stubs nor the runtime entry touch anything else on the guest stack. [lxconv format v6, LX_ABI_VERSION 2]
#define LX_STUB_SP 128

// svc stub:  stp x16, x30, [sp, #-LX_STUB_SP]!; <locate x16>; ldr x30, [x16, #LX_THREAD_SYSCALL]; blr x30;
//            ldp x16, x30, [sp], #LX_STUB_SP; b <site+4>
// The runtime entry is called with x16 = lx_thread*, x30 = address of the stub's ldp, guest x0-x8 intact,
// guest x16/x30 at [sp]/[sp+8], guest sp = sp+LX_STUB_SP. It returns x0 and preserves everything else.
// lxk restarts a syscall (SA_RESTART) by resuming at the stub's stp, 20 bytes before that ldp, with the guest's
// registers from before the call (signal.c restart_pc): keep the target-ios stub five instructions up to the ldp.
// Where lxconv knows the guest's sp is k = sp % 16 != 0 (Darwin faults sp-based accesses then), the stub (any
// stub) opens with `sub sp, sp, #k` and has `add sp, sp, #k` right after its pop: the entry then sees guest sp - k
// as "guest sp", and resuming at the ldp with sp = that - LX_STUB_SP stays correct. [lxconv format v3]

// Host calls from guest GL/EGL thunk libraries (gfx/thunk, M6). lx_thread at LX_THREAD_GL holds this process's
// table of host function pointers (void *[LX_GL_SLOTS], lxk gl.c). A thunk loads slot idx and calls it directly
// with the guest's own registers and stack (no svc, no register save): slot LX_GL_RESOLVE is
// `void *resolve(unsigned idx, const char *name)`, which fills an empty slot (host eglGetProcAddress) and returns it;
// a name the host lacks resolves to the function in slot LX_GL_MISSING (returns 0).
// EGL entry points use indices LX_GL_EGL_BASE.., GL ones LX_GL_GL_BASE.. (gfx/thunkgen/thunkgen.py); lxk's own
// host functions for the thunks (names "lx*", gl.c) LX_GL_LXK_BASE...
#define LX_THREAD_GL 48
#define LX_GL_RESOLVE 0
#define LX_GL_MISSING 1
#define LX_GL_EGL_BASE 2
#define LX_GL_GL_BASE 1024
#define LX_GL_SLOTS 8192
#define LX_GL_LXK_BASE (LX_GL_SLOTS - 16)
#define LX_GL_LXK_DMABUF_TEXTURE (LX_GL_LXK_BASE + 0)  // gl.c lx_mtl_dmabuf_texture
#define LX_GL_LXK_RELEASE (LX_GL_LXK_BASE + 1)         // gl.c lx_mtl_release
#define LX_GL_LXK_REQUEST_EXT (LX_GL_LXK_BASE + 2)     // ANGLE's glRequestExtensionANGLE (not in gl.xml)

// Rebased non-PIE executables [lxconv format v4]: lxconv turns an ET_EXEC into an ET_DYN linked at 0 (iOS keeps
// the low 4 GiB unmapped, S10). The absolute pointers in its data are listed in a PT_LX_RELR segment, encoded like
// SHT_RELR (even word: address of a pointer; odd word: bitmap, bit i = a pointer at the next address + (i-1)*8,
// then that address advances by 63*8). The loader of the main program adds the load base to each listed word
// before it protects the segments. They all lie in non-executable PT_LOADs; ld.so knows nothing about them.
#define PT_LX_RELR 0x6c780001

#endif

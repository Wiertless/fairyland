// Contract between lxconv-generated stubs and the runtime (lxk on iOS, the passthrough harness on Linux).
// Stubs are signed and immutable: changing anything here requires reconverting every binary.
#ifndef LX_ABI_H
#define LX_ABI_H

#define LX_ABI_VERSION 1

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

// svc stub:  stp x16, x30, [sp, #-16]!; <locate x16>; ldr x30, [x16, #LX_THREAD_SYSCALL]; blr x30;
//            ldp x16, x30, [sp], #16; b <site+4>
// The runtime entry is called with x16 = lx_thread*, x30 = address of the stub's ldp, guest x0-x8 intact,
// guest x16/x30 at [sp]/[sp+8], guest sp = sp+16. It returns x0 and preserves everything else.
// Where lxconv knows the guest's sp is k = sp % 16 != 0 (Darwin faults sp-based accesses then), the stub (any
// stub) opens with `sub sp, sp, #k` and has `add sp, sp, #k` right after its pop: the entry then sees guest sp - k
// as "guest sp", and resuming at the ldp with sp = that - 16 stays correct. [lxconv format v3]

#endif

// A small AArch64 interpreter for JIT mode (docs/JIT.md §3.7): after a guest store into the JIT window faults, lxk
// runs the guest's next instructions here, so a run of stores (a JIT emitting code, memcpy into code memory) costs
// one fault instead of one per store. Integer subset only; anything else stops it before the instruction, with
// the state at an instruction boundary, and the guest goes on natively from there.
// Portable C (no Darwin types): tools/lxconv/test/run.sh checks it against the CPU under qemu / native arm64.
#ifndef LX_JITEMU_H
#define LX_JITEMU_H
#include <stddef.h>
#include <stdint.h>

struct emu_cpu {
	uint64_t x[31], sp, pc;
	uint32_t nzcv;          // N Z C V in bits 3..0
	unsigned char (*v)[16]; // the 32 SIMD registers, little endian (in place: the ucontext's __ns.__v)
};

// Memory access for the interpreter. Each returns 1 when done, 0 when the access must not be made here (the
// instruction is then left to the guest: it faults or runs natively).
struct emu_mem {
	int (*fetch)(void *ctx, uint64_t pc, uint32_t *w);
	int (*load)(void *ctx, uint64_t a, void *dst, size_t n);
	int (*store)(void *ctx, uint64_t a, const void *src, size_t n);
	void *ctx;
};

enum { EMU_STOP = 0, EMU_OK = 1, EMU_STORE = 2 };  // emu_step result: EMU_STORE = executed, and it was a store

// Executes instruction w at c->pc. EMU_STOP: not executed, *c unchanged.
int emu_step(struct emu_cpu *c, const struct emu_mem *m, uint32_t w);
#endif

// lxconv: rewrite an aarch64 Linux ELF so it can run without a Linux kernel and without x18/TPIDR_EL0
// (see docs/ARCHITECTURE.md §2-3 and runtime/include/lx_abi.h). Library API; the CLI is main.c.
#ifndef LXCONV_H
#define LXCONV_H
#include <stddef.h>
#include <stdint.h>

struct lxconv_opts {
	int target;               // LX_TARGET_LINUX or LX_TARGET_IOS (lx_abi.h)
	int allow_unsupported;    // leave unsupported x18 sites as they are instead of failing
	int verbose;              // log the x18 decision per function
	void (*log)(void *ctx, const char *msg);  // optional diagnostics
	void *log_ctx;
};

struct lxconv_stats {
	size_t scanned_insns;
	size_t svc, mrs_tp, msr_tp, x18, x18_branch, x18_pcrel;
	size_t x18_renamed, x18_rename_funcs;  // x18 operands rewritten to a free register (in that many functions)
	size_t x18_spilled;                    // of those, in webs whose register is spilled around them
	size_t unsupported;
	size_t islands;  // far branches routed through nop padding
	uint64_t stub_vaddr, stub_size;
	uint64_t rebase_from;  // ET_EXEC rebased to an ET_DYN at 0: its original base (0: not rebased)
	size_t rebase_ptrs;    // absolute pointers listed for the loader (PT_LX_RELR)
};

// Converts `in` (n bytes). On success returns 0 and a malloc'd buffer in *out (caller frees).
// On failure returns -1; the reason went to opts->log.
int lxconv_convert(const uint8_t *in, size_t n, const struct lxconv_opts *opts, uint8_t **out, size_t *outn,
                   struct lxconv_stats *stats);

// Bumped whenever converter output changes for the same input (stub shapes, layout). Part of the cache key.
#define LXCONV_VERSION 9  // 9: mov sp, x18 converts (files marked failed are tried again)
// 8: lxk's on-device conversion marked x18-rename-only files "ok" unconverted; recheck them

// Cache key for a conversion: hex SHA-256 over the input, LXCONV_VERSION, LX_ABI_VERSION and the options that
// change output. Converted (and wrapped) images are cached under it; a new key = reconvert.
void lxconv_cache_key(const uint8_t *in, size_t n, const struct lxconv_opts *opts, char out[65]);

// JIT mode (docs/JIT.md §3.2): stubs for guest code generated at run time live in a pool the runtime owns.
struct lxconv_stubkey { uint64_t site; uint32_t word, at; };
struct lxconv_stubpool {
	uint32_t *rw;                 // writable view of the pool
	uint64_t va;                  // where the pool executes; every patched site must be within ±128 MiB of all of it
	size_t cap, used;             // pool size and words used
	int target;                   // LX_TARGET_* (stub shapes as in lxconv_convert)
	struct lxconv_stubkey *keys;  // nkeys zeroed slots (a power of 2), caller-allocated: stubs by (site, word)
	size_t nkeys, nfilled;
};
// Patches svc #0 and mrs/msr tpidr_el0 (exact encodings) in the n words at va, reading and writing them through rw
// (an alias of va), into `b stub`; stubs go to pool. A site seen before with the same word gets its old stub back.
// x18 is not rewritten (data in JIT code makes operand matches unsafe). Allocates nothing (safe in a fault handler).
// Returns sites patched, -1 if the pool is full or out of branch range (sites before that one are patched).
int lxconv_patch_jit(uint32_t *rw, uint64_t va, size_t n, struct lxconv_stubpool *pool);

#endif

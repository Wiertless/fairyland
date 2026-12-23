// lxconv core: find svc / x18 / tpidr_el0 sites, replace each with `b stub`, append the stubs (and a moved
// program header table) as a new R+X PT_LOAD. Output is deterministic.
#include "lxconv.h"
#include "macho.h"
#include "../../runtime/include/lx_abi.h"
#include <capstone/capstone.h>
#include <ctype.h>
#include <elf.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PAGE16K 0x4000ull
#ifndef R_AARCH64_IRELATIVE  // musl's elf.h lacks it
#define R_AARCH64_IRELATIVE 1032
#endif
#define B_RANGE (128ull << 20)

static uint64_t align_up(uint64_t v, uint64_t a) { return (v + a - 1) & ~(a - 1); }

struct range { uint64_t off, end, vaddr; };
struct drange { uint64_t lo, hi; };
struct rgn {  // function region
	uint64_t lo, hi;
	int8_t *rr;                     // rr[i] = register holding x18 at word i, or -1 (stub)
	uint8_t *act;                   // spill actions per word (A_*), stubs already emitted
	int8_t *spm;                    // sp % 16 before word i, -1 unknown (see sp_mis); NULL: unknown everywhere
	int8_t done, live_lo, called, cstate, spdone, guess;
	uint32_t clob;                  // registers callers may see clobbered (cstate 2 = known)
};
struct edge { uint64_t to, from; };

struct ctx {
	const struct lxconv_opts *o;
	struct lxconv_stats *st;
	csh cs;
	csh csn;            // no detail: faster, for the x18 analysis
	uint32_t *stub;     // stub words
	size_t nstub, capstub;
	uint64_t stub_base; // vaddr of stub[0]
	int failed;
	int spfix;          // sp % 16 at the stub being emitted (0: aligned or unknown); pushes realign by it
	struct fix { uint64_t from, to; } *fix;  // branches out of ±128 MiB, resolved through islands
	size_t nfix, capfix;
	// x18 renaming (see decide)
	const uint8_t *in;
	uint8_t *out;                      // output image (same offsets as in)
	const struct range *xr; size_t nxr;
	const struct drange *dr; size_t ndr;
	struct rgn *rg; size_t nrg;
	uint64_t *starts; size_t nstarts;  // function starts, sorted
	struct edge *xe; size_t nxe;       // direct branches into a region from outside it (not to a start), sorted by to
	struct rgn *sg; size_t nsg, capsg; // guessed functions outside every region (sp alignment only, see guess_rgn)
	uint64_t mis_lo, mis_hi, mis_last; // words [mis_lo, mis_hi) scanned for sp-misaligning ops, last one found
};

static void add_fix(struct ctx *c, uint64_t from, uint64_t to) {
	if (c->nfix == c->capfix) { c->capfix = c->capfix ? 2 * c->capfix : 256; c->fix = realloc(c->fix, c->capfix * sizeof *c->fix); }
	c->fix[c->nfix++] = (struct fix){from, to};
}

static void logf_(struct ctx *c, const char *fmt, ...) {
	if (!c->o->log) return;
	char buf[512];
	va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
	c->o->log(c->o->log_ctx, buf);
}

// ---- AArch64 encoders -------------------------------------------------------------------------------------

static uint64_t pc_of(struct ctx *c) { return c->stub_base + 4 * c->nstub; }
static void emit(struct ctx *c, uint32_t w) {
	if (c->nstub == c->capstub) {
		c->capstub = c->capstub ? 2 * c->capstub : 1024;
		c->stub = realloc(c->stub, c->capstub * 4);
	}
	c->stub[c->nstub++] = w;
}
static int b_ok(uint64_t from, uint64_t to) {
	int64_t d = (int64_t)(to - from);
	return d >= -(int64_t)B_RANGE && d < (int64_t)B_RANGE;
}
static uint32_t enc_b(uint64_t from, uint64_t to) { return 0x14000000u | ((uint32_t)((int64_t)(to - from) >> 2) & 0x3ffffffu); }
static void e_b(struct ctx *c, uint64_t to) {
	if (!b_ok(pc_of(c), to)) { add_fix(c, pc_of(c), to); emit(c, 0); return; }
	emit(c, enc_b(pc_of(c), to));
}
static void e_adrp(struct ctx *c, int rd, uint64_t target) {
	int64_t imm = (int64_t)((target & ~0xfffull) - (pc_of(c) & ~0xfffull)) >> 12;
	emit(c, 0x90000000u | (uint32_t)(imm & 3) << 29 | (uint32_t)((imm >> 2) & 0x7ffff) << 5 | (uint32_t)rd);
}
static void e_add_imm(struct ctx *c, int rd, int rn, uint32_t imm12) { emit(c, 0x91000000u | imm12 << 10 | (uint32_t)rn << 5 | (uint32_t)rd); }
static void e_ldr_x(struct ctx *c, int rt, int rn, uint32_t off) { emit(c, 0xF9400000u | (off / 8) << 10 | (uint32_t)rn << 5 | (uint32_t)rt); }
static void e_str_x(struct ctx *c, int rt, int rn, uint32_t off) { emit(c, 0xF9000000u | (off / 8) << 10 | (uint32_t)rn << 5 | (uint32_t)rt); }
// sp-based pushes need sp % 16 == 0 on Darwin (SIGBUS otherwise): with c->spfix set, a push first drops sp to
// the 16-byte boundary below and the matching pop puts it back.
static void e_sub_sp(struct ctx *c, int64_t d) {  // sp += d, |d| < 4096
	if (d) emit(c, (d < 0 ? 0xD10003FFu : 0x910003FFu) | (uint32_t)(d < 0 ? -d : d) << 10);
}
static void e_push2(struct ctx *c, int a, int b) { e_sub_sp(c, -c->spfix); emit(c, 0xA9800000u | ((uint32_t)(-LX_STUB_SP / 8) & 0x7f) << 15 | (uint32_t)b << 10 | 31u << 5 | (uint32_t)a); } // stp a,b,[sp,#-LX_STUB_SP]!
static void e_pop2(struct ctx *c, int a, int b) { emit(c, 0xA8C00000u | (LX_STUB_SP / 8u) << 15 | (uint32_t)b << 10 | 31u << 5 | (uint32_t)a); e_sub_sp(c, c->spfix); }  // ldp a,b,[sp],#LX_STUB_SP
static void e_push1(struct ctx *c, int a) { e_sub_sp(c, -c->spfix); emit(c, 0xF8000C00u | ((uint32_t)-LX_STUB_SP & 0x1ff) << 12 | 31u << 5 | (uint32_t)a); }  // str a,[sp,#-LX_STUB_SP]!
static void e_pop1(struct ctx *c, int a) { emit(c, 0xF8400400u | (uint32_t)LX_STUB_SP << 12 | 31u << 5 | (uint32_t)a); e_sub_sp(c, c->spfix); }   // ldr a,[sp],#LX_STUB_SP
static void e_br(struct ctx *c, int rn) { emit(c, 0xD61F0000u | (uint32_t)rn << 5); }
static void e_blr(struct ctx *c, int rn) { emit(c, 0xD63F0000u | (uint32_t)rn << 5); }

static void e_locate(struct ctx *c, int t) {
	if (c->o->target == LX_TARGET_IOS) {
		emit(c, 0xD53BD060u | (uint32_t)t);              // mrs xT, tpidrro_el0
		e_ldr_x(c, t, t, LX_IOS_TSD_SLOT * 8);
	} else {
		emit(c, 0xD53BD040u | (uint32_t)t);              // mrs xT, tpidr_el0
	}
}

// ---- stubs ------------------------------------------------------------------------------------------------

static void stub_svc(struct ctx *c, uint64_t ret) {
	e_push2(c, 16, 30);
	e_locate(c, 16);
	e_ldr_x(c, 30, 16, LX_THREAD_SYSCALL);
	e_blr(c, 30);
	e_pop2(c, 16, 30);
	e_b(c, ret);
}

static void stub_mrs_tp(struct ctx *c, int d, uint64_t ret) {
	if (d == 31) { e_b(c, ret); return; }
	if (d == 18) {
		e_push2(c, 16, 17); e_locate(c, 16);
		e_ldr_x(c, 17, 16, LX_THREAD_TP); e_str_x(c, 17, 16, LX_THREAD_X18);
		e_pop2(c, 16, 17); e_b(c, ret); return;
	}
	int s = d == 16 ? 17 : 16;
	e_push1(c, s); e_locate(c, s); e_ldr_x(c, d, s, LX_THREAD_TP); e_pop1(c, s); e_b(c, ret);
}

static void stub_msr_tp(struct ctx *c, int s, uint64_t ret) {
	if (s == 18) {
		e_push2(c, 16, 17); e_locate(c, 16);
		e_ldr_x(c, 17, 16, LX_THREAD_X18); e_str_x(c, 17, 16, LX_THREAD_TP);
		e_pop2(c, 16, 17); e_b(c, ret); return;
	}
	int t = s == 16 ? 17 : 16;
	e_push1(c, t); e_locate(c, t); e_str_x(c, s, t, LX_THREAD_TP); e_pop1(c, t); e_b(c, ret);
}

// Whole-token search for a register name like "x18" in Capstone text.
static int has_tok(const char *s, const char *tok) {
	size_t n = strlen(tok);
	for (const char *p = s; (p = strstr(p, tok)); p += n) {
		int before = p == s || !isalnum((unsigned char)p[-1]);
		int after = !isalnum((unsigned char)p[n]);
		if (before && after) return 1;
	}
	return 0;
}
static int count_tok(const char *s, const char *tok) {
	int k = 0; size_t n = strlen(tok);
	for (const char *p = s; (p = strstr(p, tok)); p += n)
		if ((p == s || !isalnum((unsigned char)p[-1])) && !isalnum((unsigned char)p[n])) k++;
	return k;
}
static int uses_reg(const char *ops, int r) {
	char x[8], w[8];
	snprintf(x, sizeof x, "x%d", r); snprintf(w, sizeof w, "w%d", r);
	return has_tok(ops, x) || has_tok(ops, w);
}
// Replace whole tokens x18/w18 with x<r>/w<r>.
static void subst18(const char *in, int r, char *out, size_t cap) {
	size_t o = 0;
	for (const char *p = in; *p && o + 4 < cap;) {
		if ((p[0] == 'x' || p[0] == 'w') && p[1] == '1' && p[2] == '8' && !isalnum((unsigned char)p[3]) &&
		    (p == in || !isalnum((unsigned char)p[-1]))) {
			o += (size_t)snprintf(out + o, cap - o, "%c%d", p[0], r);
			p += 3;
		} else {
			out[o++] = *p++;
		}
	}
	out[o] = 0;
}

// Find the subset of 5-bit register fields (bits 0,5,10,16) whose value 18 is a reference to x18/w18: setting
// exactly those fields to `probe` must print the same as textually renaming x18->probe. Returns a bitmask of
// fields (1<<i), or -1.
static const int FIELD_SHIFT[4] = {0, 5, 10, 16};
static int x18_fields(struct ctx *c, uint32_t w, uint64_t pc, const cs_insn *orig, int probe) {
	char want[256];
	subst18(orig->op_str, probe, want, sizeof want);
	int cand = 0;
	for (int i = 0; i < 4; i++) if (((w >> FIELD_SHIFT[i]) & 31) == 18) cand |= 1 << i;
	for (int m = cand; m; m = (m - 1) & cand) {
		uint32_t w2 = w;
		for (int i = 0; i < 4; i++) if (m & (1 << i)) w2 = (w2 & ~(31u << FIELD_SHIFT[i])) | (uint32_t)probe << FIELD_SHIFT[i];
		cs_insn *in2; size_t k = cs_disasm(c->cs, (const uint8_t *)&w2, 4, pc, 1, &in2);
		int ok = k == 1 && !strcmp(in2->mnemonic, orig->mnemonic) && !strcmp(in2->op_str, want);
		if (k) cs_free(in2, k);
		if (ok) return m;
	}
	return -1;
}
static uint32_t set_fields(uint32_t w, int mask, int r) {
	for (int i = 0; i < 4; i++) if (mask & (1 << i)) w = (w & ~(31u << FIELD_SHIFT[i])) | (uint32_t)r << FIELD_SHIFT[i];
	return w;
}

static int imm_operand(const cs_insn *in, int idx, uint64_t *v) {
	const cs_arm64 *a = &in->detail->arm64;
	if (idx >= a->op_count || a->operands[idx].type != ARM64_OP_IMM) return 0;
	*v = (uint64_t)a->operands[idx].imm;
	return 1;
}

// Pre/post-index immediate of a load/store (base not checked): 1 pre, 2 post, 0 not one of these forms.
static int wb_imm(uint32_t w, int64_t *imm) {
	if ((w & 0x3A000000u) == 0x28000000u && ((w >> 23) & 1)) {       // ldp/stp (imm7, scaled), pre (3) / post (1)
		int sh = (w >> 26) & 1 ? 2 + (int)(w >> 30) : 2 + (int)((w >> 31) & 1);  // simd: 4/8/16; int: 4/8
		*imm = ((int64_t)((w >> 15) & 0x7f) << 57 >> 57) * ((int64_t)1 << sh);
		return ((w >> 24) & 1) ? 1 : 2;
	}
	if ((w & 0x3B200000u) == 0x38000000u && ((w >> 10) & 1)) {      // ldr/str imm9 pre (bit 11) / post
		*imm = (int64_t)((w >> 12) & 0x1ff) << 55 >> 55;
		return ((w >> 11) & 1) ? 1 : 2;
	}
	return 0;
}

// Returns 1 if handled, 0 if unsupported.
static int stub_x18(struct ctx *c, uint32_t w, uint64_t site, const cs_insn *in) {
	uint64_t ret = site + 4, tgt;
	const char *mn = in->mnemonic;
	int sf = (w >> 31) & 1;
	if (!strcmp(mn, "br") || !strcmp(mn, "blr") || !strcmp(mn, "ret")) {
		// Clobbers x16 (IP0; AAPCS64 lets veneers clobber it on any branch).
		e_push1(c, 17); e_locate(c, 17); e_ldr_x(c, 16, 17, LX_THREAD_X18); e_pop1(c, 17);
		if (!strcmp(mn, "blr")) { e_adrp(c, 30, ret); e_add_imm(c, 30, 30, (uint32_t)(ret & 0xfff)); }
		e_br(c, 16);
		c->st->x18_branch++;
		return 1;
	}
	if (!strcmp(mn, "cbz") || !strcmp(mn, "cbnz") || !strcmp(mn, "tbz") || !strcmp(mn, "tbnz")) {
		int tb = mn[0] == 't';
		if (!imm_operand(in, tb ? 2 : 1, &tgt)) return 0;
		e_push2(c, 16, 17); e_locate(c, 16); e_ldr_x(c, 17, 16, LX_THREAD_X18);
		// Same condition, short local target: [cond 17 -> +3 insns]; pop; b ret; pop; b tgt
		uint32_t cw = tb ? (w & 0xFFF80000u) | (3u << 5) | 17u    // keep b5/op/b40, imm14 = 3
		                 : (w & 0xFF000000u) | (3u << 5) | 17u;   // keep sf/op, imm19 = 3
		emit(c, cw);
		e_pop2(c, 16, 17); e_b(c, ret);
		e_pop2(c, 16, 17); e_b(c, tgt);
		c->st->x18_branch++;
		(void)sf;
		return 1;
	}
	if (!strcmp(mn, "adr") || !strcmp(mn, "adrp")) {
		if (!imm_operand(in, 1, &tgt)) return 0;
		e_push2(c, 16, 17); e_locate(c, 16);
		e_adrp(c, 17, tgt);
		if (mn[3] != 'p') e_add_imm(c, 17, 17, (uint32_t)(tgt & 0xfff));
		e_str_x(c, 17, 16, LX_THREAD_X18);
		e_pop2(c, 16, 17); e_b(c, ret);
		c->st->x18_pcrel++;
		return 1;
	}
	if ((w & 0x3B000000u) == 0x18000000u) {  // load register (literal), integer: ldr w/x, ldrsw, prfm
		if (!imm_operand(in, 1, &tgt)) return 0;
		uint32_t opc = w >> 30;  // 0: ldr w, 1: ldr x, 2: ldrsw, 3: prfm
		if (opc == 3 || (w & (1u << 26))) return 0;
		e_push2(c, 16, 17); e_locate(c, 16);
		e_adrp(c, 17, tgt); e_add_imm(c, 17, 17, (uint32_t)(tgt & 0xfff));
		emit(c, (opc == 0 ? 0xB9400000u : opc == 1 ? 0xF9400000u : 0xB9800000u) | 17u << 5 | 17u);  // ldr w17|x17|ldrsw x17, [x17]
		e_str_x(c, 17, 16, LX_THREAD_X18);
		e_pop2(c, 16, 17); e_b(c, ret);
		c->st->x18_pcrel++;
		return 1;
	}
	// Any other PC-relative or branch form is unsupported.
	for (int i = 0; i < in->detail->groups_count; i++) {
		int g = in->detail->groups[i];
		if (g == CS_GRP_JUMP || g == CS_GRP_CALL || g == CS_GRP_RET || g == CS_GRP_BRANCH_RELATIVE) return 0;
	}
	// add sp, x18, #imm (`mov sp, x18`: a variable-size stack allocation): the stack the scratch registers were saved
	// on is not the one we leave with, so reach them through x17.
	// shortcut: allocations under 128 bytes leave the save area below the new sp for the last two instructions; a
	// signal right there would overwrite the guest's x16/x17.
	if ((w & 0xFF8003FFu) == (0x9100001Fu | 18u << 5)) {
		e_push2(c, 16, 17); e_locate(c, 16); e_ldr_x(c, 16, 16, LX_THREAD_X18);
		emit(c, (w & 0xFFFFFC00u) | 16u << 5 | 16u);  // add x16, x16, #imm{, lsl #12}
		emit(c, 0x910003F1u);                          // mov x17, sp
		emit(c, 0x9100021Fu);                          // mov sp, x16
		emit(c, 0xA9400000u | 17u << 10 | 17u << 5 | 16u);  // ldp x16, x17, [x17]
		e_b(c, ret);
		c->st->x18++;
		return 1;
	}
	// Generic: run I with x18 renamed to U, x18's value loaded from / stored back to lx_thread. If the base
	// register (Rn, bits 5-9) is sp, it becomes V = the guest's sp (we pushed XF bytes: T/U/V saved below the
	// guest's red zone, lx_abi.h LX_STUB_SP); a pre/post-index writeback to sp becomes a separate sp adjust
	// outside the push/pop (pre-index before it, so its store can't hit our save area).
	enum { XF = LX_STUB_SP + 16 };
	static const int cand[] = {16, 17, 15, 14, 13, 12, 11, 10, 9};
	int sc[3], ns = 0;
	for (size_t i = 0; i < sizeof cand / sizeof *cand && ns < 3; i++)
		if (!uses_reg(in->op_str, cand[i])) sc[ns++] = cand[i];
	if (ns < 3) return 0;
	int t = sc[0], u = sc[1], v = sc[2];
	int spbase = has_tok(in->op_str, "sp") || has_tok(in->op_str, "wsp");
	int bsh = (w & 0xFFA0F800u) == 0x04205000u ? 16 : 5;  // SVE addvl/addpl keep Rn at bits 16-20
	int64_t pre = 0, post = 0;
	uint32_t w2 = w;
	const cs_insn *probe = in;
	cs_insn *in2 = NULL;
	if (spbase) {
		// sp must be the base (Rn) and appear nowhere else (Rd=31 of add/sub imm would print as a second "sp";
		// Rt=31 of a load/store is xzr and is fine)
		if (((w >> bsh) & 31) != 31 || count_tok(in->op_str, "sp") + count_tok(in->op_str, "wsp") != 1) return 0;
		int64_t imm; int wk;
		if (!in->detail->arm64.writeback) {
		} else if ((wk = wb_imm(w, &imm)) == 1) pre = imm;
		else if (wk == 2) post = imm;
		else return 0;
		if (pre > 4000 || pre < -(4095 - XF - 15) || post > 4095 || post < -4095) return 0;  // XF + fix - pre fits add imm12
		w2 = (w & ~(31u << bsh)) | (uint32_t)v << bsh;
		size_t k = cs_disasm(c->cs, (const uint8_t *)&w2, 4, site, 1, &in2);
		if (k != 1) { if (k) cs_free(in2, k); return 0; }
		probe = in2;
	}
	int fields = x18_fields(c, w2, site, probe, u);
	if (in2) cs_free(in2, 1);
	if (fields < 0) return 0;
	// pre changes sp before our push, so realign for sp % 16 after it (unknown counts as aligned)
	int fix = (int)((c->spfix + pre) & 15);
	e_sub_sp(c, pre);
	e_sub_sp(c, -fix);
	emit(c, 0xA9800000u | ((uint32_t)(-XF / 8) & 0x7f) << 15 | (uint32_t)u << 10 | 31u << 5 | (uint32_t)t);  // stp t, u, [sp, #-XF]!
	e_str_x(c, v, 31, 16);
	e_locate(c, t);
	e_ldr_x(c, u, t, LX_THREAD_X18);
	if (spbase) e_add_imm(c, v, 31, (uint32_t)(XF + fix - pre));  // V+pre (I's own offset) == the adjusted sp
	emit(c, set_fields(w2, fields, u));
	e_str_x(c, u, t, LX_THREAD_X18);  // unconditional: rewriting an unchanged value is harmless
	e_ldr_x(c, v, 31, 16);
	emit(c, 0xA8C00000u | (XF / 8u) << 15 | (uint32_t)u << 10 | 31u << 5 | (uint32_t)t);  // ldp t, u, [sp], #XF
	e_sub_sp(c, fix);
	e_sub_sp(c, post);
	e_b(c, ret);
	c->st->x18++;
	return 1;
}

static int insn_uses_x18(const cs_insn *in) { return uses_reg(in->op_str, 18); }

// ---- ELF --------------------------------------------------------------------------------------------------

// Executable byte ranges to scan: SHF_EXECINSTR sections if there are section headers, else executable PT_LOADs.
static size_t exec_ranges(const uint8_t *in, size_t n, const Elf64_Ehdr *eh, struct range *r, size_t cap) {
	size_t k = 0;
	if (eh->e_shoff && eh->e_shnum && eh->e_shoff + (uint64_t)eh->e_shnum * sizeof(Elf64_Shdr) <= n) {
		const Elf64_Shdr *sh = (const Elf64_Shdr *)(in + eh->e_shoff);
		for (int i = 0; i < eh->e_shnum && k < cap; i++)
			if (sh[i].sh_type == SHT_PROGBITS && (sh[i].sh_flags & SHF_EXECINSTR) && sh[i].sh_size &&
			    sh[i].sh_offset + sh[i].sh_size <= n)
				r[k++] = (struct range){sh[i].sh_offset, sh[i].sh_offset + sh[i].sh_size, sh[i].sh_addr};
		if (k) return k;
	}
	const Elf64_Phdr *ph = (const Elf64_Phdr *)(in + eh->e_phoff);
	for (int i = 0; i < eh->e_phnum && k < cap; i++)
		if (ph[i].p_type == PT_LOAD && (ph[i].p_flags & PF_X) && ph[i].p_offset + ph[i].p_filesz <= n)
			r[k++] = (struct range){ph[i].p_offset, ph[i].p_offset + ph[i].p_filesz, ph[i].p_vaddr};
	return k;
}

// $d mapping-symbol data ranges (vaddr), from .symtab; sorted output not required (linear check).
static size_t data_ranges(const uint8_t *in, size_t n, const Elf64_Ehdr *eh, struct drange **out) {
	*out = NULL;
	if (!eh->e_shoff || eh->e_shoff + (uint64_t)eh->e_shnum * sizeof(Elf64_Shdr) > n) return 0;
	const Elf64_Shdr *sh = (const Elf64_Shdr *)(in + eh->e_shoff);
	size_t cnt = 0, cap = 0;
	struct drange *d = NULL;
	for (int i = 0; i < eh->e_shnum; i++) {
		if (sh[i].sh_type != SHT_SYMTAB || sh[i].sh_link >= eh->e_shnum) continue;
		const Elf64_Shdr *str = &sh[sh[i].sh_link];
		if (sh[i].sh_offset + sh[i].sh_size > n || str->sh_offset + str->sh_size > n) continue;
		const Elf64_Sym *sym = (const Elf64_Sym *)(in + sh[i].sh_offset);
		size_t ns = sh[i].sh_size / sizeof *sym;
		// Mapping symbols mark the start of a region; a $d region ends at the next $x/$d in the same section.
		for (size_t j = 0; j < ns; j++) {
			if (sym[j].st_name >= str->sh_size) continue;
			const char *nm = (const char *)in + str->sh_offset + sym[j].st_name;
			if (!(nm[0] == '$' && nm[1] == 'd' && (nm[2] == 0 || nm[2] == '.'))) continue;
			// Only data inside code sections matters; $d in .tdata/.data/non-alloc sections has unrelated values.
			unsigned sx = sym[j].st_shndx;
			if (sx == 0 || sx >= eh->e_shnum || !(sh[sx].sh_flags & SHF_EXECINSTR)) continue;
			uint64_t lo = sym[j].st_value, hi = sh[sx].sh_addr + sh[sx].sh_size;
			for (size_t m = 0; m < ns; m++) {
				if (sym[m].st_shndx != sym[j].st_shndx || sym[m].st_value <= lo || sym[m].st_name >= str->sh_size) continue;
				const char *n2 = (const char *)in + str->sh_offset + sym[m].st_name;
				if (n2[0] == '$' && (n2[1] == 'x' || n2[1] == 'd') && sym[m].st_value < hi) hi = sym[m].st_value;
			}
			if (cnt == cap) { cap = cap ? 2 * cap : 64; d = realloc(d, cap * sizeof *d); }
			d[cnt++] = (struct drange){lo, hi};
		}
	}
	*out = d;
	return cnt;
}

// ---- x18 renaming -----------------------------------------------------------------------------------------
// Inside a function whose control flow is fully visible, guest x18 can live in another register: every x18
// operand is rewritten in place (no stub, no extra instruction). Per x18 web (connected live range), from
// backward liveness per instruction, the register must not interfere with x18 anywhere in the web; if none is
// free, see spill_web. Linux code without -ffixed-x18 uses x18 as an ordinary call-clobbered temporary (AAPCS64
// platform register, unused by Linux), so we assume (AAPCS64):
//  - x18 is dead at function entry and at `ret` (it is neither an argument nor a return register);
//  - callees read only x0-x8 (arguments, indirect result pointer) and memory, and may write x0-x17;
//  - a caller may keep a value in any register the callee does not write (GCC -fipa-ra, also for x18 itself),
//    so `ret` reads every register the function is not seen to clobber, and x18 kept across a call can only
//    move to a callee-saved register.
// Everything else keeps stubs: x18 live at an entry the CFG cannot see (function start, block without a
// visible predecessor = landing pad, branch in from another function) or at a branch out to code that may read
// it, indirect branches (jump tables), data or undecodable words, no function bounds (symbols, .eh_frame_hdr).
// shortcut: Capstone decodes every instruction of a function with x18 (libLLVM converts ~5x slower); a raw
// register-field decoder would make it cheap if on-device conversion time matters.

#define ALLREGS 0x7FFFFFFFu  // x0-x30
#define R18 (1u << 18)

static const uint8_t *va_ptr(const uint8_t *in, size_t n, const Elf64_Ehdr *eh, uint64_t va, const uint8_t **end) {
	const Elf64_Phdr *ph = (const Elf64_Phdr *)(in + eh->e_phoff);
	for (int i = 0; i < eh->e_phnum; i++)
		if (ph[i].p_type == PT_LOAD && va >= ph[i].p_vaddr && va < ph[i].p_vaddr + ph[i].p_filesz &&
		    ph[i].p_offset + ph[i].p_filesz <= n) {
			*end = in + ph[i].p_offset + ph[i].p_filesz;
			return in + ph[i].p_offset + (va - ph[i].p_vaddr);
		}
	return NULL;
}
static int leb(const uint8_t **p, const uint8_t *end, int sgn, uint64_t *v) {
	uint64_t x = 0; int sh = 0; uint8_t b;
	do { if (*p >= end || sh > 63) return 0; b = *(*p)++; x |= (uint64_t)(b & 0x7f) << sh; sh += 7; } while (b & 0x80);
	if (sgn && sh < 64 && (b & 0x40)) x |= ~0ull << sh;
	*v = x;
	return 1;
}
// DW_EH_PE-encoded value at *p (vaddr pva); absolute, pc-relative and data-relative (dbase) only.
static int eh_read(const uint8_t **p, const uint8_t *end, int enc, uint64_t pva, uint64_t dbase, uint64_t *v) {
	const uint8_t *s = *p; uint64_t x = 0;
	int sz = (enc & 7) == 2 ? 2 : (enc & 7) == 3 ? 4 : (enc & 7) == 0 || (enc & 7) == 4 ? 8 : 0;
	if (enc == 0xff || (enc & 0x80)) return 0;
	if ((enc & 7) == 1) { if (!leb(&s, end, enc & 8, &x)) return 0; }
	else if (!sz || end - s < sz) return 0;
	else {
		memcpy(&x, s, (size_t)sz); s += sz;
		if ((enc & 8) && sz < 8) x = (uint64_t)((int64_t)(x << (64 - 8 * sz)) >> (64 - 8 * sz));
	}
	switch (enc & 0x70) { case 0: break; case 0x10: x += pva; break; case 0x30: x += dbase; break; default: return 0; }
	*p = s; *v = x;
	return 1;
}
// pc range of the FDE at vaddr fva.
static int fde_range(const uint8_t *in, size_t n, const Elf64_Ehdr *eh, uint64_t fva, uint64_t *lo, uint64_t *hi) {
	const uint8_t *fend, *cend, *f = va_ptr(in, n, eh, fva, &fend);
	uint32_t len, id, clen, cid;
	if (!f || fend - f < 8) return 0;
	memcpy(&len, f, 4); memcpy(&id, f + 4, 4);
	if (!len || len == 0xffffffffu || len > (uint64_t)(fend - f) - 4 || !id) return 0;
	const uint8_t *cp = va_ptr(in, n, eh, fva + 4 - id, &cend);
	if (!cp || cend - cp < 10) return 0;
	memcpy(&clen, cp, 4); memcpy(&cid, cp + 4, 4);
	if (cid || clen > (uint64_t)(cend - cp) - 4) return 0;
	const uint8_t *e = cp + 4 + clen, *q = cp + 9;
	const char *aug = (const char *)q;
	size_t al = strnlen(aug, (size_t)(e - q));
	if (al == (size_t)(e - q) || strstr(aug, "eh")) return 0;
	q += al + 1;
	uint64_t t; int enc = 0;
	if (!leb(&q, e, 0, &t) || !leb(&q, e, 1, &t)) return 0;
	if (cp[8] == 1) q++; else if (!leb(&q, e, 0, &t)) return 0;
	if (aug[0] == 'z') {
		if (!leb(&q, e, 0, &t)) return 0;
		for (const char *a = aug + 1; *a; a++) {
			if (q >= e) return 0;
			if (*a == 'R') { enc = *q; break; }
			else if (*a == 'P') { int pe = *q++; if (!eh_read(&q, e, pe & 0x0f, 0, 0, &t)) return 0; }
			else if (*a == 'L') q++;
			else if (*a != 'S' && *a != 'B' && *a != 'G') return 0;
		}
	}
	const uint8_t *fq = f + 8, *fe = f + 4 + len;
	if (!eh_read(&fq, fe, enc, fva + 8, 0, lo) || !eh_read(&fq, fe, enc & 0x0f, 0, 0, &t)) return 0;
	*hi = *lo + t;
	return 1;
}

static int cmp_u64(const void *a, const void *b) { uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b; return x < y ? -1 : x > y; }
static int cmp_rgn(const void *a, const void *b) { return cmp_u64(&((const struct rgn *)a)->lo, &((const struct rgn *)b)->lo); }
static int cmp_edge(const void *a, const void *b) { return cmp_u64(&((const struct edge *)a)->to, &((const struct edge *)b)->to); }
static int has_start(const struct ctx *c, uint64_t va) {
	return c->nstarts && bsearch(&va, c->starts, c->nstarts, sizeof *c->starts, cmp_u64);
}
// Region containing va, or NULL. Regions are sorted and disjoint.
static struct rgn *find_rgn(const struct ctx *c, uint64_t va) {
	size_t a = 0, b = c->nrg;
	while (a < b) { size_t m = (a + b) / 2; if (c->rg[m].hi <= va) a = m + 1; else b = m; }
	return a < c->nrg && c->rg[a].lo <= va ? &c->rg[a] : NULL;
}

// Function bounds from STT_FUNC symbols (.symtab, .dynsym) and .eh_frame_hdr FDEs; overlapping ranges merge
// into one region (all their starts stay entries).
static void func_regions(struct ctx *c, const uint8_t *in, size_t n, const Elf64_Ehdr *eh) {
	size_t cap = 0;
	struct rgn *f = NULL; size_t nf = 0;
#define ADD(l, h) do { if ((h) > (l)) { if (nf == cap) { cap = cap ? 2 * cap : 1024; f = realloc(f, cap * sizeof *f); } \
	f[nf++] = (struct rgn){.lo = (l), .hi = (h), .live_lo = -1}; } } while (0)
	if (eh->e_shoff && eh->e_shoff + (uint64_t)eh->e_shnum * sizeof(Elf64_Shdr) <= n) {
		const Elf64_Shdr *sh = (const Elf64_Shdr *)(in + eh->e_shoff);
		for (int i = 0; i < eh->e_shnum; i++) {
			if ((sh[i].sh_type != SHT_SYMTAB && sh[i].sh_type != SHT_DYNSYM) || sh[i].sh_offset + sh[i].sh_size > n) continue;
			const Elf64_Sym *sym = (const Elf64_Sym *)(in + sh[i].sh_offset);
			for (size_t j = 0; j < sh[i].sh_size / sizeof *sym; j++) {
				int ty = ELF64_ST_TYPE(sym[j].st_info);
				if ((ty == STT_FUNC || ty == STT_GNU_IFUNC) && sym[j].st_shndx != SHN_UNDEF && sym[j].st_size)
					ADD(sym[j].st_value, sym[j].st_value + sym[j].st_size);
			}
		}
	}
	const Elf64_Phdr *ph = (const Elf64_Phdr *)(in + eh->e_phoff);
	for (int i = 0; i < eh->e_phnum; i++) {
		if (ph[i].p_type != PT_GNU_EH_FRAME) continue;
		uint64_t hva = ph[i].p_vaddr, ep, cnt;
		const uint8_t *end, *p = va_ptr(in, n, eh, hva, &end), *q;
		// shortcut: only the usual table encoding (datarel sdata4), which GNU ld, lld and gold all emit
		if (!p || end - p < 4 || p[0] != 1 || p[3] != 0x3b) continue;
		q = p + 4;
		if (!eh_read(&q, end, p[1], hva + 4, hva, &ep) || !eh_read(&q, end, p[2], hva + (uint64_t)(q - p), hva, &cnt)) continue;
		if (cnt > (uint64_t)(end - q) / 8) continue;
		for (uint64_t k = 0; k < cnt; k++) {
			int32_t fo; uint64_t lo, hi;
			memcpy(&fo, q + 8 * k + 4, 4);
			if (fde_range(in, n, eh, hva + (uint64_t)(int64_t)fo, &lo, &hi)) ADD(lo, hi);
		}
	}
#undef ADD
	qsort(f, nf, sizeof *f, cmp_rgn);
	c->starts = malloc((nf ? nf : 1) * sizeof *c->starts);
	c->nstarts = 0; c->nrg = 0;
	for (size_t i = 0; i < nf; i++) {
		if (!c->nstarts || c->starts[c->nstarts - 1] != f[i].lo) c->starts[c->nstarts++] = f[i].lo;
		if (c->nrg && f[i].lo < f[c->nrg - 1].hi) { if (f[i].hi > f[c->nrg - 1].hi) f[c->nrg - 1].hi = f[i].hi; }
		else f[c->nrg++] = f[i];
	}
	c->rg = f;
}

// Register branches: 1 br/bra*, 2 blr/blra*, 3 ret/reta*, 0 none.
static int br_kind(uint32_t w) {
	if ((w & 0xFE1F0000u) != 0xD61F0000u) return 0;
	int opc = (w >> 21) & 15;
	return (opc & 7) == 1 ? 2 : opc == 2 ? 3 : 1;  // eret/drps count as br
}

// Direct branch/call target of word w at va, if it is one.
static int direct_target(uint32_t w, uint64_t va, uint64_t *to) {
	int64_t d;
	if ((w & 0x7C000000u) == 0x14000000u) d = (int64_t)((uint64_t)w << 38) >> 36;                // b, bl
	else if ((w & 0xFF000000u) == 0x54000000u || (w & 0x7E000000u) == 0x34000000u)            // b.cond, cbz/cbnz
		d = (int64_t)((uint64_t)(w >> 5 & 0x7ffff) << 45) >> 43;
	else if ((w & 0x7E000000u) == 0x36000000u) d = (int64_t)((uint64_t)(w >> 5 & 0x3fff) << 50) >> 48;  // tbz/tbnz
	else return 0;
	*to = va + (uint64_t)d;
	return 1;
}

// GPR mask of whole tokens x0-x30 / w0-w30 in s[0..end).
static uint32_t reg_mask(const char *s, const char *end) {
	uint32_t m = 0;
	for (const char *p = s; p < end; p++) {
		if ((*p != 'x' && *p != 'w') || (p > s && isalnum((unsigned char)p[-1])) || !isdigit((unsigned char)p[1])) continue;
		int r = p[1] - '0', k = 2;
		if (isdigit((unsigned char)p[2])) { r = r * 10 + p[2] - '0'; k = 3; }
		if (r <= 30 && !isalnum((unsigned char)p[k]) && p + k <= end) m |= 1u << r;
	}
	return m;
}
// Number of leading operands that are written without being read (whole register; w writes zero-extend).
static int pure_defs(const char *mn) {
	static const char *const one[] = {
		"mov", "movz", "movn", "add", "adds", "sub", "subs", "neg", "negs", "and", "ands", "orr", "eor", "bic", "bics",
		"orn", "eon", "mvn", "lsl", "lsr", "asr", "ror", "lslv", "lsrv", "asrv", "rorv", "mul", "madd", "msub", "mneg",
		"smull", "umull", "smulh", "umulh", "smaddl", "umaddl", "smsubl", "umsubl", "smnegl", "umnegl", "sdiv",
		"udiv", "adc", "adcs", "sbc", "sbcs", "ngc", "ngcs", "csel", "csinc", "csinv", "csneg", "cset", "csetm",
		"cinc", "cinv", "cneg", "sxtb", "sxth", "sxtw", "uxtb", "uxth", "ubfx", "sbfx", "ubfiz", "sbfiz", "extr",
		"clz", "cls", "rbit", "rev", "rev16", "rev32", "adr", "adrp", "ldr", "ldrb", "ldrh", "ldrsb", "ldrsh",
		"ldrsw", "ldur", "ldurb", "ldurh", "ldursb", "ldursh", "ldursw", "ldar", "ldarb", "ldarh", "ldapr",
		"ldaprb", "ldaprh", "ldxr", "ldxrb", "ldxrh", "ldaxr", "ldaxrb", "ldaxrh", "fmov", "umov", "smov", "mrs",
		"fcvtzs", "fcvtzu", "fcvtas", "fcvtau", "fcvtns", "fcvtnu", "fcvtms", "fcvtmu", "fcvtps", "fcvtpu",
		"cntb", "cnth", "cntw", "cntd"};
	if (!strcmp(mn, "ldp") || !strcmp(mn, "ldnp") || !strcmp(mn, "ldpsw") || !strcmp(mn, "ldxp") || !strcmp(mn, "ldaxp")) return 2;
	for (size_t i = 0; i < sizeof one / sizeof *one; i++) if (!strcmp(mn, one[i])) return 1;
	return 0;
}

// Writes no GPR (except a pre/post-index base, handled separately).
static int no_gpr_write(const char *mn) {
	static const char *const l[] = {"str", "strb", "strh", "stur", "sturb", "sturh", "stp", "stnp", "stlr", "stlrb",
		"stlrh", "stlur", "cmp", "cmn", "tst", "ccmp", "ccmn", "fcmp", "fcmpe", "fccmp", "cbz", "cbnz", "tbz", "tbnz",
		"b", "prfm", "prfum", "nop", "st1", "st2", "st3", "st4", "ld1", "ld2", "ld3", "ld4", "ld1r", "ld2r", "ld3r",
		"ld4r", "msr", "ins", "dup"};
	if (!strncmp(mn, "b.", 2)) return 1;
	for (size_t i = 0; i < sizeof l / sizeof *l; i++) if (!strcmp(mn, l[i])) return 1;
	return 0;
}

static const uint8_t *code_at(const struct ctx *c, uint64_t va, uint64_t len) {
	for (size_t i = 0; i < c->nxr; i++)
		if (va >= c->xr[i].vaddr && va + len <= c->xr[i].vaddr + (c->xr[i].end - c->xr[i].off))
			return c->in + c->xr[i].off + (va - c->xr[i].vaddr);
	return NULL;
}
// PLT entry (adrp x16; ldr x17; add x16; br x17): leads to another module's function, entered per the ABI.
static int is_plt(const struct ctx *c, uint64_t va) {
	const uint8_t *p = code_at(c, va, 16);
	uint32_t w0, w3;
	if (!p) return 0;
	memcpy(&w0, p, 4); memcpy(&w3, p + 12, 4);
	return (w0 & 0x9F00001Fu) == 0x90000010u && w3 == 0xD61F0220u;
}

struct ins { uint32_t use, kill, def, xuse, in, out; int32_t tgt, comp, next, snext; uint32_t npred, nexit; uint8_t fall, ret, x18, entry, call; };

// Destination register that an instruction surely overwrites without reading it, from the encoding (common
// integer classes only; RMW forms movk/bfm excluded), or -1.
static int raw_kill(uint32_t w) {
	uint32_t c = w & 0x1F000000u;
	if (c == 0x11000000u || c == 0x10000000u || c == 0x0A000000u || c == 0x0B000000u || c == 0x1B000000u)
		return (int)(w & 31);                                   // add/sub imm, adr(p), logical/add/sub reg, 3-source
	if ((w & 0x1F800000u) == 0x12000000u || (w & 0x1F800000u) == 0x13800000u) return (int)(w & 31);  // logical imm, extr
	if ((w & 0x1F800000u) == 0x12800000u || (w & 0x1F800000u) == 0x13000000u)  // movn/movz, sbfm/ubfm (not movk, bfm)
		return ((w >> 29) & 3) == 0 || ((w >> 29) & 3) == 2 ? (int)(w & 31) : -1;
	if ((w & 0x1FE00000u) == 0x1A800000u || (w & 0x1FE00000u) == 0x1AC00000u) return (int)(w & 31);  // csel, 1/2-source
	if ((w & 0xBFC00000u) == 0xB9400000u) return (int)(w & 31);  // ldr w/x, [xn, #imm]
	return -1;
}

// Registers g's direct callers may assume it clobbers (GCC -fipa-ra): what it writes plus what its callees
// clobber; a PLT entry or indirect call clobbers x0-x18 (default ABI). Under-approximated (raw decode of common
// forms, depth limit, cycles, unknown callees count as nothing), which only makes renaming more conservative.
static uint32_t clob_of(struct ctx *c, struct rgn *g, int depth) {
	if (g->cstate == 2) return g->clob;
	if (g->cstate == 1 || depth > 4) return 0;
	g->cstate = 1;
	uint32_t m = 0;
	size_t ni = (g->hi - g->lo) / 4;
	const uint8_t *code = (g->lo & 3) ? NULL : code_at(c, g->lo, g->hi - g->lo);
	for (size_t i = 0; code && i < ni; i++) {
		uint32_t w; memcpy(&w, code + 4 * i, 4);
		uint64_t to;
		int k = raw_kill(w);
		if (k >= 0) m |= 1u << k;
		if ((w & 0xFFFFFC1Fu) == 0xD63F0000u || (w & 0xFEFFF800u) == 0xD63F0800u ||  // blr, blra*
		    (w & 0xFFFFFC1Fu) == 0xD61F0000u || (w & 0xFEFFF800u) == 0xD61F0800u) {  // br, bra*
			m |= 0x7FFFFu;
			continue;
		}
		if (!direct_target(w, g->lo + 4 * i, &to) || (to >= g->lo && to < g->hi)) continue;
		struct rgn *h = find_rgn(c, to);
		if (is_plt(c, to)) m |= 0x7FFFFu;
		else if (h && h->lo == to) m |= clob_of(c, h, depth + 1);
	}
	g->clob = m & ALLREGS; g->cstate = 2;
	return g->clob;
}
static int x18_live_into(struct ctx *c, uint64_t t, int depth);

// Def/use/kill per instruction and backward liveness over region g. Branches out of g read every register, x18
// only if the target needs it (x18_live_into). strict (renaming): indirect branches fail; otherwise (a liveness
// query) they count as exits reading everything. NULL + *why on failure.
static struct ins *analyze(struct ctx *c, const struct rgn *g, int strict, int depth, const char **why) {
	uint64_t lo = g->lo, hi = g->hi;
	size_t ni = (hi - lo) / 4;
	const uint8_t *code = (lo & 3) ? NULL : code_at(c, lo, hi - lo);
	*why = "outside code";
	if (!code || !ni) return NULL;
	*why = "data in function";
	for (size_t d = 0; d < c->ndr; d++) if (c->dr[d].lo < hi && c->dr[d].hi > lo) return NULL;
	struct ins *I = calloc(ni, sizeof *I);
	cs_insn *in = cs_malloc(c->csn);
	*why = NULL;
	for (size_t i = 0; i < ni && !*why; i++) {
		struct ins *x = &I[i];
		const uint8_t *p = code + 4 * i; size_t sz = 4; uint64_t va = lo + 4 * i, to;
		if (!cs_disasm_iter(c->csn, &p, &sz, &va, in)) { *why = "undecodable word"; break; }
		va = lo + 4 * i;
		const char *mn = in->mnemonic, *ops = in->op_str, *oe = ops + strlen(ops);
		uint32_t regs = reg_mask(ops, oe);
		x->use = regs;
		x->x18 = !!(regs & R18);
		x->fall = 1; x->tgt = -1;
		int nd = pure_defs(mn);
		const char *rest = ops;
		for (int k = 0; k < nd && rest; k++) if ((rest = strchr(rest, ','))) rest++;
		if (nd && rest) { x->kill = reg_mask(ops, rest); x->use = reg_mask(rest, oe); }
		// Written: the pure destinations, a writeback base, or (unknown instruction) any register it names.
		x->def = x->kill | (strstr(ops, "]!") || strstr(ops, "],") || !(nd || no_gpr_write(mn)) ? regs : 0);
		uint32_t w; memcpy(&w, code + 4 * i, 4);
		int direct = direct_target(w, va, &to), rk = br_kind(w), bl = (w & 0xFC000000u) == 0x94000000u;
		if (!strncmp(mn, "ld64b", 5) || !strncmp(mn, "st64b", 5)) *why = "ld64b/st64b";  // implicit x0-x7
		else if (w == 0xD4000001u || !strcmp(mn, "svc")) { x->use |= 0x1FFu; x->def |= 1u; x->call = 1; }  // syscall: x0 = result
		else if (rk == 3) { x->fall = 0; x->ret = 1; }
		else if (bl || rk == 2) {
			// Reads the argument registers, may write any caller-saved one (but need not: values the caller keeps
			// across it stay live, -fipa-ra), sets lr.
			x->use |= 0x1FFu; x->kill |= 1u << 30; x->def |= 0x3FFFFu | 1u << 30; x->call = 1;
		} else if (rk == 1 && strict) *why = "indirect branch";
		else if (rk == 1) { x->xuse = ALLREGS; x->fall = 0; }
		else if (direct) {
			if (to >= lo && to < hi) x->tgt = (int32_t)((to - lo) / 4);
			else x->xuse = ALLREGS & ~(x18_live_into(c, to, depth + 1) ? 0 : R18);  // tail call, cold part
			if ((w & 0xFC000000u) == 0x14000000u) x->fall = 0;  // b
		} else if (!strcmp(mn, "brk") || !strcmp(mn, "hlt") || !strcmp(mn, "udf")) x->fall = 0;
		if (x->fall && i + 1 == ni) x->xuse = ALLREGS & ~(x18_live_into(c, hi, depth + 1) ? 0 : R18);
	}
	cs_free(in, 1);
	if (*why) { free(I); return NULL; }
	// Without a direct caller in this file nobody can rely on more than the ABI (x0-x18 clobbered).
	uint32_t clob = g->called ? clob_of(c, (struct rgn *)g, 0) : 0x7FFFFu;
	uint32_t ret_use = (~clob | 0xFFu | 0x7FF80000u) & ALLREGS & ~R18;
	for (int ch = 1; ch;) {
		ch = 0;
		for (size_t i = ni; i--;) {
			struct ins *x = &I[i];
			uint32_t o = x->xuse | (x->ret ? ret_use : 0);
			if (x->fall && i + 1 < ni) o |= I[i + 1].in;
			if (x->tgt >= 0) o |= I[x->tgt].in;
			uint32_t nin = x->use | (o & ~x->kill);
			if (nin != x->in || o != x->out) { x->in = nin; x->out = o; ch = 1; }
		}
	}
	return I;
}

// Whether a branch to t (outside the current region) may carry a live x18. Unknown code: yes.
static int x18_live_into(struct ctx *c, uint64_t t, int depth) {
	if (is_plt(c, t)) return 0;
	struct rgn *g = find_rgn(c, t);
	if (!g || depth > 3) return 1;
	if (t == g->lo && g->live_lo >= 0) return g->live_lo;
	const char *why;
	struct ins *I = analyze(c, g, 0, depth, &why);
	int l = !I || (I[(t - g->lo) / 4].in & R18);
	free(I);
	if (t == g->lo) g->live_lo = (int8_t)l;
	return l;
}

// ---- sp alignment at stub sites ---------------------------------------------------------------------------
// Linux code may run with sp % 16 != 0 while it addresses memory through other registers (pixman's NEON asm:
// `stp x29, x30, [sp, #-16]!; sub sp, sp, #0xe8`). Our stubs push through sp, which Darwin faults on then. sp is
// 16-aligned at every function start (AAPCS64), so track sp % 16 forward through add/sub sp, sp, #imm and
// pre/post-index sp writebacks; where it is known to be off, the stubs realign (c->spfix). Unknown (other sp
// writes, entries other than function starts, merges that disagree) keeps today's stubs; lxk emulates their
// faulting accesses (signal.c sp_align_fixup), so a wrong guess costs speed, not correctness.

// sp change mod 16 of w if it is add/sub sp, sp, #imm or a pre/post-index access based on sp, else -1.
static int sp_imm_delta(uint32_t w) {
	int64_t d;
	if ((w & 0xBF8003FFu) == 0x910003FFu) {  // add/sub sp, sp, #imm12{, lsl #12}
		d = (int64_t)((w >> 10) & 0xfff) << ((w >> 22) & 1 ? 12 : 0);
		return (int)((w >> 30) & 1 ? -d & 15 : d & 15);
	}
	return ((w >> 5) & 31) == 31 && wb_imm(w, &d) ? (int)(d & 15) : -1;
}

// sp % 16 before each word of g, then after each (ni + i; -1 unknown), or NULL when no word can leave sp
// misaligned by a known amount (the common case: a scan of the raw words, no disassembly).
static int8_t *sp_mis(struct ctx *c, struct rgn *g) {
	if (g->spdone) return g->spm;
	g->spdone = 1;
	uint64_t lo = g->lo, to;
	size_t ni = (g->hi - lo) / 4, i;
	const uint8_t *code = (lo & 3) ? NULL : code_at(c, lo, g->hi - lo);
	if (!code) return NULL;
	for (i = 0; i < ni; i++) { uint32_t w; memcpy(&w, code + 4 * i, 4); if (sp_imm_delta(w) > 0) break; }
	if (i == ni) return NULL;
	for (size_t d = 0; d < c->ndr; d++) if (c->dr[d].lo < g->hi && c->dr[d].hi > lo) return NULL;
	// eff[i]: sp change mod 16, or -1: writes sp some other way (mov sp, x29; sub sp, sp, x1; ld1 ..., [sp], #n)
	int8_t *eff = malloc(ni), *m = malloc(2 * ni);
	cs_insn *in = cs_malloc(c->csn);
	for (i = 0; i < ni; i++) {
		uint32_t w; memcpy(&w, code + 4 * i, 4);
		int d = sp_imm_delta(w);
		const uint8_t *p = code + 4 * i; size_t sz = 4; uint64_t va = lo + 4 * i;
		if (d < 0 && cs_disasm_iter(c->csn, &p, &sz, &va, in)) {
			const char *o = in->op_str, *b = strstr(o, "[sp");
			int wr = (!strncmp(o, "sp,", 3) || !strncmp(o, "wsp,", 4)) && strcmp(in->mnemonic, "cmp") && strcmp(in->mnemonic, "cmn");
			if (wr || (b && (strstr(b, "]!") || strstr(b, "],")))) d = -1; else d = 0;
		} else if (d < 0) d = 0;  // undecodable: no sp write
		eff[i] = (int8_t)d;
		m[i] = (int8_t)((g->guess ? i == 0 : has_start(c, lo + 4 * i)) ? 0 : -2);  // -2: not reached yet
	}
	cs_free(in, 1);
#define JOIN(j, v) do { if ((g->guess ? (j) != 0 : !has_start(c, lo + 4 * (j))) && m[j] != (v) && m[j] != -1) { m[j] = m[j] == -2 ? (int8_t)(v) : -1; ch = 1; } } while (0)
	for (int ch = 1; ch;) {
		ch = 0;
		for (i = 0; i < ni; i++) {
			if (m[i] == -2) continue;
			uint32_t w; memcpy(&w, code + 4 * i, 4);
			int v = m[i] < 0 || eff[i] < 0 ? -1 : (m[i] + eff[i]) & 15;
			int rk = br_kind(w), b = (w & 0xFC000000u) == 0x14000000u, bl = (w & 0xFC000000u) == 0x94000000u;
			if (!bl && direct_target(w, lo + 4 * i, &to) && to >= lo && to < g->hi) JOIN((to - lo) / 4, v);
			if (!b && (rk == 0 || rk == 2) && i + 1 < ni) JOIN(i + 1, v);
		}
	}
#undef JOIN
	for (i = 0; i < ni; i++) {
		if (m[i] == -2) m[i] = -1;
		m[ni + i] = (int8_t)(m[i] < 0 || eff[i] < 0 ? -1 : (m[i] + eff[i]) & 15);
	}
	free(eff);
	return g->spm = m;
}

// Code outside every function region (hand-written asm without symbols or CFI, e.g. pixman's NEON fast paths):
// guess the function as the ret-delimited spans around va, merged while a direct branch (not bl) links one to
// the next (early-exit rets inside a function). A wrong guess only costs speed in x18/tp stubs (lxk emulates
// their pushes); svc stubs don't use it (lxk_entry needs a really aligned sp).
static int is_ret(uint32_t w) { return (w & 0xFFFFFC1Fu) == 0xD65F0000u; }
static uint32_t word_at(struct ctx *c, uint64_t va) { uint32_t w; memcpy(&w, code_at(c, va, 4), 4); return w; }
static int guess_ok(struct ctx *c, uint64_t va) { return code_at(c, va, 4) && !find_rgn(c, va); }
static uint64_t span_lo(struct ctx *c, uint64_t x) {  // first word of the span holding x
	for (int k = 0; k < 1 << 14 && guess_ok(c, x - 4) && !is_ret(word_at(c, x - 4)); k++) x -= 4;
	return x;
}
static uint64_t span_hi(struct ctx *c, uint64_t x) {  // just past the span holding x (its ret included)
	for (int k = 0; k < 1 << 14 && !is_ret(word_at(c, x)) && guess_ok(c, x + 4); k++) x += 4;
	return x + 4;
}
static int links(struct ctx *c, uint64_t a, uint64_t b, uint64_t tlo, uint64_t thi) {  // branch in [a,b) to [tlo,thi)
	uint64_t to;
	for (uint64_t x = a; x < b; x += 4) {
		uint32_t w = word_at(c, x);
		if ((w & 0xFC000000u) != 0x94000000u && direct_target(w, x, &to) && to >= tlo && to < thi) return 1;
	}
	return 0;
}
enum { MIS_WINDOW = 16 << 10 };
// Whether an op that leaves sp misaligned (add/sub sp, sp, #imm or sp writeback, not a multiple of 16) sits in
// the MIS_WINDOW bytes up to va. Compilers never emit one, so this keeps guessing off compiled code (Chromium has
// almost no FDEs). Incremental: sites come in ascending order.
static int mis_near(struct ctx *c, uint64_t va) {
	uint64_t from = va > MIS_WINDOW ? va - MIS_WINDOW : 0;
	if (va < c->mis_lo || from > c->mis_hi) c->mis_lo = c->mis_hi = from, c->mis_last = 0;
	for (uint64_t x = c->mis_hi; x < va; x += 4) {
		const uint8_t *p = code_at(c, x, va - x);
		if (!p) continue;
		for (; x < va; x += 4, p += 4) { uint32_t w; memcpy(&w, p, 4); if (sp_imm_delta(w) > 0) c->mis_last = x; }
	}
	if (va > c->mis_hi) c->mis_hi = va;
	return c->mis_last && c->mis_last >= from;
}
static struct rgn *guess_rgn(struct ctx *c, uint64_t va) {
	for (size_t k = c->nsg; k--;) if (va >= c->sg[k].lo && va < c->sg[k].hi) return &c->sg[k];
	if (!mis_near(c, va)) return NULL;
	uint64_t lo = span_lo(c, va), hi = span_hi(c, va);
	for (int ch = 1; ch && hi - lo < 1u << 18;) {
		ch = 0;
		if (guess_ok(c, hi)) {
			uint64_t nhi = span_hi(c, hi);
			if (links(c, lo, hi, hi, nhi) || links(c, hi, nhi, lo, hi)) hi = nhi, ch = 1;
		}
		if (guess_ok(c, lo - 4)) {
			uint64_t plo = span_lo(c, lo - 4);
			if (links(c, plo, lo, lo, hi) || links(c, lo, hi, plo, lo)) lo = plo, ch = 1;
		}
	}
	while (lo < va && word_at(c, lo) == 0xD503201Fu) lo += 4;  // alignment nops
	if (c->nsg == c->capsg) { c->capsg = c->capsg ? 2 * c->capsg : 64; c->sg = realloc(c->sg, c->capsg * sizeof *c->sg); }
	c->sg[c->nsg] = (struct rgn){.lo = lo, .hi = hi, .guess = 1};
	return &c->sg[c->nsg++];
}

// Bytes a stub at va must drop sp by to align it (sp % 16 there), 0 if aligned or unknown. after: past the
// instruction at va (its own sp writeback applied). svc: no guessed functions.
static int sp_fix_at(struct ctx *c, uint64_t va, int after, int svc) {
	struct rgn *g = find_rgn(c, va);
	if (!g && !svc) g = guess_rgn(c, va);
	int8_t *m = g ? sp_mis(c, g) : NULL;
	if (!m) return 0;
	int v = m[(after ? (g->hi - g->lo) / 4 : 0) + (va - g->lo) / 4];
	if (v > 0 && c->o->verbose) logf_(c, "sp: 0x%llx: stub realigns sp by %d%s", (unsigned long long)va, v, after ? " (after it)" : "");
	return v < 0 ? 0 : v;
}

// ---- x18 spill webs ---------------------------------------------------------------------------------------
// A web without a free register can still be renamed to a register R it never names: R's own value waits in
// lx_thread.x18 from each x18 definition that starts the web to every edge that leaves it. That slot is unused
// meanwhile (webs are disjoint; lxk keeps it in signal frames), unless something in the web is a call or svc
// (a callee's x18 stubs use it), so those webs keep stubs. Only the entry/exit instructions go to stubs; the
// rest of the web (normally the hot loop) is renamed in place. An exit edge restores at its target when every
// edge into that target leaves the web, else in a stub of the branch that leaves.
enum { A_SAVE = 1, A_RFALL = 2, A_RTGT = 4, A_RBEFORE = 8 };

// lx_thread.x18 <- r (store) or r <- lx_thread.x18, scratch saved below sp.
static void e_spill(struct ctx *c, int r, int store) {
	int t = r == 16 ? 17 : 16;
	e_push1(c, t); e_locate(c, t);
	if (store) e_str_x(c, r, t, LX_THREAD_X18); else e_ldr_x(c, r, t, LX_THREAD_X18);
	e_pop1(c, t);
}
static int is_ldr_lit(uint32_t w) { return (w & 0x3B000000u) == 0x18000000u; }
static int is_adr(uint32_t w) { return (w & 0x1F000000u) == 0x10000000u; }
static int is_tp(uint32_t w) { return (w & 0xFFDFFFE0u) == 0xD51BD040u; }

// Stub for word w (x18 already renamed to r) at va with spill actions act.
static void stub_spill(struct ctx *c, uint32_t w, uint64_t va, int r, int act) {
	uint64_t to;
	c->spfix = sp_fix_at(c, va, 0, 0);
	if (act & A_RBEFORE) e_spill(c, r, 0);
	if (act & A_SAVE) e_spill(c, r, 1);
	c->spfix = sp_fix_at(c, va, 1, 0);  // the instruction itself may move sp (branches don't)
	if ((w & 0xFC000000u) == 0x14000000u && direct_target(w, va, &to)) {  // b
		if (act & A_RTGT) e_spill(c, r, 0);
		e_b(c, to);
		c->spfix = 0;
		return;
	}
	if (direct_target(w, va, &to)) {  // b.cond, cbz/cbnz, tbz/tbnz: same test with a local target
		size_t at = c->nstub;
		emit(c, 0);
		if (act & A_RFALL) e_spill(c, r, 0);
		e_b(c, va + 4);
		c->stub[at] = (w & ((w & 0x7E000000u) == 0x36000000u ? 0xFFF8001Fu : 0xFF00001Fu)) | (uint32_t)(c->nstub - at) << 5;
		if (act & A_RTGT) e_spill(c, r, 0);
		e_b(c, to);
		c->spfix = 0;
		return;
	}
	if (is_adr(w)) {
		int64_t imm = (int64_t)((uint64_t)(((w >> 5) & 0x7ffff) << 2 | ((w >> 29) & 3)) << 43) >> 43;
		uint64_t tgt = w >> 31 ? (va & ~0xfffull) + (uint64_t)(imm * 4096) : va + (uint64_t)imm;
		e_adrp(c, r, tgt);
		if (!(w >> 31)) e_add_imm(c, r, r, (uint32_t)(tgt & 0xfff));
	} else {
		emit(c, w);
	}
	if (act & A_RFALL) e_spill(c, r, 0);
	e_b(c, va + 4);
	c->spfix = 0;
}

// Try to spill web S (linked by snext from s0) in region g. Returns the register, or -1 (nothing changed).
static int spill_web(struct ctx *c, struct rgn *g, struct ins *I, size_t ni, const uint8_t *code, int32_t s0,
                     const int *cand, size_t ncand, cs_insn *in) {
	uint32_t named = 0;
	for (int32_t i = s0; i >= 0; i = I[i].snext) {
		uint32_t w; memcpy(&w, code + 4 * i, 4);
		if (I[i].call || (I[i].xuse & R18) || (I[i].x18 && (is_tp(w) || is_ldr_lit(w)))) return -1;  // x18 live out of g
		named |= I[i].use | I[i].def;
	}
	int r = -1;
	for (size_t k = 0; k < ncand && r < 0; k++) {
		if (named & (1u << cand[k])) continue;
		int32_t i;
		for (i = s0; i >= 0; i = I[i].snext) {
			if (!I[i].x18) continue;
			uint32_t w; memcpy(&w, code + 4 * i, 4);
			const uint8_t *p = code + 4 * i; size_t sz = 4; uint64_t va = g->lo + 4 * (uint64_t)i;
			if (!cs_disasm_iter(c->cs, &p, &sz, &va, in) || x18_fields(c, w, g->lo + 4 * (uint64_t)i, in, cand[k]) < 0) break;
		}
		if (i < 0) r = cand[k];
	}
	if (r < 0) return -1;
	// Exit edges i -> s (s = -1: out of the region). Count them per target first.
	for (int32_t i = s0; i >= 0; i = I[i].snext) {
		if (I[i].fall && i + 1 < (int32_t)ni && !(I[i + 1].in & R18)) I[i + 1].nexit++;
		if (I[i].tgt >= 0 && !(I[I[i].tgt].in & R18)) I[I[i].tgt].nexit++;
	}
	for (int32_t i = s0; i >= 0; i = I[i].snext) {
		uint32_t w; memcpy(&w, code + 4 * i, 4);
		uint64_t to;
		int br = direct_target(w, g->lo + 4 * (uint64_t)i, &to);
		if (!(I[i].in & R18)) g->act[i] |= A_SAVE;
		for (int e = 0; e < 2; e++) {  // 0: fall edge, 1: taken edge
			int32_t s;
			if (e == 0) { if (!I[i].fall) continue; s = i + 1 < (int32_t)ni ? i + 1 : -1; }
			else if (!br) continue;
			else s = I[i].tgt;
			if (s >= 0 && (I[s].in & R18)) continue;
			uint32_t sw = 0;
			if (s >= 0) memcpy(&sw, code + 4 * s, 4);
			if (s >= 0 && I[s].nexit == I[s].npred && !I[s].entry && !I[s].x18 && !I[s].call && !I[s].ret && I[s].fall &&
			    !direct_target(sw, g->lo + 4 * (uint64_t)s, &to) && I[s].tgt < 0 && !I[s].xuse && !is_adr(sw) &&
			    !is_ldr_lit(sw) && !is_tp(sw) && (!g->act[s] || g->rr[s] == r)) {
				g->act[s] |= A_RBEFORE; g->rr[s] = (int8_t)r;
			} else {
				g->act[i] |= e ? A_RTGT : A_RFALL;
			}
		}
	}
	for (int32_t i = s0; i >= 0; i = I[i].snext) {
		if (I[i].fall && i + 1 < (int32_t)ni) I[i + 1].nexit = 0;
		if (I[i].tgt >= 0) I[I[i].tgt].nexit = 0;
		if (I[i].x18) c->st->x18_spilled++;
		// every web member with a stub needs r, not only x18 sites: a b.cond that leaves the web restores r
		if (I[i].x18 || g->act[i]) g->rr[i] = (int8_t)r;
	}
	return r;
}

static int uf_find(struct ins *I, int i) { while (I[i].comp != i) i = I[i].comp = I[I[i].comp].comp; return i; }

// Per x18 web (connected live range) in region g: the free register to rename it to, or stubs.
static void decide(struct ctx *c, struct rgn *g) {
	static const int cand[] = {9, 10, 11, 12, 13, 14, 15, 16, 17, 8, 7, 6, 5, 4, 3, 2, 1, 0,
	                           19, 20, 21, 22, 23, 24, 25, 26, 27, 28};
	const char *why;
	uint64_t lo = g->lo;
	size_t ni = (g->hi - lo) / 4, webs = 0, ren = 0, spilled = 0;
	g->done = 1;
	struct ins *I = analyze(c, g, 1, 0, &why);
	if (!I) { if (c->o->verbose) logf_(c, "x18: 0x%llx-0x%llx stubs: %s", (unsigned long long)lo, (unsigned long long)g->hi, why); return; }
	const uint8_t *code = code_at(c, lo, g->hi - lo);
	// Entries: function starts, blocks without a visible predecessor (landing pads), branches in from outside.
	for (size_t i = 0; i < ni; i++) {
		I[i].comp = (int32_t)i; I[i].next = I[i].snext = -1;
		if (I[i].fall && i + 1 < ni) I[i + 1].npred++;
		if (I[i].tgt >= 0) I[I[i].tgt].npred++;
	}
	for (size_t i = 0; i < ni; i++) I[i].entry = !I[i].npred || has_start(c, lo + 4 * i);
	size_t a = 0, b = c->nxe;
	while (a < b) { size_t m = (a + b) / 2; if (c->xe[m].to < lo) a = m + 1; else b = m; }
	for (; a < c->nxe && c->xe[a].to < g->hi; a++)
		if (c->xe[a].from < lo || c->xe[a].from >= g->hi) I[(c->xe[a].to - lo) / 4].entry = 1;
	// Webs: x18 values flow along CFG edges where x18 is live on both ends.
	for (size_t i = 0; i < ni; i++) {
		if (!(I[i].out & R18)) continue;
		if (I[i].fall && i + 1 < ni && (I[i + 1].in & R18)) I[uf_find(I, (int)i)].comp = uf_find(I, (int)i + 1);
		if (I[i].tgt >= 0 && (I[I[i].tgt].in & R18)) I[uf_find(I, (int)i)].comp = uf_find(I, I[i].tgt);
	}
	// Per web: registers that interfere with x18 somewhere in it (bit 31: x18 live at an entry, stubs).
	uint32_t *bad = calloc(ni, sizeof *bad);
	for (size_t i = 0; i < ni; i++) {
		const struct ins *x = &I[i];
		uint32_t m = 0;
		if (x->in & R18) m |= x->in | (x->entry ? 1u << 31 : 0);
		if (x->out & R18) m |= x->out | x->def;
		if (x->def & R18) m |= x->out;
		if (x->x18) m |= x->def | x->use;
		bad[uf_find(I, (int)i)] |= m;
	}
	int32_t *head = malloc(ni * sizeof *head), *shead = malloc(ni * sizeof *shead);
	for (size_t i = 0; i < ni; i++) head[i] = shead[i] = -1;
	for (size_t i = ni; i--;) {
		int r = uf_find(I, (int)i);
		if (I[i].x18) { I[i].next = head[r]; head[r] = (int32_t)i; }
		if ((I[i].in | I[i].out | I[i].def) & R18) { I[i].snext = shead[r]; shead[r] = (int32_t)i; }
	}
	g->rr = malloc(ni);
	memset(g->rr, -1, ni);
	g->act = calloc(ni, 1);
	cs_insn *in = cs_malloc(c->cs);
	for (size_t r = 0; r < ni; r++) {
		if (head[r] < 0) continue;
		webs++;
		const char *wy = "no free register";
		if (bad[r] >> 31) { why = "x18 live at an entry"; continue; }
		for (size_t k = 0; k < sizeof cand / sizeof *cand; k++) {
			if (bad[r] & (1u << cand[k])) continue;
			// Every x18 operand must be expressible with the new register (mrs/msr tpidr_el0 go to their stubs).
			int32_t i;
			for (i = head[r]; i >= 0; i = I[i].next) {
				uint32_t w; memcpy(&w, code + 4 * i, 4);
				if (is_tp(w)) continue;
				const uint8_t *p = code + 4 * i; size_t sz = 4; uint64_t va = lo + 4 * (uint64_t)i;
				if (!cs_disasm_iter(c->cs, &p, &sz, &va, in) || x18_fields(c, w, lo + 4 * (uint64_t)i, in, cand[k]) < 0) break;
			}
			if (i >= 0) { wy = "operand not renamable"; continue; }
			for (i = head[r]; i >= 0; i = I[i].next) g->rr[i] = (int8_t)cand[k];
			ren++;
			break;
		}
		if (g->rr[head[r]] >= 0) continue;
		if (spill_web(c, g, I, ni, code, shead[r], cand, sizeof cand / sizeof *cand, in) >= 0) ren++, spilled++;
		else why = wy;
	}
	// Spill stubs for the whole region now: some sit before the x18 site that triggered this decision.
	for (size_t i = 0; i < ni; i++) {
		if (!g->act[i]) continue;
		uint32_t w; memcpy(&w, code + 4 * i, 4);
		uint64_t va = lo + 4 * i, stub = pc_of(c);
		if (I[i].x18) {
			const uint8_t *p = code + 4 * i; size_t sz = 4; uint64_t a = va;
			cs_disasm_iter(c->cs, &p, &sz, &a, in);  // decoded and probed in spill_web
			w = set_fields(w, x18_fields(c, w, va, in, g->rr[i]), g->rr[i]);
			c->st->x18_renamed++;
		}
		stub_spill(c, w, va, g->rr[i], g->act[i]);
		if (b_ok(va, stub)) { uint32_t bw = enc_b(va, stub); memcpy(c->out + (code - c->in) + 4 * i, &bw, 4); }
		else add_fix(c, va, stub);
	}
	cs_free(in, 1);
	if (ren) c->st->x18_rename_funcs++;
	if (c->o->verbose)
		logf_(c, "x18: 0x%llx-0x%llx: %zu/%zu webs renamed (%zu spilled)%s%s", (unsigned long long)lo, (unsigned long long)g->hi,
		      ren, webs, spilled, ren < webs ? ", stubs: " : "", ren < webs ? why : "");
	free(head); free(shead); free(bad); free(I);
}

// Register that holds guest x18 at the x18 site va, or -1 (stub). *done: the site already went to a spill stub.
static int x18_reg_at(struct ctx *c, uint64_t va, int *done) {
	struct rgn *g = find_rgn(c, va);
	*done = 0;
	if (!g) return -1;
	if (!g->done) decide(c, g);
	if (!g->rr) return -1;
	*done = g->act[(va - g->lo) / 4] != 0;
	return g->rr[(va - g->lo) / 4];
}

// ---- ET_EXEC rebasing -------------------------------------------------------------------------------------
// iOS keeps the low 4 GiB unmapped (__PAGEZERO, S10), where non-PIE executables are linked (0x400000), so an
// ET_EXEC becomes an ET_DYN linked at 0: every address field lxconv can see moves down by the original base B
// (headers, dynamic tags, symbols, dynamic relocations), and the absolute pointers in the image's data go into a
// PT_LX_RELR table the loader applies (lx_abi.h). Code needs nothing: the small code model addresses everything
// pc-relatively, and B is a multiple of 16 KiB, so :lo12: offsets stay. Pointers come from --emit-relocs
// relocations when the file has them; otherwise from a scan: an aligned 8-byte word in a data section whose value
// is a plausible address in the image (rb_plausible). The scan can mistake an integer for a pointer (and then
// corrupts it) or miss a pointer stored unaligned or as 32 bits (which then faults in __PAGEZERO when used).
// Pointers must lie outside code pages (signed, immutable on iOS): a code PT_LOAD that also holds data (GNU ld puts
// .rodata after .text in the R+X segment) is split at 16 KiB page bounds into R / R+X / R parts.

struct rb {
	uint64_t B, lo, hi, entry;              // base removed; image range [lo, hi] (original vaddrs)
	const uint8_t *in; size_t n; const Elf64_Ehdr *eh;
	const Elf64_Shdr *sh; int shnum; const char *shstr; size_t shstrsz;
	uint64_t *p; size_t np, capp;           // original vaddrs of pointer words, sorted
	uint64_t *dyn; size_t ndyn, capdyn;     // r_offsets of dynamic relocations (ld.so writes those), sorted
	uint64_t *relr; size_t nrelr;           // PT_LX_RELR contents (rebased addresses)
	uint64_t (*obj)[2]; size_t nobj, capobj; // data objects of sized symbols [start, end), sorted (rb_objects)
	struct rbx { int ph; uint64_t f, s; int front, back; } x[8]; int nx;  // code PT_LOADs: code pages [f, s)
	int add_phdr, extra;                    // PT_PHDR missing; program headers added
};

static const char *rb_name(const struct rb *r, const Elf64_Shdr *s) { return s->sh_name < r->shstrsz ? r->shstr + s->sh_name : ""; }
// Sections no program data points into.
static int rb_nonptr(const struct rb *r, const Elf64_Shdr *s) {
	switch (s->sh_type) {
	case SHT_DYNSYM: case SHT_STRTAB: case SHT_GNU_HASH: case SHT_HASH: case SHT_RELA: case SHT_REL: case SHT_NOTE:
	case SHT_GNU_versym: case SHT_GNU_verneed: case SHT_GNU_verdef: case 19 /* SHT_RELR */: return 1;
	}
	const char *nm = rb_name(r, s);
	return !strcmp(nm, ".eh_frame_hdr") || !strcmp(nm, ".eh_frame") || !strcmp(nm, ".interp") || !strcmp(nm, ".gcc_except_table");
}
// Allocated section holding address v (or ending at it, if no section contains it), or NULL.
static const Elf64_Shdr *rb_sec(const struct rb *r, uint64_t v) {
	const Elf64_Shdr *best = NULL;
	for (int i = 1; i < r->shnum; i++) {
		const Elf64_Shdr *s = &r->sh[i];
		if (!(s->sh_flags & SHF_ALLOC) || (s->sh_type == SHT_NOBITS && (s->sh_flags & SHF_TLS)) || v < s->sh_addr ||
		    v > s->sh_addr + s->sh_size) continue;
		if (!best || v < s->sh_addr + s->sh_size) best = s;
	}
	return best;
}
// w reads as a short NUL-padded string ("-EL", "\e[K").
static int text_byte(unsigned b) { return (b >= 0x20 && b != 0x7f) || b == '\t' || b == '\n' || b == '\r' || b == 033; }
static int ascii_word(uint64_t w) {
	int k = 0;
	for (; k < 8 && (w >> 8 * k & 0xff); k++) {
		unsigned b = w >> 8 * k & 0xff;
		if ((b < 0x20 || b > 0x7e) && b != '\t' && b != '\n' && b != 033) return 0;
	}
	return k >= 2 && (k == 8 || !(w >> 8 * k));
}
// Whether a data word w is a pointer into the image. Code targets must be function starts (symbols, FDEs, the
// entry point) or PLT entries; no target in symbol/string/hash/relocation/unwind tables or between sections; and an
// unaligned target that is not the start of a string, by a word that itself reads as a short string, is text
// (common in .rodata: "-EL", "\e[K", the "ONS" tail of "COLLECT_GCC_OPTIONS"), and an odd target must be text (cc1's
// uint16 table 0x0231 0x0242 read as 0x2420231).
static int rb_plausible(const struct ctx *c, const struct rb *r, uint64_t w) {
	if (w < r->lo || w > r->hi) return 0;
	const Elf64_Shdr *s = rb_sec(r, w);
	if (!s || rb_nonptr(r, s)) return 0;
	if (s->sh_flags & SHF_EXECINSTR)
		return has_start(c, w) || w == r->entry || (!strcmp(rb_name(r, s), ".plt") && !((w - s->sh_addr) & 15));
	if ((w & 7) && ascii_word(w)) {  // then only the start of a string: NUL before it, not at it
		const uint8_t *e, *b = va_ptr(r->in, r->n, r->eh, w - 1, &e);
		if (b && (*b || e - b < 2 || !b[1])) return 0;
	}
	if (w & 1) {  // odd: only into text (a string or a merged string's tail), else it is packed small integers
		const uint8_t *e, *b = va_ptr(r->in, r->n, r->eh, w - 1, &e);
		if (!b || !(*b == 0 || text_byte(*b))) return 0;
		for (b++; b < e && *b; b++)
			if (!text_byte(*b)) return 0;
	}
	return 1;
}
static void rb_add(uint64_t **v, size_t *n, size_t *cap, uint64_t a) {
	if (*n == *cap) { *cap = *cap ? 2 * *cap : 1024; *v = realloc(*v, *cap * sizeof **v); }
	(*v)[(*n)++] = a;
}
static int rb_is_dyn(const struct rb *r, uint64_t a) { return r->ndyn && bsearch(&a, r->dyn, r->ndyn, sizeof *r->dyn, cmp_u64); }
static void rb_sort(uint64_t *v, size_t *n) {
	if (!*n) return;
	qsort(v, *n, sizeof *v, cmp_u64);
	size_t k = 1;
	for (size_t i = 1; i < *n; i++) if (v[i] != v[k - 1]) v[k++] = v[i];
	*n = k;
}

// Column check: an array holds in each field of its element either pointers (and NULLs) in every element or in
// none, so a plausible word in a field that also holds many values that are neither 0, small nor plausible (more
// than half as many as plausible ones) is an integer that happens to look like an address (cc1's cl_options: two
// uint16, flags and flag_var_offset, packed into one word read 0x1ec0200 for an offset of 0x1ec; rebased, -O3 wrote
// past the end of global_options. cc1plus's ovl_op_info: tree_code, ovl_op_code and flags packed as 0x2180053, 35
// plausible against 33 not; rebased, init_operators failed an assertion at startup).
// Arrays are the data objects of sized symbols (.symtab, .dynsym: exact extents); the element size is the period
// of the word kinds (0, plausible, small, other), which must divide the object and explain 90% of its words.
// Small values (|w| < 64 KiB) are no evidence: a void * field may hold small integers and a few real pointers.
// shortcut: only objects with sized symbols (stripped binaries keep every plausible word: cl_options-like tables
// there are still corrupted), and a field that holds mostly large integers loses its few real pointers (tagged
// unions); emitted relocations (-Wl,-q) need no scan.
enum { RB_ZERO, RB_PTR, RB_OTHER, RB_SMALL, RB_DROP, RB_MAXS = 64, RB_ROWS = 8 };
static int cmp_obj(const void *a, const void *b) { return cmp_u64(a, b) ? cmp_u64(a, b) : cmp_u64((const uint64_t *)a + 1, (const uint64_t *)b + 1); }
static void rb_objects(struct rb *r) {
	for (int i = 1; i < r->shnum; i++) {
		const Elf64_Shdr *s = &r->sh[i];
		if ((s->sh_type != SHT_SYMTAB && s->sh_type != SHT_DYNSYM) || s->sh_offset + s->sh_size > r->n) continue;
		const Elf64_Sym *sy = (const Elf64_Sym *)(r->in + s->sh_offset);
		for (size_t k = 0; k < s->sh_size / sizeof *sy; k++) {
			unsigned sx = sy[k].st_shndx;
			if ((sy[k].st_info & 0xf) != 1 /* STT_OBJECT */ || sy[k].st_size < RB_ROWS * 8 || (sy[k].st_value & 7) ||
			    sx >= (unsigned)r->shnum || !(r->sh[sx].sh_flags & SHF_ALLOC) || (r->sh[sx].sh_flags & SHF_EXECINSTR)) continue;
			if (r->nobj == r->capobj) { r->capobj = r->capobj ? 2 * r->capobj : 512; r->obj = realloc(r->obj, r->capobj * sizeof *r->obj); }
			r->obj[r->nobj][0] = sy[k].st_value; r->obj[r->nobj++][1] = sy[k].st_value + sy[k].st_size;
		}
	}
	if (r->nobj) qsort(r->obj, r->nobj, sizeof *r->obj, cmp_obj);
	size_t m = 0;  // aliases (.symtab and .dynsym, weak and strong) once
	for (size_t i = 0; i < r->nobj; i++)
		if (!m || r->obj[i][0] != r->obj[m - 1][0] || r->obj[i][1] != r->obj[m - 1][1]) memcpy(r->obj[m++], r->obj[i], sizeof *r->obj);
	r->nobj = m;
}
// Kinds k[0..n) of one object: plausible words in integer fields become RB_DROP. Returns how many.
static size_t rb_drop_ints(uint8_t *k, size_t n) {
	size_t best = 0, drop = 0;
	double bestf = 0.9;
	for (size_t S = 1; S <= RB_MAXS && n >= RB_ROWS * S; S++) {
		if (n % S) continue;
		size_t same = 0;
		for (size_t j = 0; j + S < n; j++) same += k[j] == k[j + S];
		double f = (double)same / (double)(n - S);
		if (f > bestf + 0.02) { bestf = f; best = S; }  // ties go to the smaller size (multiples of it agree too)
	}
	for (size_t col = 0; best && col < best; col++) {
		size_t np = 0, no = 0;
		for (size_t j = col; j < n; j += best) np += k[j] == RB_PTR, no += k[j] == RB_OTHER;
		if (np && 2 * no > np)
			for (size_t j = col; j < n; j += best) if (k[j] == RB_PTR) k[j] = RB_DROP, drop++;
	}
	return drop;
}

// Scans the data sections i with cov[i] == want (all with cov NULL).
static void rb_scan_data(struct ctx *c, struct rb *r, const uint8_t *cov, int want) {
	for (int i = 1; i < r->shnum; i++) {
		const Elf64_Shdr *s = &r->sh[i];
		if ((cov && cov[i] != want) || !(s->sh_flags & SHF_ALLOC) || (s->sh_flags & SHF_EXECINSTR) || rb_nonptr(r, s) || s->sh_offset + s->sh_size > r->n ||
		    (s->sh_type != SHT_PROGBITS && s->sh_type != SHT_INIT_ARRAY && s->sh_type != SHT_FINI_ARRAY && s->sh_type != SHT_PREINIT_ARRAY))
			continue;
		uint64_t a0 = align_up(s->sh_addr, 8), se = s->sh_addr + s->sh_size;
		size_t n = a0 + 8 <= se ? (se - a0) / 8 : 0, drop = 0, shown = 0;
		const uint8_t *base = r->in + s->sh_offset + (a0 - s->sh_addr);
		uint8_t *k = malloc(n ? n : 1);
		for (size_t j = 0; j < n; j++) {
			uint64_t w; memcpy(&w, base + 8 * j, 8);
			k[j] = !w ? RB_ZERO : rb_plausible(c, r, w) ? RB_PTR : w + 0x10000 < 0x20000 ? RB_SMALL : RB_OTHER;
		}
		for (size_t o = 0; o < r->nobj; o++)
			if (r->obj[o][0] >= a0 && r->obj[o][1] <= se) drop += rb_drop_ints(k + (r->obj[o][0] - a0) / 8, (size_t)(r->obj[o][1] - r->obj[o][0]) / 8);
		for (size_t j = 0; j < n; j++) {
			uint64_t a = a0 + 8 * j, w;
			const uint8_t *e, *p;
			if (k[j] == RB_PTR && !rb_is_dyn(r, a) && (p = va_ptr(r->in, r->n, r->eh, a, &e)) && e - p >= 8)
				rb_add(&r->p, &r->np, &r->capp, a);
			else if (k[j] == RB_DROP && c->o->verbose && shown++ < 5)
				logf_(c, "rebase: 0x%llx: 0x%llx is an integer field of an array, not a pointer", (unsigned long long)a,
				      (unsigned long long)(memcpy(&w, base + 8 * j, 8), w));
		}
		if (drop && c->o->verbose) logf_(c, "rebase: %s: %zu plausible words in integer fields of arrays", rb_name(r, s), drop);
		free(k);
	}
}

// --emit-relocs: link-time relocations say exactly where pointers are, except in what the linker makes itself (.got).
// 1: the file has them (cov[i] = 1: section i has relocations); -1: one that cannot be rebased (an absolute address
// in code, or one narrower than 64 bits).
static int rb_emitted(struct ctx *c, struct rb *r, uint8_t *cov) {
	int have = 0, bad = 0;
	for (int i = 1; i < r->shnum; i++) {
		const Elf64_Shdr *s = &r->sh[i];
		if (s->sh_type != SHT_RELA || (s->sh_flags & SHF_ALLOC) || s->sh_info >= (unsigned)r->shnum ||
		    s->sh_offset + s->sh_size > r->n || !(r->sh[s->sh_info].sh_flags & SHF_ALLOC)) continue;
		int code = !!(r->sh[s->sh_info].sh_flags & SHF_EXECINSTR);
		const Elf64_Rela *ra = (const Elf64_Rela *)(r->in + s->sh_offset);
		have = cov[s->sh_info] = 1;
		for (size_t k = 0; k < s->sh_size / sizeof *ra; k++) {
			unsigned ty = ELF64_R_TYPE(ra[k].r_info);
			uint64_t a = ra[k].r_offset, w = 0;
			int sz = ty == R_AARCH64_ABS64 ? 8 : ty == R_AARCH64_ABS32 ? 4 : ty == R_AARCH64_ABS16 ? 2 : 0;
			const uint8_t *e, *p = va_ptr(r->in, r->n, r->eh, a, &e);
			if (sz && p && e - p >= sz) memcpy(&w, p, (size_t)sz);
			if (ty >= R_AARCH64_MOVW_UABS_G0 && ty <= R_AARCH64_MOVW_SABS_G2) w = r->lo;  // movz/movk of an absolute address
			else if (!sz || !p || w < r->lo || w > r->hi) continue;                         // not one, or not into the image
			if (sz == 8 && !code && !(a & 7)) { if (!rb_is_dyn(r, a)) rb_add(&r->p, &r->np, &r->capp, a); continue; }
			if (bad++ < 5) logf_(c, "rebase: absolute address the loader cannot relocate at 0x%llx (relocation type %u%s)",
			                     (unsigned long long)a, ty, code ? ", in code: -mcmodel=large?" : "");
		}
	}
	return bad ? -1 : have;
}

// Code built for the large code model (or hand-written asm) holds absolute addresses in code pages: literal-pool
// words loaded by `ldr xN, =sym` and movz/movk chains. Counts the plausible ones.
static size_t rb_code_abs(struct ctx *c, const struct rb *r) {
	size_t bad = 0;
	for (size_t ri = 0; ri < c->nxr; ri++) {
		const struct range *x = &c->xr[ri];
		for (uint64_t off = x->off; off + 4 <= x->end; off += 4) {
			uint64_t va = x->vaddr + (off - x->off), v = 0;
			uint32_t w; memcpy(&w, r->in + off, 4);
			int hit = 0;
			if ((w & 0xFF000000u) == 0x58000000u) {  // ldr xN, literal
				uint64_t t = va + (uint64_t)((int64_t)((uint64_t)(w >> 5 & 0x7ffff) << 45) >> 43);
				const uint8_t *e, *p = va_ptr(r->in, r->n, r->eh, t, &e);
				if (p && e - p >= 8) {
					memcpy(&v, p, 8);
					for (int k = 0; k < r->nx && !hit; k++) hit = t >= r->x[k].f && t < r->x[k].s && rb_plausible(c, r, v);
				}
			} else if ((w & 0x7F800000u) == 0x52800000u) {  // movz, then movk to the same register
				int rd = (int)(w & 31), len = 1;
				v = (uint64_t)(w >> 5 & 0xffff) << (16 * (w >> 21 & 3));
				for (uint64_t o2 = off + 4; o2 + 4 <= x->end && len < 4; o2 += 4, len++) {
					uint32_t k; memcpy(&k, r->in + o2, 4);
					if ((k & 0x7F800000u) != 0x72800000u || (int)(k & 31) != rd) break;
					int sh = 16 * (int)(k >> 21 & 3);
					v = (v & ~(0xffffull << sh)) | (uint64_t)(k >> 5 & 0xffff) << sh;
				}
				hit = len == 4 && rb_plausible(c, r, v);  // all four halfwords, as clang's large model does: shorter chains are constants
			}
			if (hit && bad++ < 5)
				logf_(c, "rebase: absolute address 0x%llx in code at 0x%llx (-mcmodel=large?)", (unsigned long long)v, (unsigned long long)va);
		}
	}
	return bad;
}

// Absolute (not pc-/data-relative) pointer encodings in .eh_frame CIEs. GCC and clang use pc-relative ones on aarch64.
static int rb_eh_abs(const struct rb *r) {
	for (int i = 1; i < r->shnum; i++) {
		const Elf64_Shdr *s = &r->sh[i];
		if (strcmp(rb_name(r, s), ".eh_frame") || s->sh_type != SHT_PROGBITS || s->sh_offset + s->sh_size > r->n) continue;
		const uint8_t *p = r->in + s->sh_offset, *end = p + s->sh_size;
		while (end - p >= 8) {
			uint32_t len, id;
			memcpy(&len, p, 4);
			if (!len) break;
			if (len == 0xffffffffu || len > (uint64_t)(end - p) - 4) return 1;
			const uint8_t *q = p + 8, *e = p + 4 + len;
			memcpy(&id, p + 4, 4);
			p = e;
			if (id || e - q < 2) continue;  // FDE
			int ver = *q++;
			const char *aug = (const char *)q;
			size_t al = strnlen(aug, (size_t)(e - q));
			uint64_t t;
			if (al == (size_t)(e - q) || aug[0] != 'z') continue;
			q += al + 1;
			if (!leb(&q, e, 0, &t) || !leb(&q, e, 1, &t)) return 1;
			if (ver == 1) q++; else if (!leb(&q, e, 0, &t)) return 1;
			if (!leb(&q, e, 0, &t)) return 1;
			for (const char *a = aug + 1; *a && q < e; a++) {
				if (*a == 'S' || *a == 'B' || *a == 'G') continue;
				if (*a != 'R' && *a != 'L' && *a != 'P') break;
				int enc = *q++;
				if (enc != 0xff && !(enc & 0x70)) return 1;
				if (*a != 'P') continue;
				int f = enc & 7;  // skip the personality pointer
				if (f == 1) { if (!leb(&q, e, 0, &t)) return 1; }
				else q += f == 2 ? 2 : f == 3 ? 4 : 8;
			}
		}
	}
	return 0;
}

static int dyn_is_addr(int64_t t) {
	switch (t) {
	case DT_PLTGOT: case DT_HASH: case DT_STRTAB: case DT_SYMTAB: case DT_RELA: case DT_INIT: case DT_FINI: case DT_REL:
	case DT_JMPREL: case DT_INIT_ARRAY: case DT_FINI_ARRAY: case DT_PREINIT_ARRAY: case DT_SYMTAB_SHNDX: case 36 /* DT_RELR */:
	case DT_VERSYM: case DT_VERDEF: case DT_VERNEED: return 1;
	}
	return t >= DT_ADDRRNGLO && t <= DT_ADDRRNGHI;
}

// Finds the pointers and decides the layout; 0 or -1 (reason logged).
static int rb_scan(struct ctx *c, struct rb *r, const uint8_t *in, size_t n, const Elf64_Ehdr *eh) {
	const Elf64_Phdr *ph = (const Elf64_Phdr *)(in + eh->e_phoff);
	*r = (struct rb){.in = in, .n = n, .eh = eh, .entry = eh->e_entry, .lo = ~0ull, .add_phdr = 1};
	// shortcut: needs section headers (to tell data from tables and code); sstrip'ed files are refused
	if (!eh->e_shoff || eh->e_shentsize != sizeof(Elf64_Shdr) || eh->e_shstrndx >= eh->e_shnum ||
	    eh->e_shoff + (uint64_t)eh->e_shnum * sizeof(Elf64_Shdr) > n) {
		logf_(c, "rebase: ET_EXEC without section headers");
		return -1;
	}
	r->sh = (const Elf64_Shdr *)(in + eh->e_shoff);
	r->shnum = eh->e_shnum;
	const Elf64_Shdr *ss = &r->sh[eh->e_shstrndx];
	if (ss->sh_offset + ss->sh_size <= n) { r->shstr = (const char *)in + ss->sh_offset; r->shstrsz = ss->sh_size; }
	if (r->shstrsz && r->shstr[r->shstrsz - 1]) r->shstrsz = 0;  // names must end inside the table
	for (int i = 0; i < eh->e_phnum; i++) {
		if (ph[i].p_type == PT_PHDR) r->add_phdr = 0;
		if (ph[i].p_type != PT_LOAD) continue;
		if (ph[i].p_vaddr < r->lo) r->lo = ph[i].p_vaddr;
		if (ph[i].p_vaddr + ph[i].p_memsz > r->hi) r->hi = ph[i].p_vaddr + ph[i].p_memsz;
	}
	if (r->lo < 0x10000 || r->lo > r->hi) { logf_(c, "rebase: ET_EXEC linked at 0x%llx", (unsigned long long)r->lo); return -1; }
	r->B = r->lo & ~(PAGE16K - 1);
	// Dynamic relocations: the types ld.so applies to a main program; their targets are its job.
	for (int i = 1; i < r->shnum; i++) {
		const Elf64_Shdr *s = &r->sh[i];
		if (!(s->sh_flags & SHF_ALLOC)) continue;
		if (s->sh_type == SHT_REL || s->sh_type == 19 /* SHT_RELR */ || (s->sh_type == SHT_RELA && s->sh_offset + s->sh_size > n)) {
			logf_(c, "rebase: unsupported dynamic relocation section %s", rb_name(r, s));
			return -1;
		}
		if (s->sh_type != SHT_RELA) continue;
		const Elf64_Rela *ra = (const Elf64_Rela *)(in + s->sh_offset);
		for (size_t k = 0; k < s->sh_size / sizeof *ra; k++) {
			unsigned ty = ELF64_R_TYPE(ra[k].r_info);
			if (!(ty == R_AARCH64_NONE || (ty == R_AARCH64_ABS64 && ELF64_R_SYM(ra[k].r_info)) || (ty >= R_AARCH64_COPY && ty <= R_AARCH64_IRELATIVE))) {
				logf_(c, "rebase: unsupported dynamic relocation type %u at 0x%llx", ty, (unsigned long long)ra[k].r_offset);
				return -1;
			}
			rb_add(&r->dyn, &r->ndyn, &r->capdyn, ra[k].r_offset);
		}
	}
	rb_sort(r->dyn, &r->ndyn);
	// Code pages per executable PT_LOAD: from its first to its last SHF_EXECINSTR section, in whole 16 KiB pages.
	for (int i = 0; i < eh->e_phnum; i++) {
		if (ph[i].p_type != PT_LOAD || !(ph[i].p_flags & PF_X)) continue;
		uint64_t v = ph[i].p_vaddr, ve = v + ph[i].p_memsz, xlo = ~0ull, xhi = 0;
		for (int k = 1; k < r->shnum; k++) {
			const Elf64_Shdr *s = &r->sh[k];
			if (!(s->sh_flags & SHF_EXECINSTR) || !(s->sh_flags & SHF_ALLOC) || s->sh_addr < v || s->sh_addr >= ve) continue;
			if (s->sh_addr < xlo) xlo = s->sh_addr;
			if (s->sh_addr + s->sh_size > xhi) xhi = s->sh_addr + s->sh_size;
		}
		if (xlo > xhi) { xlo = v; xhi = ve; }
		if (r->nx == 8) { logf_(c, "rebase: too many executable segments"); return -1; }
		uint64_t f = xlo & ~(PAGE16K - 1), s = align_up(xhi, PAGE16K);
		r->x[r->nx++] = (struct rbx){.ph = i, .f = f > v ? f : v, .s = s < ve ? s : ve};
	}
	// Pointers: from emitted relocations if any (the scan then only checks itself in -v), else the scan.
	rb_objects(r);
	uint8_t *cov = calloc((size_t)r->shnum, 1);
	int em = rb_emitted(c, r, cov);
	if (em < 0) { free(cov); return -1; }
	// Go data holds pointers the scan cannot tell from text or integers (string pointers into the unterminated
	// go:string.* blob, moduledata's etext): a scanned Go executable starts and dies on an unrelocated address.
	for (int i = 1; i < r->shnum && !em; i++)
		if (!strcmp(rb_name(r, &r->sh[i]), ".go.buildinfo")) {
			logf_(c, "rebase: non-PIE Go executable without relocations: build it with go build -buildmode=pie");
			free(cov);
			return -1;
		}
	const char *how = em ? "relocations" : "scan";
	if (em && c->o->verbose) {
		uint64_t *e = r->p; size_t ne = r->np;
		r->p = NULL; r->np = r->capp = 0;
		rb_scan_data(c, r, cov, 1);
		rb_sort(e, &ne); rb_sort(r->p, &r->np);
		size_t fp = 0, fn = 0, i = 0, j = 0;
		while (i < r->np || j < ne) {
			if (j == ne || (i < r->np && r->p[i] < e[j])) { if (fp++ < 10) logf_(c, "rebase: scan false positive at 0x%llx", (unsigned long long)r->p[i]); i++; }
			else if (i == r->np || e[j] < r->p[i]) { if (fn++ < 10) logf_(c, "rebase: scan missed 0x%llx", (unsigned long long)e[j]); j++; }
			else i++, j++;
		}
		logf_(c, "rebase: scan vs relocations: %zu pointers, %zu false positives, %zu missed", ne, fp, fn);
		free(r->p);
		r->p = e; r->np = r->capp = ne;
	}
	if (em) rb_scan_data(c, r, cov, 0);
	free(cov);
	if (!em) {
		rb_scan_data(c, r, NULL, 0);
		size_t k = rb_code_abs(c, r);
		if (k) {
			logf_(c, "rebase: %zu absolute addresses in code%s", k, c->o->allow_unsupported ? ", left as they are" : "");
			if (!c->o->allow_unsupported) return -1;
		}
		if (rb_eh_abs(r)) { logf_(c, "rebase: .eh_frame uses absolute pointer encodings"); return -1; }
	}
	rb_sort(r->p, &r->np);
	// Pointers in code pages cannot be relocated; the other parts of a code segment get their own PT_LOADs.
	size_t k = 0, incode = 0;
	for (size_t i = 0; i < r->np; i++) {
		int keep = 1;
		for (int j = 0; j < r->nx; j++) {
			const Elf64_Phdr *p = &ph[r->x[j].ph];
			uint64_t a = r->p[i];
			if (a < p->p_vaddr || a >= p->p_vaddr + p->p_memsz) continue;
			if (a < r->x[j].f) r->x[j].front = 1;
			else if (a >= r->x[j].s) r->x[j].back = 1;
			else {
				keep = 0;
				if (incode++ < 5) logf_(c, "rebase: pointer in a code page at 0x%llx", (unsigned long long)a);
			}
		}
		if (keep) r->p[k++] = r->p[i];
	}
	r->np = k;
	if (incode) {
		logf_(c, "rebase: %zu pointers in code pages (%s)%s", incode, how, c->o->allow_unsupported ? ", left as they are" : "");
		if (!c->o->allow_unsupported) return -1;
	}
	r->extra = r->add_phdr + (r->np > 0);
	for (int j = 0; j < r->nx; j++) r->extra += r->x[j].front + r->x[j].back;
	// PT_LX_RELR (lx_abi.h): never more words than pointers.
	r->relr = malloc((r->np ? r->np : 1) * sizeof *r->relr);
	for (size_t i = 0; i < r->np;) {
		uint64_t at = r->p[i++] - r->B;
		r->relr[r->nrelr++] = at;
		at += 8;
		for (uint64_t bm = 1; bm;) {
			bm = 0;
			while (i < r->np && r->p[i] - r->B - at < 63 * 8) bm |= 1ull << ((r->p[i++] - r->B - at) / 8);
			if (bm) { r->relr[r->nrelr++] = bm << 1 | 1; at += 63 * 8; }
		}
	}
	if (c->o->verbose)
		logf_(c, "rebase: base 0x%llx, %zu pointers (%s), %zu relr words", (unsigned long long)r->B, r->np, how, r->nrelr);
	return 0;
}

// Moves every address field of the output image o down by B and stores the pointers rebased.
static void rb_apply(const struct rb *r, uint8_t *o, Elf64_Phdr *np, int nph) {
	uint64_t B = r->B;
	Elf64_Ehdr *oe = (Elf64_Ehdr *)o;
	oe->e_type = ET_DYN;
	oe->e_entry -= B;
	for (int i = 0; i < nph; i++) {
		if (np[i].p_type == PT_GNU_STACK) continue;
		if (np[i].p_vaddr >= B) np[i].p_vaddr -= B;
		if (np[i].p_paddr >= B) np[i].p_paddr -= B;
	}
	Elf64_Shdr *sh = (Elf64_Shdr *)(o + oe->e_shoff);
	for (int i = 1; i < r->shnum; i++) {
		Elf64_Shdr *s = &sh[i];
		if ((s->sh_flags & SHF_ALLOC) && s->sh_addr >= B) s->sh_addr -= B;
		if (s->sh_offset + s->sh_size > r->n) continue;
		uint8_t *d = o + s->sh_offset;
		if (s->sh_type == SHT_DYNAMIC) {
			for (Elf64_Dyn *y = (Elf64_Dyn *)d; (uint8_t *)(y + 1) <= d + s->sh_size && y->d_tag != DT_NULL; y++)
				if (dyn_is_addr(y->d_tag) && y->d_un.d_ptr >= B) y->d_un.d_ptr -= B;
		} else if (s->sh_type == SHT_SYMTAB || s->sh_type == SHT_DYNSYM) {
			// undefined ones too: a nonzero value is a canonical PLT entry (non-PIC code took the function's
			// address), which ld.so binds the other modules' references to
			for (Elf64_Sym *y = (Elf64_Sym *)d; (uint8_t *)(y + 1) <= d + s->sh_size; y++)
				if (y->st_shndx < SHN_LORESERVE && ELF64_ST_TYPE(y->st_info) != STT_TLS && y->st_value >= B)
					y->st_value -= B;
		} else if (s->sh_type == SHT_RELA && (s->sh_flags & SHF_ALLOC)) {
			for (Elf64_Rela *y = (Elf64_Rela *)d; (uint8_t *)(y + 1) <= d + s->sh_size; y++) {
				unsigned ty = ELF64_R_TYPE(y->r_info);
				y->r_offset -= B;
				if (ty == R_AARCH64_RELATIVE || ty == R_AARCH64_IRELATIVE) y->r_addend -= (int64_t)B;
			}
		}
	}
	for (size_t i = 0; i < r->np; i++) {
		const uint8_t *e, *p = va_ptr(r->in, r->n, r->eh, r->p[i], &e);  // in file: the scan read it there
		uint64_t w;
		memcpy(&w, o + (p - r->in), 8);
		w -= B;
		memcpy(o + (p - r->in), &w, 8);
	}
}

// Stripped binaries have no $d symbols, and hand-written assembly keeps constant tables in .text (GnuTLS's SHA
// round constants): a word there that looks like a site must stay as it is. A table is outside every known function
// and random words often do not decode, which neighbouring instructions always do (0 is padding).
// shortcut: a table of words that all decode is still patched; a real site in assembly without unwind information
// is left alone only if undecodable words are on both sides of it, or four on one (16 words each way).
static int in_table(struct ctx *c, uint64_t va) {
	if (find_rgn(c, va)) return 0;
	int bad[2] = {0, 0};
	for (int side = 0; side < 2; side++)
		for (uint64_t k = 1; k <= 16; k++) {
			uint64_t a = side ? va + 4 * k : va - 4 * k;
			if (!code_at(c, a, 4)) break;
			uint32_t w = word_at(c, a);
			cs_insn *in;
			if (!w) continue;
			size_t got = cs_disasm(c->csn, (const uint8_t *)&w, 4, a, 1, &in);
			if (got) cs_free(in, got);
			else bad[side]++;
		}
	return (bad[0] && bad[1]) || bad[0] >= 4 || bad[1] >= 4;
}

// hole: place the new segment in the vaddr gap after the last executable PT_LOAD instead of after vend.
static int convert(const uint8_t *in, size_t n, const struct lxconv_opts *opts, uint8_t **out, size_t *outn,
                   struct lxconv_stats *stats, int hole) {
	struct lxconv_stats st0;
	struct ctx c = {.o = opts, .st = stats ? stats : &st0};
	memset(c.st, 0, sizeof *c.st);
	const Elf64_Ehdr *eh = (const Elf64_Ehdr *)in;
	if (n < sizeof *eh || memcmp(eh->e_ident, ELFMAG, SELFMAG) || eh->e_ident[EI_CLASS] != ELFCLASS64 ||
	    eh->e_ident[EI_DATA] != ELFDATA2LSB || eh->e_machine != EM_AARCH64 ||
	    (eh->e_type != ET_EXEC && eh->e_type != ET_DYN) || eh->e_phentsize != sizeof(Elf64_Phdr) ||
	    eh->e_phoff + (uint64_t)eh->e_phnum * sizeof(Elf64_Phdr) > n) {
		logf_(&c, "not an aarch64 ELF64 executable or shared object");
		return -1;
	}
	const Elf64_Phdr *ph = (const Elf64_Phdr *)(in + eh->e_phoff);
	uint64_t vend = 0;
	for (int i = 0; i < eh->e_phnum; i++) {
		if (ph[i].p_type != PT_LOAD) continue;
		if (ph[i].p_vaddr + ph[i].p_memsz > vend) vend = ph[i].p_vaddr + ph[i].p_memsz;
		// S8: only firmware blobs (bl31, EFI stubs) violate this, so refuse rather than relayout.
		if ((ph[i].p_offset - ph[i].p_vaddr) % PAGE16K) {
			logf_(&c, "PT_LOAD at 0x%llx: offset not congruent to vaddr mod 16 KiB; cannot be mapped with 16 KiB pages",
			      (unsigned long long)ph[i].p_vaddr);
			return -1;
		}
	}

	// New segment: [program headers (phnum+1)] [stubs], at the next 16K boundary in file and memory.
	// Loaders find program headers as load_base + e_phoff (musl's ldso does this for itself), so the new
	// segment must keep vaddr - offset equal to that of the first PT_LOAD.
	// shortcut: the file is zero-padded up to the new offset (grows by roughly the bss size); upgrade by placing
	// the segment in a file hole or by moving bss if output size matters.
	uint64_t delta = 0;
	for (int i = 0; i < eh->e_phnum; i++)
		if (ph[i].p_type == PT_LOAD) { delta = ph[i].p_vaddr - ph[i].p_offset; break; }
	uint64_t new_vaddr = align_up(vend, PAGE16K);
	if (align_up(n, PAGE16K) + delta > new_vaddr) new_vaddr = align_up(n, PAGE16K) + delta;
	uint64_t new_off = new_vaddr - delta, hole_end = 0;
	if (hole) {
		// A huge bss (scudo: 512 MiB) puts vend out of branch range of the code. Use the 16K-page gap between the
		// last executable PT_LOAD and the next one; the file offset only needs to be congruent mod 16 KiB, which
		// loaders that locate phdrs per segment (musl map_library, lxk, harness) accept. ld.so itself (base +
		// e_phoff) never takes this path unless it has such a bss.
		uint64_t xend = 0;
		for (int i = 0; i < eh->e_phnum; i++)
			if (ph[i].p_type == PT_LOAD && (ph[i].p_flags & PF_X) && ph[i].p_vaddr + ph[i].p_memsz > xend)
				xend = ph[i].p_vaddr + ph[i].p_memsz;
		if (new_vaddr - xend < B_RANGE) return -2;  // code can reach stubs after vend (via islands): usual layout
		new_vaddr = align_up(xend, PAGE16K);
		hole_end = UINT64_MAX;
		for (int i = 0; i < eh->e_phnum; i++)
			if (ph[i].p_type == PT_LOAD && ph[i].p_vaddr >= xend && (ph[i].p_vaddr & ~(PAGE16K - 1)) < hole_end)
				hole_end = ph[i].p_vaddr & ~(PAGE16K - 1);
		if (hole_end == UINT64_MAX || hole_end <= new_vaddr) return -2;
		new_off = align_up(n, PAGE16K);
	}

	if (cs_open(CS_ARCH_ARM64, CS_MODE_ARM, &c.cs) != CS_ERR_OK) { logf_(&c, "capstone init failed"); return -1; }
	cs_option(c.cs, CS_OPT_DETAIL, CS_OPT_ON);
	if (cs_open(CS_ARCH_ARM64, CS_MODE_ARM, &c.csn) != CS_ERR_OK) { logf_(&c, "capstone init failed"); return -1; }

	uint8_t *o = malloc(n);  // grows later
	memcpy(o, in, n);
	struct range r[256];
	size_t nr = exec_ranges(in, n, eh, r, 256);
	struct drange *dr; size_t ndr = data_ranges(in, n, eh, &dr);
	cs_insn *insn = cs_malloc(c.cs);
	c.in = in; c.out = o; c.xr = r; c.nxr = nr; c.dr = dr; c.ndr = ndr;
	func_regions(&c, in, n, eh);
	struct rb rb = {0};
	if (eh->e_type == ET_EXEC && rb_scan(&c, &rb, in, n, eh)) c.failed = 1;
	int nph = eh->e_phnum + 1 + rb.extra;
	size_t phsz = (size_t)nph * sizeof(Elf64_Phdr);
	c.stub_base = new_vaddr + align_up(phsz, 16);
	// Direct branches into a function region from outside it: mark it called; keep those not to a start (cold parts).
	size_t capxe = 0;
	for (size_t ri = 0; ri < nr && c.nrg; ri++)
		for (uint64_t off = r[ri].off; off + 4 <= r[ri].end; off += 4) {
			uint64_t va = r[ri].vaddr + (off - r[ri].off), to;
			uint32_t w; memcpy(&w, in + off, 4);
			if (!direct_target(w, va, &to)) continue;
			struct rgn *g = find_rgn(&c, to);
			if (!g) continue;
			int inside = va >= g->lo && va < g->hi;
			if (!inside || (w & 0xFC000000u) == 0x94000000u) g->called = 1;  // a bl from inside: recursion
			if (inside || has_start(&c, to)) continue;
			if (c.nxe == capxe) { capxe = capxe ? 2 * capxe : 256; c.xe = realloc(c.xe, capxe * sizeof *c.xe); }
			c.xe[c.nxe++] = (struct edge){to, va};
		}
	if (c.nxe) qsort(c.xe, c.nxe, sizeof *c.xe, cmp_edge);

	uint64_t *slot = NULL, run[8]; size_t nslot = 0, capslot = 0; int nrun = 0, after_uncond = 0;
	for (size_t ri = 0; ri < nr && !c.failed; ri++) {
		nrun = 0; after_uncond = 0;
		for (uint64_t off = r[ri].off; off + 4 <= r[ri].end; off += 4) {
			uint64_t va = r[ri].vaddr + (off - r[ri].off);
			int isdata = 0;
			for (size_t d = 0; d < ndr && !isdata; d++) isdata = va >= dr[d].lo && va < dr[d].hi;
			if (isdata) continue;
			uint32_t w; memcpy(&w, in + off, 4);
			c.st->scanned_insns++;
			if (!ndr && (w == 0xD4000001u || (w & 0xFFDFFFE0u) == 0xD51BD040u || (w & 31) == 18 || ((w >> 5) & 31) == 18 ||
			             ((w >> 10) & 31) == 18 || ((w >> 16) & 31) == 18) && in_table(&c, va)) continue;
			// Island slots: nop padding after an unconditional branch/return, up to an 8-byte boundary
			// (function/loop alignment). Never executed, never a branch target. [VERIFY: breaks with
			// -fpatchable-function-entry, whose entry nops follow the previous function's ret]
			if (w == 0xD503201Fu && after_uncond) {
				if (nrun < 8) run[nrun++] = va;
			} else {
				if (nrun && !(va & 7))
					for (int k = 0; k < nrun; k++) {
						if (nslot == capslot) { capslot = capslot ? 2 * capslot : 4096; slot = realloc(slot, capslot * sizeof *slot); }
						slot[nslot++] = run[k];
					}
				nrun = 0;
				after_uncond = (w & 0xFC000000u) == 0x14000000u || (w & 0xFFFFFC1Fu) == 0xD61F0000u ||
				               (w & 0xFFFFFC1Fu) == 0xD65F0000u;
			}
			uint64_t stub = pc_of(&c);
			int handled = 0;
			c.spfix = 0;
			if (w == 0xD4000001u) {
				c.spfix = sp_fix_at(&c, va, 0, 1);
				stub_svc(&c, va + 4); c.st->svc++; handled = 1;
			} else if ((w & 0xFFFFFFE0u) == 0xD53BD040u) {
				int d = (int)(w & 31), dn, x = d == 18 ? x18_reg_at(&c, va, &dn) : -1;
				stub = pc_of(&c);  // deciding may have emitted spill stubs
				c.spfix = sp_fix_at(&c, va, 0, 0);
				stub_mrs_tp(&c, x >= 0 ? x : d, va + 4); c.st->mrs_tp++; handled = 1;
			} else if ((w & 0xFFFFFFE0u) == 0xD51BD040u) {
				int d = (int)(w & 31), dn, x = d == 18 ? x18_reg_at(&c, va, &dn) : -1;
				stub = pc_of(&c);  // deciding may have emitted spill stubs
				c.spfix = sp_fix_at(&c, va, 0, 0);
				stub_msr_tp(&c, x >= 0 ? x : d, va + 4); c.st->msr_tp++; handled = 1;
			} else if (((w & 31) == 18 || ((w >> 5) & 31) == 18 || ((w >> 10) & 31) == 18 || ((w >> 16) & 31) == 18)) {
				const uint8_t *p = in + off; size_t sz = 4; uint64_t a = va;
				if (!cs_disasm_iter(c.cs, &p, &sz, &a, insn) || !insn_uses_x18(insn)) continue;
				int dn, x = x18_reg_at(&c, va, &dn), f;
				if (dn) continue;  // spill stub
				size_t mark = c.nstub;
				stub = pc_of(&c);  // deciding may have emitted spill stubs
				if (x >= 0) {  // renamed in place, no stub (decide checked every operand)
					if ((f = x18_fields(&c, w, va, insn, x)) < 0) { logf_(&c, "x18 rename failed at 0x%llx", (unsigned long long)va); c.failed = 1; continue; }
					uint32_t nw = set_fields(w, f, x); memcpy(o + off, &nw, 4);
					c.st->x18_renamed++;
				} else if ((c.spfix = sp_fix_at(&c, va, 0, 0)), stub_x18(&c, w, va, insn)) {
					handled = 1;
				} else {
					c.nstub = mark;
					c.st->unsupported++;
					logf_(&c, "%s x18 site at 0x%llx: %s %s", opts->allow_unsupported ? "left as is" : "unsupported",
					      (unsigned long long)va, insn->mnemonic, insn->op_str);
					if (!opts->allow_unsupported) c.failed = 1;
				}
			}
			c.spfix = 0;
			if (handled) {
				if (b_ok(va, stub)) { uint32_t bw = enc_b(va, stub); memcpy(o + off, &bw, 4); }
				else add_fix(&c, va, stub);
			}
		}
	}
	cs_free(insn, 1);
	cs_close(&c.cs);
	cs_close(&c.csn);
	for (size_t i = 0; i < c.nrg; i++) { free(c.rg[i].rr); free(c.rg[i].act); free(c.rg[i].spm); }
	for (size_t i = 0; i < c.nsg; i++) free(c.sg[i].spm);
	free(dr); free(c.rg); free(c.starts); free(c.xe); free(c.sg);

	// Resolve far branches: from -> island (one slot, `b to`) -> to. Slots are in ascending vaddr order.
	size_t used_from = 0;
	char *used = calloc(nslot ? nslot : 1, 1);
	for (size_t i = 0; i < c.nfix && !c.failed; i++) {
		uint64_t from = c.fix[i].from, to = c.fix[i].to;
		uint64_t lo = (from > to ? from : to) - B_RANGE + 4, hi = (from < to ? from : to) + B_RANGE;
		size_t a = 0, b = nslot;
		while (a < b) { size_t m = (a + b) / 2; if (slot[m] < lo) a = m + 1; else b = m; }
		if (a < used_from) a = used_from;  // shortcut: first-fit from the left; fine while islands are plentiful
		while (a < nslot && slot[a] < hi && (used[a] || !b_ok(from, slot[a]) || !b_ok(slot[a], to))) a++;
		if (a >= nslot || slot[a] >= hi) {
			logf_(&c, "no island within range for branch 0x%llx -> 0x%llx", (unsigned long long)from, (unsigned long long)to);
			c.failed = 1;
			break;
		}
		used[a] = 1;
		while (used_from < nslot && used[used_from]) used_from++;
		uint32_t w1 = enc_b(from, slot[a]), w2 = enc_b(slot[a], to);
		for (size_t ri = 0; ri < nr; ri++) {  // write the island word into the file image
			if (slot[a] >= r[ri].vaddr && slot[a] < r[ri].vaddr + (r[ri].end - r[ri].off))
				memcpy(o + r[ri].off + (slot[a] - r[ri].vaddr), &w2, 4);
			if (from >= r[ri].vaddr && from < r[ri].vaddr + (r[ri].end - r[ri].off))
				memcpy(o + r[ri].off + (from - r[ri].vaddr), &w1, 4);
		}
		if (from >= c.stub_base) c.stub[(from - c.stub_base) / 4] = w1;
		c.st->islands++;
	}
	free(used); free(slot); free(c.fix);
	free(rb.dyn); free(rb.obj);
	if (c.failed) { free(o); free(c.stub); free(rb.p); free(rb.relr); return -1; }

	// Assemble the new segment: [program headers] [stubs] [PT_LX_RELR words].
	uint64_t relr_at = align_up((c.stub_base - new_vaddr) + 4 * c.nstub, 8);
	uint64_t seg_size = rb.nrelr ? relr_at + 8 * rb.nrelr : (c.stub_base - new_vaddr) + 4 * c.nstub;
	if (hole && new_vaddr + seg_size > hole_end) { free(o); free(c.stub); free(rb.p); free(rb.relr); return -2; }
	size_t total = (size_t)(new_off + seg_size);
	o = realloc(o, total);
	memset(o + n, 0, total - n);
	Elf64_Ehdr *oe = (Elf64_Ehdr *)o;
	Elf64_Phdr *np = (Elf64_Phdr *)(o + new_off);
	int k = 0;
	if (rb.add_phdr) np[k++] = (Elf64_Phdr){.p_type = PT_PHDR, .p_flags = PF_R, .p_align = 8};
	for (int i = 0; i < eh->e_phnum; i++) {
		Elf64_Phdr p = ph[i];
		int j = 0;
		while (j < rb.nx && rb.x[j].ph != i) j++;
		if (j < rb.nx && (rb.x[j].front || rb.x[j].back)) {  // code segment split: R part / R+X part / R part
			uint64_t cut[4] = {p.p_vaddr, rb.x[j].front ? rb.x[j].f : p.p_vaddr, rb.x[j].back ? rb.x[j].s : p.p_vaddr + p.p_memsz,
			                   p.p_vaddr + p.p_memsz};
			for (int part = 0; part < 3; part++) {
				if (cut[part + 1] <= cut[part]) continue;
				uint64_t d = cut[part] - p.p_vaddr, fs = p.p_filesz > d ? p.p_filesz - d : 0, ms = cut[part + 1] - cut[part];
				np[k++] = (Elf64_Phdr){.p_type = PT_LOAD, .p_flags = part == 1 ? p.p_flags : p.p_flags & ~PF_X,
				                       .p_offset = p.p_offset + d, .p_vaddr = cut[part], .p_paddr = p.p_paddr + d,
				                       .p_filesz = fs < ms ? fs : ms, .p_memsz = ms, .p_align = p.p_align};
			}
			continue;
		}
		np[k++] = p;
	}
	np[k++] = (Elf64_Phdr){.p_type = PT_LOAD, .p_flags = PF_R | PF_X, .p_offset = new_off, .p_vaddr = new_vaddr,
	                       .p_paddr = new_vaddr, .p_filesz = seg_size, .p_memsz = seg_size, .p_align = PAGE16K};
	for (int j = 0; j < k - 1; j++)  // hole: insert before the first higher PT_LOAD (LOADs stay sorted by vaddr)
		if (np[j].p_type == PT_LOAD && np[j].p_vaddr > new_vaddr) {
			Elf64_Phdr t = np[k - 1];
			memmove(np + j + 1, np + j, (size_t)(k - 1 - j) * sizeof *np);
			np[j] = t;
			break;
		}
	if (rb.nrelr) {
		np[k++] = (Elf64_Phdr){.p_type = PT_LX_RELR, .p_flags = PF_R, .p_offset = new_off + relr_at, .p_vaddr = new_vaddr + relr_at,
		                       .p_paddr = new_vaddr + relr_at, .p_filesz = 8 * rb.nrelr, .p_memsz = 8 * rb.nrelr, .p_align = 8};
		memcpy(o + new_off + relr_at, rb.relr, 8 * rb.nrelr);
	}
	for (int i = 0; i < k; i++)
		if (np[i].p_type == PT_PHDR) {
			np[i].p_offset = new_off; np[i].p_vaddr = np[i].p_paddr = new_vaddr;
			np[i].p_filesz = np[i].p_memsz = phsz;
		}
	memcpy(o + new_off + (c.stub_base - new_vaddr), c.stub, 4 * c.nstub);
	oe->e_phoff = new_off;
	oe->e_phnum = (Elf64_Half)nph;
	if (k != nph) abort();
	if (rb.B) rb_apply(&rb, o, np, nph);
	free(c.stub);
	c.st->stub_vaddr = c.stub_base - rb.B;
	c.st->stub_size = 4 * c.nstub;
	c.st->rebase_from = rb.B;
	c.st->rebase_ptrs = rb.np;
	free(rb.p); free(rb.relr);
	*out = o;
	*outn = total;
	return 0;
}

void lxconv_cache_key(const uint8_t *in, size_t n, const struct lxconv_opts *opts, char out[65]) {
	uint8_t h[32], buf[32 + 16];
	lx_sha256(in, n, buf);
	uint32_t meta[4] = {LXCONV_VERSION, LX_ABI_VERSION, (uint32_t)opts->target, (uint32_t)opts->allow_unsupported};
	memcpy(buf + 32, meta, sizeof meta);
	lx_sha256(buf, sizeof buf, h);
	for (int i = 0; i < 32; i++) snprintf(out + 2 * i, 3, "%02x", h[i]);
}

int lxconv_convert(const uint8_t *in, size_t n, const struct lxconv_opts *opts, uint8_t **out, size_t *outn,
                   struct lxconv_stats *stats) {
	int r = convert(in, n, opts, out, outn, stats, 1);  // -2: no hole needed or it is too small
	return r == -2 ? convert(in, n, opts, out, outn, stats, 0) : r;
}

// ---- JIT output (lxk JIT mode, docs/JIT.md §3.2) ------------------------------------------------------------

int lxconv_patch_jit(uint32_t *rw, uint64_t va, size_t n, struct lxconv_stubpool *p) {
	if (!b_ok(va, p->va) || !b_ok(va, p->va + 4 * p->cap) || !b_ok(va + 4 * n, p->va) || !b_ok(va + 4 * n, p->va + 4 * p->cap))
		return -1;
	struct lxconv_opts o = {.target = p->target};
	uint32_t buf[16];
	struct ctx c = {.o = &o, .stub = buf, .capstub = 16};  // never grows: no allocation (called from fault handlers)
	int k = 0;
	for (size_t i = 0; i < n; i++) {
		uint32_t w = rw[i];
		int kind = w == 0xD4000001u ? 1 : (w & 0xFFFFFFE0u) == 0xD53BD040u ? 2 : (w & 0xFFFFFFE0u) == 0xD51BD040u ? 3 : 0;
		if (!kind) continue;
		uint64_t site = va + 4 * i, mask = p->nkeys - 1, h = ((site >> 2) * 0x9E3779B97F4A7C15ull >> 32) & mask;
		while (p->keys[h].site && !(p->keys[h].site == site && p->keys[h].word == w)) h = (h + 1) & mask;
		if (!p->keys[h].site) {  // a new stub; a site rewritten with the same word reuses its old one
			if (p->used + 16 > p->cap || 2 * (p->nfilled + 1) > p->nkeys) return -1;
			c.stub_base = p->va + 4 * p->used;
			c.nstub = 0;
			if (kind == 1) stub_svc(&c, site + 4);
			else if (kind == 2) stub_mrs_tp(&c, (int)(w & 31), site + 4);
			else stub_msr_tp(&c, (int)(w & 31), site + 4);
			if (c.nfix) { free(c.fix); return -1; }  // not reached: the range check above
			memcpy(p->rw + p->used, buf, 4 * c.nstub);
			p->keys[h].site = site; p->keys[h].word = w; p->keys[h].at = (uint32_t)p->used;
			p->used += c.nstub;
			p->nfilled++;
		}
		rw[i] = enc_b(site, p->va + 4 * p->keys[h].at);
		k++;
	}
	return k;
}

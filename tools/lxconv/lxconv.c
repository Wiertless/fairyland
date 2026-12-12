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
#define B_RANGE (128ull << 20)

static uint64_t align_up(uint64_t v, uint64_t a) { return (v + a - 1) & ~(a - 1); }

struct ctx {
	const struct lxconv_opts *o;
	struct lxconv_stats *st;
	csh cs;
	uint32_t *stub;     // stub words
	size_t nstub, capstub;
	uint64_t stub_base; // vaddr of stub[0]
	int failed;
	struct fix { uint64_t from, to; } *fix;  // branches out of ±128 MiB, resolved through islands
	size_t nfix, capfix;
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
static void e_push2(struct ctx *c, int a, int b) { emit(c, 0xA9800000u | (0x7eu << 15) | (uint32_t)b << 10 | 31u << 5 | (uint32_t)a); } // stp a,b,[sp,#-16]!
static void e_pop2(struct ctx *c, int a, int b) { emit(c, 0xA8C00000u | (2u << 15) | (uint32_t)b << 10 | 31u << 5 | (uint32_t)a); }   // ldp a,b,[sp],#16
static void e_push1(struct ctx *c, int a) { emit(c, 0xF8000C00u | (0x1f0u << 12) | 31u << 5 | (uint32_t)a); }  // str a,[sp,#-16]!
static void e_pop1(struct ctx *c, int a) { emit(c, 0xF8400400u | (0x10u << 12) | 31u << 5 | (uint32_t)a); }   // ldr a,[sp],#16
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
	// Generic: run I with x18 renamed to U, x18's value loaded from / stored back to lx_thread. If the base
	// register (Rn, bits 5-9) is sp, it becomes V = the guest's sp (we pushed 32 bytes); a pre/post-index writeback
	// to sp becomes a separate sp adjust outside the push/pop (pre-index before it, so its store can't hit our save
	// area).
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
		if (!in->detail->arm64.writeback) {
		} else if ((w & 0x3A000000u) == 0x28000000u) {             // ldp/stp (imm7, scaled)
			int64_t imm = (int64_t)((w >> 15) & 0x7f) << 57 >> 57;
			int sh = (w >> 26) & 1 ? 2 + (int)(w >> 30) : 2 + (int)((w >> 31) & 1);  // simd: 4/8/16; int: 4/8
			imm *= (int64_t)1 << sh;
			if (((w >> 23) & 3) == 1) post = imm; else if (((w >> 23) & 3) == 3) pre = imm; else return 0;
		} else if ((w & 0x3B200000u) == 0x38000000u && ((w >> 10) & 1)) {  // ldr/str imm9 pre/post
			int64_t imm = (int64_t)((w >> 12) & 0x1ff) << 55 >> 55;
			if (((w >> 11) & 1)) pre = imm; else post = imm;
		} else return 0;
		if (pre > 4000 || pre < -4000 || post > 4095 || post < -4095) return 0;
		w2 = (w & ~(31u << bsh)) | (uint32_t)v << bsh;
		size_t k = cs_disasm(c->cs, (const uint8_t *)&w2, 4, site, 1, &in2);
		if (k != 1) { if (k) cs_free(in2, k); return 0; }
		probe = in2;
	}
	int fields = x18_fields(c, w2, site, probe, u);
	if (in2) cs_free(in2, 1);
	if (fields < 0) return 0;
	if (pre) emit(c, (pre < 0 ? 0xD10003FFu : 0x910003FFu) | (uint32_t)(pre < 0 ? -pre : pre) << 10);  // sub/add sp, sp, #|pre|
	emit(c, 0xA9800000u | (0x7cu << 15) | (uint32_t)u << 10 | 31u << 5 | (uint32_t)t);  // stp t, u, [sp, #-32]!
	e_str_x(c, v, 31, 16);
	e_locate(c, t);
	e_ldr_x(c, u, t, LX_THREAD_X18);
	if (spbase) e_add_imm(c, v, 31, (uint32_t)(32 - pre));  // V+pre (I's own offset) == the adjusted sp
	emit(c, set_fields(w2, fields, u));
	e_str_x(c, u, t, LX_THREAD_X18);  // unconditional: rewriting an unchanged value is harmless
	e_ldr_x(c, v, 31, 16);
	emit(c, 0xA8C00000u | (4u << 15) | (uint32_t)u << 10 | 31u << 5 | (uint32_t)t);  // ldp t, u, [sp], #32
	if (post) emit(c, (post < 0 ? 0xD10003FFu : 0x910003FFu) | (uint32_t)(post < 0 ? -post : post) << 10);
	e_b(c, ret);
	c->st->x18++;
	return 1;
}

static int insn_uses_x18(const cs_insn *in) { return uses_reg(in->op_str, 18); }

// ---- ELF --------------------------------------------------------------------------------------------------

struct range { uint64_t off, end, vaddr; };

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
struct drange { uint64_t lo, hi; };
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

int lxconv_convert(const uint8_t *in, size_t n, const struct lxconv_opts *opts, uint8_t **out, size_t *outn,
                   struct lxconv_stats *stats) {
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
	uint64_t new_off = new_vaddr - delta;
	size_t phsz = (size_t)(eh->e_phnum + 1) * sizeof(Elf64_Phdr);
	c.stub_base = new_vaddr + align_up(phsz, 16);

	if (cs_open(CS_ARCH_ARM64, CS_MODE_ARM, &c.cs) != CS_ERR_OK) { logf_(&c, "capstone init failed"); return -1; }
	cs_option(c.cs, CS_OPT_DETAIL, CS_OPT_ON);

	uint8_t *o = malloc(n);  // grows later
	memcpy(o, in, n);
	struct range r[256];
	size_t nr = exec_ranges(in, n, eh, r, 256);
	struct drange *dr; size_t ndr = data_ranges(in, n, eh, &dr);
	cs_insn *insn = cs_malloc(c.cs);

	uint64_t *slot = NULL, run[8]; size_t nslot = 0, capslot = 0; int nrun = 0, after_uncond = 0;
	for (size_t ri = 0; ri < nr; ri++) {
		nrun = 0; after_uncond = 0;
		for (uint64_t off = r[ri].off; off + 4 <= r[ri].end; off += 4) {
			uint64_t va = r[ri].vaddr + (off - r[ri].off);
			int isdata = 0;
			for (size_t d = 0; d < ndr && !isdata; d++) isdata = va >= dr[d].lo && va < dr[d].hi;
			if (isdata) continue;
			uint32_t w; memcpy(&w, in + off, 4);
			c.st->scanned_insns++;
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
			if (w == 0xD4000001u) {
				stub_svc(&c, va + 4); c.st->svc++; handled = 1;
			} else if ((w & 0xFFFFFFE0u) == 0xD53BD040u) {
				stub_mrs_tp(&c, (int)(w & 31), va + 4); c.st->mrs_tp++; handled = 1;
			} else if ((w & 0xFFFFFFE0u) == 0xD51BD040u) {
				stub_msr_tp(&c, (int)(w & 31), va + 4); c.st->msr_tp++; handled = 1;
			} else if (((w & 31) == 18 || ((w >> 5) & 31) == 18 || ((w >> 10) & 31) == 18 || ((w >> 16) & 31) == 18)) {
				const uint8_t *p = in + off; size_t sz = 4; uint64_t a = va;
				if (!cs_disasm_iter(c.cs, &p, &sz, &a, insn) || !insn_uses_x18(insn)) continue;
				size_t mark = c.nstub;
				if (stub_x18(&c, w, va, insn)) {
					handled = 1;
				} else {
					c.nstub = mark;
					c.st->unsupported++;
					logf_(&c, "%s x18 site at 0x%llx: %s %s", opts->allow_unsupported ? "left as is" : "unsupported",
					      (unsigned long long)va, insn->mnemonic, insn->op_str);
					if (!opts->allow_unsupported) c.failed = 1;
				}
			}
			if (handled) {
				if (b_ok(va, stub)) { uint32_t bw = enc_b(va, stub); memcpy(o + off, &bw, 4); }
				else add_fix(&c, va, stub);
			}
		}
	}
	cs_free(insn, 1);
	cs_close(&c.cs);
	free(dr);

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
	if (c.failed) { free(o); free(c.stub); return -1; }

	// Assemble the new segment.
	uint64_t seg_size = (c.stub_base - new_vaddr) + 4 * c.nstub;
	size_t total = (size_t)(new_off + seg_size);
	o = realloc(o, total);
	memset(o + n, 0, total - n);
	Elf64_Ehdr *oe = (Elf64_Ehdr *)o;
	Elf64_Phdr *np = (Elf64_Phdr *)(o + new_off);
	memcpy(np, ph, (size_t)eh->e_phnum * sizeof *np);
	np[eh->e_phnum] = (Elf64_Phdr){.p_type = PT_LOAD, .p_flags = PF_R | PF_X, .p_offset = new_off, .p_vaddr = new_vaddr,
	                               .p_paddr = new_vaddr, .p_filesz = seg_size, .p_memsz = seg_size, .p_align = PAGE16K};
	for (int i = 0; i < eh->e_phnum; i++)
		if (np[i].p_type == PT_PHDR) {
			np[i].p_offset = new_off; np[i].p_vaddr = np[i].p_paddr = new_vaddr;
			np[i].p_filesz = np[i].p_memsz = phsz;
		}
	memcpy(o + new_off + (c.stub_base - new_vaddr), c.stub, 4 * c.nstub);
	oe->e_phoff = new_off;
	oe->e_phnum = (Elf64_Half)(eh->e_phnum + 1);
	free(c.stub);
	c.st->stub_vaddr = c.stub_base;
	c.st->stub_size = 4 * c.nstub;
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

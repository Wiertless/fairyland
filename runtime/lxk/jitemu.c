// AArch64 integer interpreter for JIT mode's store batching (jitemu.h). Covers what code emitters and copy loops
// are made of: data processing (immediate, register), branches, loads and stores of GPRs and SIMD registers
// (single, pair, literal), cache maintenance and barriers. Stops at everything else: FP/SIMD arithmetic,
// exclusives, atomics, ld1..ld4/st1..st4, system registers other than ctr_el0/nzcv, PAC.
#include "jitemu.h"
#define memcpy __builtin_memcpy  // no libc headers: also built freestanding (test/jitemu.c)
#define memset __builtin_memset

static uint64_t R(const struct emu_cpu *c, unsigned n) { return n == 31 ? 0 : c->x[n]; }     // 31 = xzr
static uint64_t RS(const struct emu_cpu *c, unsigned n) { return n == 31 ? c->sp : c->x[n]; } // 31 = sp
static void W(struct emu_cpu *c, unsigned n, uint64_t v, int sf) { if (n != 31) c->x[n] = sf ? v : (uint32_t)v; }
static void WS(struct emu_cpu *c, unsigned n, uint64_t v, int sf) {
	v = sf ? v : (uint32_t)v;
	if (n == 31) c->sp = v; else c->x[n] = v;
}
static int64_t sext(uint64_t v, unsigned bits) { return (int64_t)(v << (64 - bits)) >> (64 - bits); }
static uint64_t ones(unsigned n) { return n >= 64 ? ~0ull : (1ull << n) - 1; }

static int cond_holds(uint32_t f, unsigned cond) {
	int n = f >> 3 & 1, z = f >> 2 & 1, cf = f >> 1 & 1, v = f & 1, r;
	switch (cond >> 1) {
	case 0: r = z; break;
	case 1: r = cf; break;
	case 2: r = n; break;
	case 3: r = v; break;
	case 4: r = cf && !z; break;
	case 5: r = n == v; break;
	case 6: r = n == v && !z; break;
	default: r = 1;
	}
	return (cond & 1) && cond != 15 ? !r : r;
}

static uint32_t nz(uint64_t r, int sf) { return (uint32_t)((sf ? r >> 63 : r >> 31 & 1) << 3 | (r == 0) << 2); }

// a + b + carry with ADDS flags (subtraction: b = ~b, carry = 1)
static uint64_t addc(uint64_t a, uint64_t b, unsigned carry, int sf, uint32_t *f) {
	uint64_t r;
	unsigned cf, v;
	if (sf) {
		unsigned __int128 u = (unsigned __int128)a + b + carry;
		r = (uint64_t)u;
		cf = (unsigned)(u >> 64);
		v = ((a ^ r) & (b ^ r)) >> 63;
	} else {
		uint64_t u = (uint64_t)(uint32_t)a + (uint32_t)b + carry;
		r = (uint32_t)u;
		cf = (unsigned)(u >> 32);
		v = (uint32_t)((a ^ r) & (b ^ r)) >> 31;
	}
	if (f) *f = nz(r, sf) | cf << 1 | v;
	return r;
}

static uint64_t shift(uint64_t v, unsigned type, unsigned amt, int sf) {
	unsigned bits = sf ? 64 : 32;
	if (!sf) v = (uint32_t)v;
	amt %= bits;
	if (!amt) return v;
	switch (type) {
	case 0: v <<= amt; break;
	case 1: v >>= amt; break;
	case 2: v = sf ? (uint64_t)((int64_t)v >> amt) : (uint32_t)((int32_t)(uint32_t)v >> amt); break;
	default: v = v >> amt | v << (bits - amt);
	}
	return sf ? v : (uint32_t)v;
}

static uint64_t extend(uint64_t v, unsigned opt, unsigned sh) {
	switch (opt) {
	case 0: v = (uint8_t)v; break;
	case 1: v = (uint16_t)v; break;
	case 2: v = (uint32_t)v; break;
	case 4: v = (uint64_t)(int64_t)(int8_t)v; break;
	case 5: v = (uint64_t)(int64_t)(int16_t)v; break;
	case 6: v = (uint64_t)(int64_t)(int32_t)v; break;
	default: break;
	}
	return v << sh;
}

// DecodeBitMasks (logical immediate). 0: reserved encoding.
static int bitmask(unsigned nbit, unsigned imms, unsigned immr, int sf, uint64_t *out) {
	unsigned x = nbit << 6 | (~imms & 0x3f);
	if (!x || (!sf && nbit)) return 0;
	int len = 31 - __builtin_clz(x);
	if (len < 1) return 0;
	unsigned esize = 1u << len, lv = esize - 1, s = imms & lv, r = immr & lv;
	if (s == lv) return 0;
	uint64_t e = ones(s + 1);
	if (r) e = (e >> r | e << (esize - r)) & ones(esize);
	for (unsigned k = esize; k < 64; k *= 2) e |= e << k;
	*out = sf ? e : (uint32_t)e;
	return 1;
}

static int dp_imm(struct emu_cpu *c, uint32_t w) {
	int sf = w >> 31;
	unsigned rd = w & 31, rn = w >> 5 & 31;
	switch (w >> 23 & 7) {
	case 0: case 1: {  // adr, adrp
		int64_t imm = sext((w >> 5 & 0x7ffff) << 2 | (w >> 29 & 3), 21);
		W(c, rd, sf ? (c->pc & ~0xfffull) + (uint64_t)(imm * 4096) : c->pc + (uint64_t)imm, 1);
		return 1;
	}
	case 2: {  // add/sub (immediate)
		int op = w >> 30 & 1, s = w >> 29 & 1;
		uint64_t b = (uint64_t)(w >> 10 & 0xfff) << (w >> 22 & 1 ? 12 : 0), r;
		uint32_t f;
		r = op ? addc(RS(c, rn), ~b, 1, sf, &f) : addc(RS(c, rn), b, 0, sf, &f);
		if (s) { c->nzcv = f; W(c, rd, r, sf); } else WS(c, rd, r, sf);
		return 1;
	}
	case 4: {  // logical (immediate)
		uint64_t imm, a = R(c, rn), r;
		if (!bitmask(w >> 22 & 1, w >> 10 & 63, w >> 16 & 63, sf, &imm)) return 0;
		unsigned opc = w >> 29 & 3;
		r = opc == 1 ? a | imm : opc == 2 ? a ^ imm : a & imm;
		if (!sf) r = (uint32_t)r;
		if (opc == 3) { c->nzcv = nz(r, sf); W(c, rd, r, sf); } else WS(c, rd, r, sf);
		return 1;
	}
	case 5: {  // movn, movz, movk
		unsigned opc = w >> 29 & 3, hw = w >> 21 & 3;
		if (opc == 1 || (!sf && hw > 1)) return 0;
		uint64_t imm = (uint64_t)(w >> 5 & 0xffff) << (16 * hw);
		W(c, rd, opc == 0 ? ~imm : opc == 2 ? imm : (R(c, rd) & ~(0xffffull << (16 * hw))) | imm, sf);
		return 1;
	}
	case 6: {  // sbfm, bfm, ubfm
		unsigned opc = w >> 29 & 3, immr = w >> 16 & 63, imms = w >> 10 & 63, ds = sf ? 64 : 32;
		if (opc == 3 || (unsigned)(w >> 22 & 1) != (unsigned)sf || immr >= ds || imms >= ds) return 0;
		uint64_t src = R(c, rn), dst = R(c, rd), v;
		if (imms >= immr) {
			unsigned width = imms - immr + 1;
			uint64_t field = src >> immr & ones(width);
			v = opc == 0 ? (uint64_t)sext(field, width) : opc == 2 ? field : (dst & ~ones(width)) | field;
		} else {
			unsigned width = imms + 1, lsb = ds - immr;
			uint64_t field = src & ones(width);
			v = opc == 0 ? (uint64_t)sext(field, width) << lsb : opc == 2 ? field << lsb
			                                                       : (dst & ~(ones(width) << lsb)) | field << lsb;
		}
		W(c, rd, v, sf);
		return 1;
	}
	case 7: {  // extr
		unsigned lsb = w >> 10 & 63;
		if ((w >> 29 & 3) || (w >> 21 & 1) || (unsigned)(w >> 22 & 1) != (unsigned)sf || (!sf && lsb >= 32)) return 0;
		uint64_t hi = R(c, rn), lo = R(c, w >> 16 & 31), v;
		if (!sf) { hi = (uint32_t)hi; lo = (uint32_t)lo; }
		v = !lsb ? lo : lo >> lsb | hi << ((sf ? 64 : 32) - lsb);
		W(c, rd, v, sf);
		return 1;
	}
	}
	return 0;
}

static int dp_reg(struct emu_cpu *c, uint32_t w) {
	int sf = w >> 31;
	unsigned rd = w & 31, rn = w >> 5 & 31, rm = w >> 16 & 31, ds = sf ? 64 : 32;
	uint32_t f;
	if ((w & 0x1F000000u) == 0x0A000000u) {  // logical (shifted register)
		unsigned opc = w >> 29 & 3, amt = w >> 10 & 63;
		if (amt >= ds) return 0;
		uint64_t b = shift(R(c, rm), w >> 22 & 3, amt, sf), a = R(c, rn), r;
		if (w >> 21 & 1) b = ~b;
		r = opc == 1 ? a | b : opc == 2 ? a ^ b : a & b;
		if (!sf) r = (uint32_t)r;
		if (opc == 3) c->nzcv = nz(r, sf);
		W(c, rd, r, sf);
		return 1;
	}
	if ((w & 0x1F200000u) == 0x0B000000u) {  // add/sub (shifted register)
		unsigned type = w >> 22 & 3, amt = w >> 10 & 63;
		if (type == 3 || amt >= ds) return 0;
		uint64_t b = shift(R(c, rm), type, amt, sf), r;
		r = w >> 30 & 1 ? addc(R(c, rn), ~b, 1, sf, &f) : addc(R(c, rn), b, 0, sf, &f);
		if (w >> 29 & 1) c->nzcv = f;
		W(c, rd, r, sf);
		return 1;
	}
	if ((w & 0x1FE00000u) == 0x0B200000u) {  // add/sub (extended register)
		unsigned sh = w >> 10 & 7;
		if (sh > 4) return 0;
		uint64_t b = extend(R(c, rm), w >> 13 & 7, sh), r;
		r = w >> 30 & 1 ? addc(RS(c, rn), ~b, 1, sf, &f) : addc(RS(c, rn), b, 0, sf, &f);
		if (w >> 29 & 1) { c->nzcv = f; W(c, rd, r, sf); } else WS(c, rd, r, sf);
		return 1;
	}
	if ((w & 0x1FE0FC00u) == 0x1A000000u) {  // adc, sbc
		uint64_t b = w >> 30 & 1 ? ~R(c, rm) : R(c, rm), r = addc(R(c, rn), b, c->nzcv >> 1 & 1, sf, &f);
		if (w >> 29 & 1) c->nzcv = f;
		W(c, rd, r, sf);
		return 1;
	}
	if ((w & 0x3FE00410u) == 0x3A400000u) {  // ccmn, ccmp (register, immediate)
		if (cond_holds(c->nzcv, w >> 12 & 15)) {
			uint64_t b = w >> 11 & 1 ? rm : R(c, rm);
			if (w >> 30 & 1) addc(R(c, rn), ~b, 1, sf, &f); else addc(R(c, rn), b, 0, sf, &f);
			c->nzcv = f;
		} else c->nzcv = w & 15;
		return 1;
	}
	if ((w & 0x3FE00800u) == 0x1A800000u) {  // csel, csinc, csinv, csneg
		unsigned k = (w >> 30 & 1) << 1 | (w >> 10 & 1);
		uint64_t b = R(c, rm);
		W(c, rd, cond_holds(c->nzcv, w >> 12 & 15) ? R(c, rn) : k == 0 ? b : k == 1 ? b + 1 : k == 2 ? ~b : 0 - b, sf);
		return 1;
	}
	if ((w & 0x7FE00000u) == 0x1AC00000u) {  // data processing (2 source)
		unsigned op = w >> 10 & 63;
		uint64_t a = R(c, rn), b = R(c, rm), r;
		if (!sf) { a = (uint32_t)a; b = (uint32_t)b; }
		if (op == 2) r = b ? a / b : 0;
		else if (op == 3) {
			int64_t sa = sf ? (int64_t)a : (int32_t)a, sb = sf ? (int64_t)b : (int32_t)b;
			r = !sb ? 0 : sb == -1 ? 0 - (uint64_t)sa : (uint64_t)(sa / sb);
		} else if (op >= 8 && op <= 11) r = shift(a, op - 8, (unsigned)(b % ds), sf);
		else return 0;
		W(c, rd, r, sf);
		return 1;
	}
	if ((w & 0x7FFF0000u) == 0x5AC00000u) {  // data processing (1 source)
		unsigned op = w >> 10 & 63;
		uint64_t a = R(c, rn), r = 0;
		if (!sf) a = (uint32_t)a;
		switch (op) {
		case 0: for (unsigned i = 0; i < ds; i++) r |= (a >> i & 1) << (ds - 1 - i); break;
		case 1: r = (a & 0x00ff00ff00ff00ffull) << 8 | (a >> 8 & 0x00ff00ff00ff00ffull); break;
		case 2: r = sf ? (uint64_t)__builtin_bswap32((uint32_t)(a >> 32)) << 32 | __builtin_bswap32((uint32_t)a)
		               : __builtin_bswap32((uint32_t)a);
			break;
		case 3: if (!sf) return 0; r = __builtin_bswap64(a); break;
		case 4: r = sf ? (a ? (uint64_t)__builtin_clzll(a) : 64) : ((uint32_t)a ? (uint64_t)__builtin_clz((uint32_t)a) : 32); break;
		case 5:
			if (sf) { uint64_t t = a ^ (uint64_t)((int64_t)a >> 63); r = (t ? (uint64_t)__builtin_clzll(t) : 64) - 1; }
			else { uint32_t t = (uint32_t)a ^ (uint32_t)((int32_t)(uint32_t)a >> 31); r = (t ? (uint64_t)__builtin_clz(t) : 32) - 1; }
			break;
		default: return 0;
		}
		W(c, rd, r, sf);
		return 1;
	}
	if ((w & 0x7F000000u) == 0x1B000000u) {  // data processing (3 source)
		unsigned op = w >> 21 & 7, o0 = w >> 15 & 1, ra = w >> 10 & 31;
		uint64_t a = R(c, rn), b = R(c, rm), r;
		if (op == 0) r = o0 ? R(c, ra) - a * b : R(c, ra) + a * b;
		else if (!sf) return 0;
		else if (op == 1 || op == 5) {
			uint64_t p = op == 1 ? (uint64_t)((int64_t)(int32_t)a * (int32_t)b) : (uint64_t)(uint32_t)a * (uint32_t)b;
			r = o0 ? R(c, ra) - p : R(c, ra) + p;
		} else if ((op == 2 || op == 6) && !o0 && ra == 31)
			r = op == 2 ? (uint64_t)((__int128)(int64_t)a * (int64_t)b >> 64) : (uint64_t)((unsigned __int128)a * b >> 64);
		else return 0;
		W(c, rd, r, sf);
		return 1;
	}
	return 0;
}

// Loads and stores. Returns EMU_OK / EMU_STORE with pc not yet advanced, or EMU_STOP with *c unchanged.
static int ldst(struct emu_cpu *c, const struct emu_mem *m, uint32_t w) {
	unsigned rt = w & 31, rn = w >> 5 & 31, v = w >> 26 & 1, op = w >> 27 & 7, sz, rt2 = 0;
	int load, pair = 0, sx = 0, wb = 0, post = 0, lit = 0;  // sx: sign-extend the loaded value to 32 / 64 bits
	int64_t off = 0;
	if (op == 5 && !(w >> 25 & 1)) {  // ldp/stp/ldnp/stnp/ldpsw
		unsigned opc = w >> 30, idx = w >> 23 & 3;
		load = w >> 22 & 1;
		if (opc == 3 || (!v && opc == 1 && !load) || (!v && opc == 1 && idx == 0)) return 0;  // stgp
		sz = v ? 4u << opc : opc == 2 ? 8 : 4;
		if (!v && opc == 1) sx = 64;  // ldpsw
		off = sext(w >> 15 & 0x7f, 7) * (int64_t)sz;
		post = idx == 1; wb = idx == 1 || idx == 3; pair = 1; rt2 = w >> 10 & 31;
	} else if (op == 3 && !(w >> 24 & 3)) {  // ldr (literal)
		unsigned opc = w >> 30;
		if (opc == 3) return v ? 0 : EMU_OK;  // prfm: a hint
		load = 1; lit = 1;
		sz = v ? 4u << opc : opc == 1 ? 8 : 4;
		if (!v && opc == 2) sx = 64;  // ldrsw
		off = sext(w >> 5 & 0x7ffff, 19) * 4;
	} else if (op == 7) {
		unsigned size = w >> 30, opc = w >> 22 & 3, b = w >> 24 & 3;
		if (v) {
			if (opc >= 2 && size) return 0;
			sz = opc >= 2 ? 16 : 1u << size;
			load = opc & 1;
		} else {
			sz = 1u << size;
			load = opc != 0;
			if (opc == 2) { if (size == 3) load = -1; else sx = 64; }  // load = -1: prfm
			if (opc == 3) { if (size >= 2) return 0; sx = 32; }
		}
		if (b == 1) off = (int64_t)(w >> 10 & 0xfff) * sz;
		else if (b == 0 && !(w >> 21 & 1)) {  // unscaled, post-index, unprivileged, pre-index
			unsigned k = w >> 10 & 3;
			if (k == 2 && (v || load < 0)) return 0;
			off = sext(w >> 12 & 0x1ff, 9);
			post = k == 1; wb = k == 1 || k == 3;
			if (load < 0 && wb) return 0;
		} else if (b == 0 && (w >> 10 & 3) == 2) {  // register offset
			unsigned opt = w >> 13 & 7;
			if (!(opt & 2)) return 0;
			off = (int64_t)extend(R(c, w >> 16 & 31), opt, w >> 12 & 1 ? (unsigned)__builtin_ctz(sz) : 0);
		} else return 0;
		if (load < 0) return EMU_OK;  // prfm
	} else return 0;
	uint64_t base = lit ? c->pc : RS(c, rn), addr = post ? base : base + (uint64_t)off;
	unsigned char buf[32];
	unsigned regs[2] = {rt, rt2};
	if (load) {
		if (!m->load(m->ctx, addr, buf, sz * (pair + 1u))) return 0;
		for (int k = 0; k <= pair; k++) {
			const unsigned char *p = buf + k * sz;
			if (v) { memset(c->v[regs[k]], 0, 16); memcpy(c->v[regs[k]], p, sz); continue; }
			uint64_t x = 0;
			memcpy(&x, p, sz);
			if (sx) x = (uint64_t)sext(x, 8 * sz);
			W(c, regs[k], x, sx != 32);
		}
	} else {
		for (int k = 0; k <= pair; k++) {
			if (v) memcpy(buf + k * sz, c->v[regs[k]], sz);
			else { uint64_t x = R(c, regs[k]); memcpy(buf + k * sz, &x, sz); }  // little endian: the low bytes
		}
		if (!m->store(m->ctx, addr, buf, sz * (pair + 1u))) return 0;
	}
	if (wb) WS(c, rn, base + (uint64_t)off, 1);
	return load ? EMU_OK : EMU_STORE;
}

// Branches and system instructions; sets pc itself.
static int branch_sys(struct emu_cpu *c, const struct emu_mem *m, uint32_t w) {
	uint64_t pc = c->pc;
	if ((w & 0x7C000000u) == 0x14000000u) {  // b, bl
		if (w >> 31) c->x[30] = pc + 4;
		c->pc = pc + (uint64_t)(sext(w & 0x3ffffff, 26) * 4);
		return EMU_OK;
	}
	if ((w & 0x7E000000u) == 0x34000000u) {  // cbz, cbnz
		uint64_t x = w >> 31 ? R(c, w & 31) : (uint32_t)R(c, w & 31);
		c->pc = (x == 0) != (w >> 24 & 1) ? pc + (uint64_t)(sext(w >> 5 & 0x7ffff, 19) * 4) : pc + 4;
		return EMU_OK;
	}
	if ((w & 0x7E000000u) == 0x36000000u) {  // tbz, tbnz
		unsigned bit = (w >> 31) << 5 | (w >> 19 & 31);
		c->pc = (R(c, w & 31) >> bit & 1) == (w >> 24 & 1) ? pc + (uint64_t)(sext(w >> 5 & 0x3fff, 14) * 4) : pc + 4;
		return EMU_OK;
	}
	if ((w & 0xFF000010u) == 0x54000000u) {  // b.cond
		c->pc = cond_holds(c->nzcv, w & 15) ? pc + (uint64_t)(sext(w >> 5 & 0x7ffff, 19) * 4) : pc + 4;
		return EMU_OK;
	}
	if ((w & 0xFF9FFC1Fu) == 0xD61F0000u && (w >> 21 & 3) != 3) {  // br, blr, ret
		uint64_t t = R(c, w >> 5 & 31);
		if ((w >> 21 & 3) == 1) c->x[30] = pc + 4;
		c->pc = t;
		return EMU_OK;
	}
	if ((w & 0xFFFFFFE0u) == 0xD50B7420u) {  // dc zva: shortcut: 64-byte blocks (Apple cores' DCZID_EL0) [VERIFY]
		unsigned char z[64] = {0};
		if (!m->store(m->ctx, R(c, w & 31) & ~63ull, z, 64)) return 0;
		c->pc = pc + 4;
		return EMU_STORE;
	}
	unsigned rt = w & 31, h = w >> 5 & 0x7f;
	if ((w & 0xFFFFF01Fu) == 0xD503201Fu && (h <= 1 || h == 0x20 || h == 0x22 || h == 0x24 || h == 0x26)) ;  // nop, yield, bti
	else if ((w & 0xFFFFF0FFu) == 0xD503309Fu || (w & 0xFFFFF0FFu) == 0xD50330BFu || (w & 0xFFFFF0FFu) == 0xD50330DFu)
		__atomic_thread_fence(__ATOMIC_SEQ_CST);  // dsb, dmb, isb
	// dc cvau, ic ivau: lxk invalidates window code as each store lands; other guest code never changes
	else if ((w & 0xFFFFFFE0u) == 0xD50B7B20u || (w & 0xFFFFFFE0u) == 0xD50B7520u) ;
	else if ((w & 0xFFFFFFE0u) == 0xD53B0020u) W(c, rt, 0x8444c004u, 1);  // mrs ctr_el0: as signal.c's emulation
	else if ((w & 0xFFFFFFE0u) == 0xD53B4200u) W(c, rt, (uint64_t)c->nzcv << 28, 1);  // mrs nzcv
	else if ((w & 0xFFFFFFE0u) == 0xD51B4200u) c->nzcv = (uint32_t)(R(c, rt) >> 28 & 15);  // msr nzcv
	else return 0;
	c->pc = pc + 4;
	return EMU_OK;
}

int emu_step(struct emu_cpu *c, const struct emu_mem *m, uint32_t w) {
	unsigned op0 = w >> 25 & 15;
	int r;
	if ((op0 & 0xe) == 0xa) return branch_sys(c, m, w);
	if ((op0 & 0xe) == 0x8) r = dp_imm(c, w);
	else if ((op0 & 0x5) == 0x4) r = ldst(c, m, w);
	else if ((op0 & 0x7) == 0x5) r = dp_reg(c, w);
	else r = 0;
	if (r) c->pc += 4;
	return r;
}

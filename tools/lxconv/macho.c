// Strategy A' wrapper + code signing (CodeDirectory SHA-256/4K pages, empty requirements, detached CMS), like
// codesign/zsign. Derived from the M0 spike signer (spikes/app/Sources/Spikes/sign.c), which passed S1/S2'/S5.
// Portable C: Linux (tests, CLI) and iOS (on-device conversion).
#include "macho.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __APPLE__
#include <CommonCrypto/CommonDigest.h>
void lx_sha256(const void *p, size_t n, uint8_t out[32]) { CC_SHA256(p, (CC_LONG)n, out); }
#else
#include <openssl/sha.h>
void lx_sha256(const void *p, size_t n, uint8_t out[32]) { SHA256(p, n, out); }
#endif

#define PAGE 0x4000      // iOS VM page
#define CS_PAGE 4096     // code-signing hash page

struct buf { uint8_t *p; size_t n, cap; };
static void put(struct buf *b, const void *d, size_t n) {
	if (b->n + n > b->cap) { b->cap = (b->n + n) * 2 + 64; b->p = realloc(b->p, b->cap); }
	if (d) memcpy(b->p + b->n, d, n); else memset(b->p + b->n, 0, n);
	b->n += n;
}
static void be32(struct buf *b, uint32_t v) { uint8_t x[4] = {v >> 24, v >> 16, v >> 8, v}; put(b, x, 4); }
static void be64(struct buf *b, uint64_t v) { be32(b, v >> 32); be32(b, (uint32_t)v); }

// ---- DER ----
static void der_hdr(struct buf *b, uint8_t tag, size_t len) {
	put(b, &tag, 1);
	if (len < 128) { uint8_t l = len; put(b, &l, 1); return; }
	uint8_t tmp[8]; int k = 0;
	for (size_t v = len; v; v >>= 8) tmp[k++] = v & 0xff;
	uint8_t l = 0x80 | k; put(b, &l, 1);
	while (k) put(b, &tmp[--k], 1);
}
static void der(struct buf *b, uint8_t tag, const void *c, size_t n) { der_hdr(b, tag, n); put(b, c, n); }
static void der_buf(struct buf *b, uint8_t tag, struct buf *c) { der(b, tag, c->p, c->n); free(c->p); *c = (struct buf){0}; }

// Parses one TLV at p; returns header length or 0 on error.
static size_t der_read(const uint8_t *p, const uint8_t *end, uint8_t *tag, size_t *len) {
	if (end - p < 2) return 0;
	*tag = p[0];
	if (p[1] < 128) { *len = p[1]; return 2; }
	int k = p[1] & 0x7f; size_t l = 0;
	if (k > 4 || end - p < 2 + k) return 0;
	for (int i = 0; i < k; i++) l = l << 8 | p[2 + i];
	*len = l;
	return 2 + k;
}

static const uint8_t OID_SIGNED_DATA[] = {0x06, 9, 0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x07, 0x02};
static const uint8_t OID_DATA[] = {0x06, 9, 0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x07, 0x01};
static const uint8_t OID_SHA256[] = {0x06, 9, 0x60, 0x86, 0x48, 0x01, 0x65, 0x03, 0x04, 0x02, 0x01};
static const uint8_t OID_RSA[] = {0x06, 9, 0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x01};
static const uint8_t OID_CONTENT_TYPE[] = {0x06, 9, 0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x09, 0x03};
static const uint8_t OID_MSG_DIGEST[] = {0x06, 9, 0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x09, 0x04};
static const uint8_t OID_APPLE_CDHASHES[] = {0x06, 9, 0x2a, 0x86, 0x48, 0x86, 0xf7, 0x63, 0x64, 0x09, 0x01};
static const uint8_t OID_APPLE_CDHASHES2[] = {0x06, 9, 0x2a, 0x86, 0x48, 0x86, 0xf7, 0x63, 0x64, 0x09, 0x02};
static const uint8_t OID_OU[] = {0x06, 3, 0x55, 0x04, 0x0b};
static const uint8_t DER_NULL[] = {0x05, 0};

// Finds tbsCertificate's serialNumber, issuer and subject TLVs (as full TLV slices).
struct certparts { const uint8_t *serial, *issuer, *subject; size_t serial_n, issuer_n, subject_n; };
static int cert_parts(const uint8_t *c, size_t n, struct certparts *o) {
	const uint8_t *p = c, *end = c + n; uint8_t t; size_t l, h;
	if (!(h = der_read(p, end, &t, &l)) || t != 0x30) return -1;          // Certificate
	p += h;
	if (!(h = der_read(p, end, &t, &l)) || t != 0x30) return -1;          // tbsCertificate
	p += h; end = p + l;
	const uint8_t *f[7]; size_t fl[7]; int k = 0;
	while (p < end && k < 7) {
		if (!(h = der_read(p, end, &t, &l))) return -1;
		if (k == 0 && t == 0xa0) { p += h + l; continue; }                  // [0] version
		f[k] = p; fl[k++] = h + l; p += h + l;
	}
	if (k < 5) return -1;  // serial, sigalg, issuer, validity, subject
	*o = (struct certparts){f[0], f[2], f[4], fl[0], fl[2], fl[4]};
	return 0;
}

int lx_team_id(const uint8_t *cert, size_t n, char *out, size_t outlen) {
	struct certparts cp;
	if (cert_parts(cert, n, &cp)) return -1;
	// Scan the subject for the OU OID; its value TLV follows directly.
	for (size_t i = 0; i + sizeof OID_OU + 2 <= cp.subject_n; i++) {
		if (memcmp(cp.subject + i, OID_OU, sizeof OID_OU)) continue;
		const uint8_t *v = cp.subject + i + sizeof OID_OU;
		size_t vl = v[1];
		if (vl >= outlen || v[1] >= 128) return -1;
		memcpy(out, v + 2, vl); out[vl] = 0;
		return 0;
	}
	return -1;
}

static int cmp_buf(const void *a, const void *b) {
	const struct buf *x = a, *y = b;
	size_t n = x->n < y->n ? x->n : y->n;
	int c = memcmp(x->p, y->p, n);
	return c ? c : (x->n > y->n) - (x->n < y->n);
}

static void b64(const uint8_t *in, size_t n, char *out) {
	static const char T[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	size_t o = 0;
	for (size_t i = 0; i < n; i += 3) {
		uint32_t v = in[i] << 16 | (i + 1 < n ? in[i + 1] << 8 : 0) | (i + 2 < n ? in[i + 2] : 0);
		out[o++] = T[v >> 18 & 63]; out[o++] = T[v >> 12 & 63];
		out[o++] = i + 1 < n ? T[v >> 6 & 63] : '=';
		out[o++] = i + 2 < n ? T[v & 63] : '=';
	}
	out[o] = 0;
}

// Detached CMS SignedData over the CodeDirectory. No signingTime, so output is deterministic.
// AMFI accepted this shape (no signingTime) in S1/S2'/S5.
static int cms_sign(const struct lx_signer *s, const uint8_t *cd, size_t cdlen, struct buf *out, char *err, size_t errlen) {
	struct certparts cp;
	if (cert_parts(s->certs[0], s->cert_len[0], &cp)) { snprintf(err, errlen, "cannot parse signing cert"); return -1; }
	uint8_t h[32]; lx_sha256(cd, cdlen, h);

	struct buf attr[4] = {{0}}, t = {0}, u = {0};
	// contentType = data
	der(&t, 0x31, OID_DATA, sizeof OID_DATA);
	put(&u, OID_CONTENT_TYPE, sizeof OID_CONTENT_TYPE); put(&u, t.p, t.n); free(t.p); t = (struct buf){0};
	der_buf(&attr[0], 0x30, &u);
	// messageDigest
	der(&t, 0x04, h, 32); der_buf(&u, 0x31, &t);
	{ struct buf v = {0}; put(&v, OID_MSG_DIGEST, sizeof OID_MSG_DIGEST); put(&v, u.p, u.n); free(u.p); u = (struct buf){0}; der_buf(&attr[1], 0x30, &v); }
	// Apple cdhashes plist (truncated 20-byte cdhash)
	char b[64]; b64(h, 20, b);
	char plist[512];
	int pn = snprintf(plist, sizeof plist,
		"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
		"<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
		"<plist version=\"1.0\">\n<dict>\n\t<key>cdhashes</key>\n\t<array>\n\t\t<data>\n\t\t%s\n\t\t</data>\n\t</array>\n</dict>\n</plist>\n", b);
	der(&t, 0x04, plist, pn); der_buf(&u, 0x31, &t);
	{ struct buf v = {0}; put(&v, OID_APPLE_CDHASHES, sizeof OID_APPLE_CDHASHES); put(&v, u.p, u.n); free(u.p); u = (struct buf){0}; der_buf(&attr[2], 0x30, &v); }
	// Apple cdhashes2: SEQ { sha256 OID, OCTET full hash }
	put(&t, OID_SHA256, sizeof OID_SHA256); der(&t, 0x04, h, 32);
	{ struct buf seq = {0}; der_buf(&seq, 0x30, &t); der_buf(&u, 0x31, &seq); }
	{ struct buf v = {0}; put(&v, OID_APPLE_CDHASHES2, sizeof OID_APPLE_CDHASHES2); put(&v, u.p, u.n); free(u.p); u = (struct buf){0}; der_buf(&attr[3], 0x30, &v); }

	qsort(attr, 4, sizeof *attr, cmp_buf);  // DER SET OF: sorted encodings
	struct buf attrs = {0};
	for (int i = 0; i < 4; i++) { put(&attrs, attr[i].p, attr[i].n); free(attr[i].p); }

	struct buf tosign = {0};
	der(&tosign, 0x31, attrs.p, attrs.n);
	uint8_t sig[1024]; size_t siglen = sizeof sig;
	int rc = s->sign(s->ctx, tosign.p, tosign.n, sig, &siglen);
	free(tosign.p);
	if (rc) { snprintf(err, errlen, "private-key signing failed (%d)", rc); free(attrs.p); return -1; }

	struct buf alg_sha = {0}, alg_rsa = {0}, si = {0}, ias = {0};
	put(&t, OID_SHA256, sizeof OID_SHA256); der_buf(&alg_sha, 0x30, &t);
	put(&t, OID_RSA, sizeof OID_RSA); put(&t, DER_NULL, 2); der_buf(&alg_rsa, 0x30, &t);
	put(&t, cp.issuer, cp.issuer_n); put(&t, cp.serial, cp.serial_n); der_buf(&ias, 0x30, &t);
	uint8_t one[] = {0x02, 1, 1};
	put(&si, one, 3); put(&si, ias.p, ias.n); put(&si, alg_sha.p, alg_sha.n);
	der(&si, 0xa0, attrs.p, attrs.n); put(&si, alg_rsa.p, alg_rsa.n); der(&si, 0x04, sig, siglen);
	free(ias.p); free(attrs.p); free(alg_rsa.p);

	struct buf sd = {0}, sinfo = {0}, sinfos = {0}, certs = {0}, eci = {0}, algs = {0};
	der_buf(&sinfo, 0x30, &si); der_buf(&sinfos, 0x31, &sinfo);
	for (int i = 0; i < s->ncerts; i++) put(&certs, s->certs[i], s->cert_len[i]);
	put(&eci, OID_DATA, sizeof OID_DATA);
	der(&algs, 0x31, alg_sha.p, alg_sha.n); free(alg_sha.p);
	put(&sd, one, 3); put(&sd, algs.p, algs.n); free(algs.p);
	der_buf(&sd, 0x30, &eci);
	{ struct buf c = {0}; der_buf(&c, 0xa0, &certs); put(&sd, c.p, c.n); free(c.p); }
	put(&sd, sinfos.p, sinfos.n); free(sinfos.p);
	// sd: version, digestAlgorithms, encapContentInfo, [0] certificates, signerInfos
	struct buf ci = {0}, sdseq = {0}, exp = {0};
	der_buf(&sdseq, 0x30, &sd);
	der_buf(&exp, 0xa0, &sdseq);
	put(&ci, OID_SIGNED_DATA, sizeof OID_SIGNED_DATA); put(&ci, exp.p, exp.n); free(exp.p);
	der_buf(out, 0x30, &ci);
	return 0;
}

// SuperBlob: CodeDirectory + empty Requirements + CMS wrapper. Hashes cover file[0, code_limit).
static int cs_blob(const uint8_t *file, size_t code_limit, const char *ident, const char *team,
                   uint64_t exec_base, uint64_t exec_limit, const struct lx_signer *s,
                   struct buf *out, char *err, size_t errlen) {
	struct buf req = {0};
	be32(&req, 0xfade0c01); be32(&req, 12); be32(&req, 0);  // empty requirements set
	if (s->ident) ident = s->ident;
	int has_ents = s->ents && s->ents_der;
	uint32_t nslots = (code_limit + CS_PAGE - 1) / CS_PAGE, nspecial = has_ents ? 7 : 2;
	int adhoc = !s->sign;  // ad-hoc: no CMS, no team (macOS hosts, tests)
	size_t hdr = 88, idlen = strlen(ident) + 1, tlen = adhoc ? 0 : strlen(team) + 1;
	uint32_t ident_off = hdr, team_off = adhoc ? 0 : hdr + idlen;
	uint32_t hash_off = hdr + idlen + tlen + nspecial * 32;
	uint32_t cdlen = hash_off + nslots * 32;
	struct buf cd = {0};
	be32(&cd, 0xfade0c02); be32(&cd, cdlen); be32(&cd, 0x20400); be32(&cd, adhoc ? 2 /* CS_ADHOC */ : 0);
	be32(&cd, hash_off); be32(&cd, ident_off); be32(&cd, nspecial); be32(&cd, nslots); be32(&cd, code_limit);
	uint8_t hb[4] = {32, 2 /* SHA-256 */, 0, 12 /* 4 KiB */}; put(&cd, hb, 4);
	be32(&cd, 0); be32(&cd, 0); be32(&cd, team_off); be32(&cd, 0); be64(&cd, 0);
	be64(&cd, exec_base); be64(&cd, exec_limit); be64(&cd, 0 /* exec seg flags */);
	put(&cd, ident, idlen); put(&cd, team, tlen);
	uint8_t h[32];
	// Special slots are stored in reverse: -7 first, -1 last (just before hashOffset).
	if (has_ents) {
		lx_sha256(s->ents_der, s->ents_der_len, h); put(&cd, h, 32);  // -7: DER entitlements
		put(&cd, NULL, 32);                                        // -6: rep-specific
		lx_sha256(s->ents, s->ents_len, h); put(&cd, h, 32);          // -5: entitlements
		put(&cd, NULL, 32); put(&cd, NULL, 32);                     // -4: app-specific, -3: resources
	}
	lx_sha256(req.p, req.n, h); put(&cd, h, 32);  // slot -2: requirements
	put(&cd, NULL, 32);                        // slot -1: Info.plist (none)
	for (uint32_t i = 0; i < nslots; i++) {
		size_t o = (size_t)i * CS_PAGE, n = code_limit - o < CS_PAGE ? code_limit - o : CS_PAGE;
		lx_sha256(file + o, n, h); put(&cd, h, 32);
	}
	struct buf cms = {0};
	if (!adhoc && cms_sign(s, cd.p, cd.n, &cms, err, errlen)) { free(cd.p); free(req.p); return -1; }
	uint32_t n = has_ents ? 5 : 3, off = 12 + 8 * n;
	size_t el = has_ents ? s->ents_len + s->ents_der_len : 0;
	uint32_t total = off + cd.n + req.n + el + 8 + cms.n, o = off;
	be32(out, 0xfade0cc0); be32(out, total); be32(out, n);
	be32(out, 0); be32(out, o); o += cd.n;
	be32(out, 2); be32(out, o); o += req.n;
	if (has_ents) { be32(out, 5); be32(out, o); o += s->ents_len; be32(out, 7); be32(out, o); o += s->ents_der_len; }
	be32(out, 0x10000); be32(out, o);
	put(out, cd.p, cd.n); put(out, req.p, req.n);
	if (has_ents) { put(out, s->ents, s->ents_len); put(out, s->ents_der, s->ents_der_len); }
	be32(out, 0xfade0b01); be32(out, 8 + cms.n); put(out, cms.p, cms.n);
	free(cd.p); free(req.p); free(cms.p);
	return 0;
}

// ---- wrapper ----
static void le32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void le64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
static uint32_t rd32be(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static uint32_t rd32le(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

int lx_borrow_entitlements(const uint8_t *m, size_t n, struct lx_signer *s) {
	if (n < 32 || rd32le(m) != 0xfeedfacf) return -1;
	uint32_t ncmds = rd32le(m + 16);
	const uint8_t *sb = NULL; size_t sbn = 0;
	for (size_t o = 32, i = 0; i < ncmds && o + 8 <= n; i++) {
		uint32_t cmd = rd32le(m + o), sz = rd32le(m + o + 4);
		if (cmd == 0x1d && o + 16 <= n) {  // LC_CODE_SIGNATURE
			uint32_t off = rd32le(m + o + 8), len = rd32le(m + o + 12);
			if ((size_t)off + len <= n) { sb = m + off; sbn = len; }
		}
		if (sz < 8) break;
		o += sz;
	}
	if (!sb || sbn < 12 || rd32be(sb) != 0xfade0cc0) return -1;
	uint32_t k = rd32be(sb + 8);
	for (uint32_t i = 0; i < k && 20 + 8 * i <= sbn; i++) {
		uint32_t type = rd32be(sb + 12 + 8 * i), off = rd32be(sb + 16 + 8 * i);
		if (off + 8 > sbn) continue;
		const uint8_t *b = sb + off;
		if (type == 5) { s->ents = b; s->ents_len = rd32be(b + 4); }
		if (type == 7) { s->ents_der = b; s->ents_der_len = rd32be(b + 4); }
		if (type == 0 && off + 24 <= sbn) s->ident = (const char *)b + rd32be(b + 20);
	}
	return s->ents && s->ents_der ? 0 : -1;
}

#define HDR LXW_ELF_OFFSET

size_t lx_wrapped_elf_offset(const uint8_t *f, size_t n) {
	if (n >= HDR + 4 && rd32le(f) == 0xfeedfacf && !memcmp(f + HDR, "\x7f" "ELF", 4)) return HDR;
	return 0;
}

// Mach-O header page. __TEXT (r-x) spans header + ELF up to the signature: everything the kernel validates
// on exec page-in; lxk maps the ELF's own segments out of it with their own protections. [VERIFY S4: mapping
// RW (private) pages of a signed __TEXT range and executing the stub segment at ELF offsets]
static void header(uint8_t *f, size_t sig_off, size_t sig_size, const uint8_t uuid[16]) {
	uint8_t *p = f + 32; uint32_t ncmds = 0;
#define CMD(type, size) (le32(p, type), le32(p + 4, size), ncmds++, p)
	uint8_t *c;
	c = CMD(0x19, 72);  // LC_SEGMENT_64 __TEXT
	memcpy(c + 8, "__TEXT", 7); le64(c + 24, 0); le64(c + 32, sig_off); le64(c + 40, 0); le64(c + 48, sig_off);
	le32(c + 56, 5); le32(c + 60, 5);
	p += 72;
	c = CMD(0x19, 72);  // __LINKEDIT: the signature only
	memcpy(c + 8, "__LINKEDIT", 11); le64(c + 24, sig_off); le64(c + 32, (sig_size + PAGE - 1) & ~(size_t)(PAGE - 1));
	le64(c + 40, sig_off); le64(c + 48, sig_size); le32(c + 56, 1); le32(c + 60, 1);
	p += 72;
	static const char id[] = "@rpath/lx-image.dylib";
	size_t idsz = (24 + sizeof id + 7) & ~7ul;
	c = CMD(0xd, idsz); le32(c + 8, 24); le32(c + 12, 2); le32(c + 16, 0x10000); le32(c + 20, 0x10000);
	memcpy(c + 24, id, sizeof id); p += idsz;
	static const char libsys[] = "/usr/lib/libSystem.B.dylib";  // S1: dyld/AMFI want at least libSystem
	size_t lsz = (24 + sizeof libsys + 7) & ~7ul;
	c = CMD(0xc, lsz); le32(c + 8, 24); le32(c + 12, 2); le32(c + 16, 0x10000); le32(c + 20, 0x10000);
	memcpy(c + 24, libsys, sizeof libsys); p += lsz;
	c = CMD(0x2, 24); le32(c + 8, (uint32_t)sig_off); le32(c + 16, (uint32_t)sig_off); p += 24;  // LC_SYMTAB, empty
	c = CMD(0xb, 80); p += 80;                                                                 // LC_DYSYMTAB, empty
	c = CMD(0x32, 24); le32(c + 8, 2 /* iOS */); le32(c + 12, 0x110000); le32(c + 16, 0x1b0000); p += 24;
	c = CMD(0x1b, 24); memcpy(c + 8, uuid, 16); p += 24;                                       // LC_UUID
	c = CMD(0x1d, 16); le32(c + 8, (uint32_t)sig_off); le32(c + 12, (uint32_t)sig_size); p += 16;  // LC_CODE_SIGNATURE
#undef CMD
	le32(f, 0xfeedfacf); le32(f + 4, 0x0100000c); le32(f + 8, 0); le32(f + 12, 6 /* MH_DYLIB */);
	le32(f + 16, ncmds); le32(f + 20, (uint32_t)(p - f - 32)); le32(f + 24, 0x1 | 0x4 | 0x80 | 0x100000);
}

uint8_t *lx_wrap_sign(const uint8_t *elf, size_t n, const struct lx_signer *s, size_t *outn, char *err, size_t errlen) {
	char team[32] = "";
	if (s->sign && lx_team_id(s->certs[0], s->cert_len[0], team, sizeof team)) { snprintf(err, errlen, "no team ID (OU) in cert"); return NULL; }
	if (n < 4 || memcmp(elf, "\x7f" "ELF", 4)) { snprintf(err, errlen, "not an ELF file"); return NULL; }
	size_t sig_off = (HDR + n + PAGE - 1) & ~(size_t)(PAGE - 1);
	if (sig_off > 0xffffffffu - (64u << 20)) { snprintf(err, errlen, "file too large for a 32-bit code limit"); return NULL; }
	// Upper bound for the SuperBlob, fixed before hashing (the header page that records it is hashed too).
	const char *ident = s->ident ? s->ident : "fairyland.lx";
	size_t nslots = (sig_off + CS_PAGE - 1) / CS_PAGE;
	size_t certs = 0;
	for (int i = 0; i < s->ncerts; i++) certs += s->cert_len[i];
	size_t reserve = 12 + 8 * 5 + 88 + strlen(ident) + strlen(team) + 2 + 7 * 32 + nslots * 32 + 12 +
	                 s->ents_len + s->ents_der_len + 8 + certs + 4096;
	reserve = (reserve + 15) & ~(size_t)15;
	uint8_t *f = calloc(1, sig_off + reserve);
	if (!f) { snprintf(err, errlen, "out of memory"); return NULL; }
	memcpy(f + HDR, elf, n);
	uint8_t h[32];
	lx_sha256(elf, n, h);
	header(f, sig_off, reserve, h);
	struct buf b = {0};
	if (cs_blob(f, sig_off, ident, team, 0, sig_off, s, &b, err, errlen)) { free(f); return NULL; }
	if (b.n > reserve) { snprintf(err, errlen, "signature %zu > reserve %zu", b.n, reserve); free(b.p); free(f); return NULL; }
	memcpy(f + sig_off, b.p, b.n);
	free(b.p);
	*outn = sig_off + reserve;
	return f;
}

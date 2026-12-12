// Strategy A' (ARCHITECTURE §2.2): wrap a converted ELF in a minimal signed Mach-O so XNU accepts its
// signature (F_ADDFILESIGS_RETURN + F_CHECK_LV), then lxk maps the ELF's segments itself.
//
// File layout:  [0, 16K) Mach-O header page | [16K, 16K+elf) ELF bytes, unchanged | pad | SuperBlob
// A guest-visible ELF file offset X lives at wrapped offset X + LXW_ELF_OFFSET (16K: keeps 16K congruence).
#ifndef LXCONV_MACHO_H
#define LXCONV_MACHO_H
#include <stddef.h>
#include <stdint.h>

#define LXW_ELF_OFFSET 0x4000

// Signs `msg` with the identity's private key (RSA PKCS#1 v1.5 + SHA-256). Returns 0 on success.
typedef int (*lx_sign_fn)(void *ctx, const uint8_t *msg, size_t n, uint8_t *sig, size_t *siglen);

struct lx_signer {
	lx_sign_fn sign;  // NULL: ad-hoc signature (no CMS, no team; accepted by macOS without library validation)
	void *ctx;
	const uint8_t *certs[4];  // DER: certs[0] = leaf (signing) cert, then chain
	size_t cert_len[4];
	int ncerts;
	// Entitlement blobs (0xfade7171 XML, 0xfade7172 DER) and CodeDirectory identifier of the HOST app: amfid
	// only accepts code loaded by an extension/app when these match the installed profile (S2', S5).
	const uint8_t *ents, *ents_der;
	size_t ents_len, ents_der_len;
	const char *ident;
};

// Copies entitlements + identifier out of a signed Mach-O's SuperBlob (in memory). Pointers in *s point
// into `macho`. Returns 0 if both entitlement blobs were found.
int lx_borrow_entitlements(const uint8_t *macho, size_t n, struct lx_signer *s);

// Team ID = OU of the leaf certificate subject.
int lx_team_id(const uint8_t *cert, size_t n, char *out, size_t outlen);

// Wraps + signs. Returns malloc'd bytes (*outn), or NULL with a message in err. Deterministic.
uint8_t *lx_wrap_sign(const uint8_t *elf, size_t n, const struct lx_signer *s, size_t *outn, char *err, size_t errlen);

void lx_sha256(const void *p, size_t n, uint8_t out[32]);

// If `f` is a wrapped file, returns the offset of the ELF inside it, else 0.
size_t lx_wrapped_elf_offset(const uint8_t *f, size_t n);
#endif

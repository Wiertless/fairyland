// Off-device check of sign.c: build + sign both images with a test RSA key, dump pieces for openssl/llvm checks.
// Usage: sign_test KEY.pem CERT.der OUTDIR
#include "../Sources/Spikes/include/spikes.h"
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/sha.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int rsa_sign(void *ctx, const uint8_t *m, size_t n, uint8_t *sig, size_t *siglen) {
	EVP_MD_CTX *c = EVP_MD_CTX_new();
	int ok = EVP_DigestSignInit(c, NULL, EVP_sha256(), NULL, ctx) == 1 &&
	         EVP_DigestSign(c, sig, siglen, m, n) == 1;
	EVP_MD_CTX_free(c);
	return ok ? 0 : -1;
}

static uint8_t *slurp(const char *p, size_t *n) {
	FILE *f = fopen(p, "rb"); if (!f) { perror(p); exit(1); }
	fseek(f, 0, SEEK_END); *n = ftell(f); rewind(f);
	uint8_t *b = malloc(*n); if (fread(b, 1, *n, f) != *n) exit(1); fclose(f); return b;
}
static void dump(const char *dir, const char *name, const void *p, size_t n) {
	char path[512]; snprintf(path, sizeof path, "%s/%s", dir, name);
	FILE *f = fopen(path, "wb"); fwrite(p, 1, n, f); fclose(f);
}
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

int main(int argc, char **argv) {
	if (argc != 4) { fputs("usage: sign_test KEY.pem CERT.der OUTDIR\n", stderr); return 2; }
	FILE *kf = fopen(argv[1], "r"); EVP_PKEY *key = PEM_read_PrivateKey(kf, NULL, NULL, NULL); fclose(kf);
	struct spike_signer s = {.sign = rsa_sign, .ctx = key, .ncerts = 1};
	s.certs[0] = slurp(argv[2], &s.cert_len[0]);
	char team[32];
	if (spike_team_id(s.certs[0], s.cert_len[0], team, sizeof team) || strcmp(team, "TEAMID1234")) {
		fprintf(stderr, "team id parse failed\n"); return 1;
	}
	// Fake entitlement blobs (magic, big-endian length, payload) to exercise special slots -5/-7.
	static const uint8_t ents[] = {0xfa, 0xde, 0x71, 0x71, 0, 0, 0, 16, '<', 'p', 'l', 'i', 's', 't', '/', '>'};
	static const uint8_t der[] = {0xfa, 0xde, 0x71, 0x72, 0, 0, 0, 10, 0x70, 0x00};
	for (int pass = 0; pass < 4; pass++) {
		int macho = pass & 1, with_ents = pass >> 1;
		if (with_ents) { s.ents = ents; s.ents_len = sizeof ents; s.ents_der = der; s.ents_der_len = sizeof der; s.ident = "app.ident"; }
		size_t len, code, boff, blen; char err[128];
		uint8_t *img = spike_build_image(macho, 42, "com.fairyland.test", &s, &len, &code, &boff, &blen, err, sizeof err);
		if (!img) { fprintf(stderr, "build: %s\n", err); return 1; }
		const uint8_t *sb = img + boff;
		uint32_t nb = be32(sb + 8);
		if (be32(sb) != 0xfade0cc0 || nb != (with_ents ? 5u : 3u)) { fprintf(stderr, "bad superblob\n"); return 1; }
		const uint8_t *cd = sb + be32(sb + 16), *cms = sb + be32(sb + 12 + 8 * (nb - 1) + 4);
		uint32_t cdlen = be32(cd + 4);
		if (be32(cd) != 0xfade0c02 || be32(cms) != 0xfade0b01 || be32(cd + 32) != boff) {
			fprintf(stderr, "bad CD/CMS magic or codeLimit\n"); return 1;
		}
		// Every code-slot hash must match the file's 4 KiB pages up to codeLimit.
		uint32_t hoff = be32(cd + 16), nslots = be32(cd + 28);
		for (uint32_t i = 0; i < nslots; i++) {
			size_t o = (size_t)i * 4096, n = boff - o < 4096 ? boff - o : 4096;
			uint8_t h[32]; SHA256(img + o, n, h);
			if (memcmp(h, cd + hoff + 32 * i, 32)) { fprintf(stderr, "page hash %u mismatch\n", i); return 1; }
		}
		if (with_ents) {
			uint8_t h[32];
			SHA256(ents, sizeof ents, h);
			if (be32(cd + 24) != 7 || memcmp(h, cd + hoff - 5 * 32, 32)) { fprintf(stderr, "slot -5 wrong\n"); return 1; }
			SHA256(der, sizeof der, h);
			if (memcmp(h, cd + hoff - 7 * 32, 32)) { fprintf(stderr, "slot -7 wrong\n"); return 1; }
			if (strcmp((const char *)cd + be32(cd + 20), "app.ident")) { fprintf(stderr, "ident not overridden\n"); return 1; }
			continue;
		}
		const char *pre = macho ? "macho" : "elf";
		char n[64];
		snprintf(n, sizeof n, "%s.bin", pre); dump(argv[3], n, img, len);
		snprintf(n, sizeof n, "%s.cd", pre); dump(argv[3], n, cd, cdlen);
		snprintf(n, sizeof n, "%s.cms", pre); dump(argv[3], n, cms + 8, be32(cms + 4) - 8);
		printf("%s: %zu bytes, code@0x%zx, sig@0x%zx (%zu), cd %u bytes\n", pre, len, code, boff, blen, cdlen);
		free(img);
	}
	return 0;
}

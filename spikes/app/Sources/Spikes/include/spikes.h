#ifndef SPIKES_H
#define SPIKES_H
#include <stddef.h>
#include <stdint.h>

typedef void (*spike_log_fn)(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

// Signs `msg` with the identity's private key (RSA PKCS#1 v1.5 + SHA-256). Returns 0 on success.
typedef int (*spike_sign_fn)(void *ctx, const uint8_t *msg, size_t n, uint8_t *sig, size_t *siglen);

struct spike_signer {
	spike_sign_fn sign;
	void *ctx;
	const uint8_t *certs[4];  // DER: certs[0] = leaf (signing) cert, then chain
	size_t cert_len[4];
	int ncerts;
	// Optional: full entitlement blobs (0xfade7171 XML, 0xfade7172 DER) and identifier copied from the host app's
	// own signature, so amfid's profile match succeeds (it compares entitlements with the installed profile).
	const uint8_t *ents, *ents_der;
	size_t ents_len, ents_der_len;
	const char *ident;  // overrides the per-spike identifier when set
};

void spike_s3a(spike_log_fn log);
void spike_s3b(spike_log_fn log);
void spike_s3c(spike_log_fn log);

// S1: write a generated Mach-O dylib to `path`, sign it on device, dlopen it, call s1_answer().
void spike_s1(spike_log_fn log, const struct spike_signer *s, const char *path);
// S2: write a generated ELF with an appended signature to `path`; F_ADDFILESIGS_RETURN + F_CHECK_LV + mmap + call.
// macho=1 runs S2': same, but the file is the S1-style Mach-O, mapped by us instead of dyld.
void spike_s2(spike_log_fn log, const struct spike_signer *s, const char *path, int macho);

// S4: lxconv-converted static busybox (Documents/s4-busybox.elf), wrapped + signed on device, run to exit.
void spike_s4(spike_log_fn log, const struct spike_signer *s, const char *docs, const char *workdir);
void spike_m2(spike_log_fn log, const struct spike_signer *s, const char *docs, const char *lib);
void spike_jit(spike_log_fn log, const struct spike_signer *s, const char *docs, const char *lib);
void spike_bench(spike_log_fn log, const struct spike_signer *s, const char *docs, const char *lib);
void spike_term(spike_log_fn log, const struct spike_signer *s, const char *docs, const char *lib);

extern const char *spike_ents_source;
int spike_borrow_own_entitlements(spike_log_fn log, struct spike_signer *s);

// Shared with the off-device test (sign.c).
int spike_team_id(const uint8_t *cert, size_t n, char *out, size_t outlen);
// Builds a file image (Mach-O dylib if macho, else ELF) whose code returns `answer`, signed with `s`.
// Returns malloc'd bytes; *code_off = file offset of the function, *blob_off/*blob_len = signature location.
uint8_t *spike_build_image(int macho, int answer, const char *ident, const struct spike_signer *s,
                           size_t *len, size_t *code_off, size_t *blob_off, size_t *blob_len, char *err, size_t errlen);
#endif

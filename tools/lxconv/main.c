// lxconv CLI: lxconv [-t linux|ios] [-k] [-q] [-v] IN OUT
//        lxconv key linux|ios IN                                                        (cache key)
//        lxconv wrap -K KEY.pem -c CERT.der [-c CHAIN.der]... [-e HOST_MACHO] IN.elf OUT   (strategy A' wrapper)
//   -t  stub target (how stubs find lx_thread); default linux (the passthrough harness)
//   -k  keep going: leave unsupported x18 sites unrewritten instead of failing
//   -v  log per function whether x18 was renamed to a free register or left to stubs (and why)
#include "lxconv.h"
#include "macho.h"
#include <openssl/evp.h>
#include <openssl/pem.h>
#include "../../runtime/include/lx_abi.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int quiet;
static void log_stderr(void *ctx, const char *msg) { (void)ctx; fprintf(stderr, "lxconv: %s\n", msg); }

static uint8_t *slurp(const char *path, size_t *n) {
	FILE *f = fopen(path, "rb");
	if (!f) return NULL;
	fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
	uint8_t *b = malloc(sz > 0 ? (size_t)sz : 1);
	*n = fread(b, 1, (size_t)sz, f);
	fclose(f);
	return b;
}

static int rsa_sign(void *ctx, const uint8_t *m, size_t n, uint8_t *sig, size_t *siglen) {
	EVP_MD_CTX *c = EVP_MD_CTX_new();
	int ok = EVP_DigestSignInit(c, NULL, EVP_sha256(), NULL, ctx) == 1 && EVP_DigestSign(c, sig, siglen, m, n) == 1;
	EVP_MD_CTX_free(c);
	return ok ? 0 : -1;
}

static int wrap_main(int argc, char **argv) {
	struct lx_signer s = {.sign = rsa_sign};
	size_t n;
	int ch;
	optind = 1;
	while ((ch = getopt(argc, argv, "K:c:e:")) != -1) {
		if (ch == 'K') {
			FILE *kf = fopen(optarg, "r");
			if (!kf || !(s.ctx = PEM_read_PrivateKey(kf, NULL, NULL, NULL))) { fprintf(stderr, "lxconv: cannot read key %s\n", optarg); return 1; }
			fclose(kf);
		} else if (ch == 'c' && s.ncerts < 4) {
			if (!(s.certs[s.ncerts] = slurp(optarg, &s.cert_len[s.ncerts]))) { perror(optarg); return 1; }
			s.ncerts++;
		} else if (ch == 'e') {
			uint8_t *host = slurp(optarg, &n);  // stays allocated: s points into it
			if (!host || lx_borrow_entitlements(host, n, &s)) { fprintf(stderr, "lxconv: no entitlements in %s\n", optarg); return 1; }
		} else {
			fprintf(stderr, "usage: lxconv wrap -K KEY.pem -c CERT.der [-c CHAIN.der]... [-e HOST_MACHO] IN OUT\n");
			return 2;
		}
	}
	if (argc - optind != 2 || !s.ctx || !s.ncerts) { fprintf(stderr, "usage: lxconv wrap -K KEY.pem -c CERT.der [-c CHAIN.der]... [-e HOST_MACHO] IN OUT\n"); return 2; }
	uint8_t *in = slurp(argv[optind], &n);
	if (!in) { perror(argv[optind]); return 1; }
	char err[256]; size_t outn;
	uint8_t *out = lx_wrap_sign(in, n, &s, &outn, err, sizeof err);
	if (!out) { fprintf(stderr, "lxconv: %s\n", err); return 1; }
	FILE *f = fopen(argv[optind + 1], "wb");
	if (!f || fwrite(out, 1, outn, f) != outn || fclose(f)) { perror(argv[optind + 1]); return 1; }
	return 0;
}

int main(int argc, char **argv) {
	if (argc > 1 && !strcmp(argv[1], "wrap")) return wrap_main(argc - 1, argv + 1);
	if (argc == 4 && !strcmp(argv[1], "key")) {  // lxconv key linux|ios IN: cache key of a conversion
		struct lxconv_opts ko = {.target = !strcmp(argv[2], "ios") ? LX_TARGET_IOS : LX_TARGET_LINUX};
		size_t kn; uint8_t *kin = slurp(argv[3], &kn);
		if (!kin) { perror(argv[3]); return 1; }
		char key[65]; lxconv_cache_key(kin, kn, &ko, key);
		puts(key);
		return 0;
	}
	struct lxconv_opts o = {.target = LX_TARGET_LINUX, .log = log_stderr};
	int ch;
	while ((ch = getopt(argc, argv, "t:kqv")) != -1) {
		if (ch == 't') o.target = !strcmp(optarg, "ios") ? LX_TARGET_IOS : LX_TARGET_LINUX;
		else if (ch == 'k') o.allow_unsupported = 1;
		else if (ch == 'q') quiet = 1;
		else if (ch == 'v') o.verbose = 1;
		else { fprintf(stderr, "usage: lxconv [-t linux|ios] [-k] [-q] [-v] IN OUT\n"); return 2; }
	}
	if (argc - optind != 2) { fprintf(stderr, "usage: lxconv [-t linux|ios] [-k] [-q] [-v] IN OUT\n"); return 2; }
	size_t n; uint8_t *in = slurp(argv[optind], &n);
	if (!in) { perror(argv[optind]); return 1; }
	uint8_t *out; size_t outn; struct lxconv_stats st;
	if (lxconv_convert(in, n, &o, &out, &outn, &st)) return 1;
	FILE *f = fopen(argv[optind + 1], "wb");
	if (!f || fwrite(out, 1, outn, f) != outn || fclose(f)) { perror(argv[optind + 1]); return 1; }
	if (!quiet)
		fprintf(stderr, "lxconv: %zu insns scanned; svc %zu, mrs tp %zu, msr tp %zu, x18 %zu (+%zu branch, %zu pc-rel), "
		                "x18 renamed %zu (%zu spilled) in %zu functions, "
		                "unsupported %zu, islands %zu; stubs %llu bytes at 0x%llx\n", st.scanned_insns, st.svc, st.mrs_tp, st.msr_tp,
		        st.x18, st.x18_branch, st.x18_pcrel, st.x18_renamed, st.x18_spilled, st.x18_rename_funcs, st.unsupported, st.islands, (unsigned long long)st.stub_size,
		        (unsigned long long)st.stub_vaddr);
	if (!quiet && st.rebase_from)
		fprintf(stderr, "lxconv: ET_EXEC rebased from 0x%llx to 0 (ET_DYN), %zu pointers for the loader\n",
		        (unsigned long long)st.rebase_from, st.rebase_ptrs);
	free(in); free(out);
	return 0;
}

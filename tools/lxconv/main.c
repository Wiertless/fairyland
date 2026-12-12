// lxconv CLI: lxconv [-t linux|ios] [-k] [-q] IN OUT
//   -t  stub target (how stubs find lx_thread); default linux (the passthrough harness)
//   -k  keep going: leave unsupported x18 sites unrewritten instead of failing
#include "lxconv.h"
#include "../../runtime/include/lx_abi.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int quiet;
static void log_stderr(void *ctx, const char *msg) { (void)ctx; if (!quiet || strstr(msg, "unsupported")) fprintf(stderr, "lxconv: %s\n", msg); }

static uint8_t *slurp(const char *path, size_t *n) {
	FILE *f = fopen(path, "rb");
	if (!f) return NULL;
	fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
	uint8_t *b = malloc(sz > 0 ? (size_t)sz : 1);
	*n = fread(b, 1, (size_t)sz, f);
	fclose(f);
	return b;
}

int main(int argc, char **argv) {
	struct lxconv_opts o = {.target = LX_TARGET_LINUX, .log = log_stderr};
	int ch;
	while ((ch = getopt(argc, argv, "t:kq")) != -1) {
		if (ch == 't') o.target = !strcmp(optarg, "ios") ? LX_TARGET_IOS : LX_TARGET_LINUX;
		else if (ch == 'k') o.allow_unsupported = 1;
		else if (ch == 'q') quiet = 1;
		else { fprintf(stderr, "usage: lxconv [-t linux|ios] [-k] [-q] IN OUT\n"); return 2; }
	}
	if (argc - optind != 2) { fprintf(stderr, "usage: lxconv [-t linux|ios] [-k] [-q] IN OUT\n"); return 2; }
	size_t n; uint8_t *in = slurp(argv[optind], &n);
	if (!in) { perror(argv[optind]); return 1; }
	uint8_t *out; size_t outn; struct lxconv_stats st;
	if (lxconv_convert(in, n, &o, &out, &outn, &st)) return 1;
	FILE *f = fopen(argv[optind + 1], "wb");
	if (!f || fwrite(out, 1, outn, f) != outn || fclose(f)) { perror(argv[optind + 1]); return 1; }
	if (!quiet)
		fprintf(stderr, "lxconv: %zu insns scanned; svc %zu, mrs tp %zu, msr tp %zu, x18 %zu (+%zu branch, %zu pc-rel), "
		                "unsupported %zu; stubs %llu bytes at 0x%llx\n", st.scanned_insns, st.svc, st.mrs_tp, st.msr_tp,
		        st.x18, st.x18_branch, st.x18_pcrel, st.unsupported, (unsigned long long)st.stub_size,
		        (unsigned long long)st.stub_vaddr);
	free(in); free(out);
	return 0;
}

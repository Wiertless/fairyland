// Logging + dispatch for Swift (Swift cannot call or implement C variadic functions).
#include "spikes.h"
#include "run.h"
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <limits.h>
#include <unistd.h>

static int log_fd = -1;
static spike_sink_fn sink;

void spike_log_init(const char *path, spike_sink_fn fn) {
	log_fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
	sink = fn;
}

__attribute__((format(printf, 1, 2))) static void spike_log(const char *fmt, ...) {
	char line[1200];
	time_t t = time(NULL); struct tm tm; localtime_r(&t, &tm);
	int n = (int)strftime(line, 16, "%H:%M:%S ", &tm);
	va_list ap; va_start(ap, fmt); vsnprintf(line + n, sizeof line - n - 1, fmt, ap); va_end(ap);
	size_t len = strlen(line);
	line[len] = '\n';
	if (log_fd >= 0) write(log_fd, line, len + 1);  // (what is written outlives this process, not a crash of iOS)
	line[len] = 0;
	if (sink) sink(line);
}

void spike_run(enum spike_id id, const struct spike_signer *signer, const char *workdir) {
	char path[1024];
	struct spike_signer copy = *signer, *s = &copy;
	if (id == SPIKE_S1 || id == SPIKE_S2 || id == SPIKE_S2M || id == SPIKE_S4 || id == SPIKE_M2 || id == SPIKE_TERM || id == SPIKE_LXCHILD || id == SPIKE_BENCH || id == SPIKE_JIT) spike_borrow_own_entitlements(spike_log, s);
	switch (id) {
	case SPIKE_S3A: spike_s3a(spike_log); break;
	case SPIKE_S3B: spike_s3b(spike_log); break;
	case SPIKE_S3C: spike_s3c(spike_log); break;
	case SPIKE_S1:
		// Unique name per run: dyld caches images by path.
		snprintf(path, sizeof path, "%s/s1-%u.dylib", workdir, arc4random());
		spike_s1(spike_log, s, path);
		break;
	case SPIKE_S2:  snprintf(path, sizeof path, "%s/s2-%u.elf", workdir, arc4random()); spike_s2(spike_log, s, path, 0); break;
	case SPIKE_S2M: snprintf(path, sizeof path, "%s/s2m-%u.bin", workdir, arc4random()); spike_s2(spike_log, s, path, 1); break;
	case SPIKE_S5: {
		// Host side only starts things; its summary is logged ~25 s later. Shared files live in Documents.
		snprintf(path, sizeof path, "%s/../../Documents", workdir);  // workdir = <container>/tmp/spike
		char real[1024];
		spike_s5(realpath(path, real) ? real : path);
		return;
	}
	case SPIKE_S6: {
		snprintf(path, sizeof path, "%s/../../Documents", workdir);
		char real[1024];
		spike_s6(realpath(path, real) ? real : path);
		return;
	}
	case SPIKE_S9: {
		snprintf(path, sizeof path, "%s/../../Documents", workdir);
		char real[1024];
		spike_s9(realpath(path, real) ? real : path);
		return;
	}
	case SPIKE_S7: spike_mem_probe("S7 app"); break;
	case SPIKE_TXM: spike_txm(spike_log); break;
	case SPIKE_S11: {
		snprintf(path, sizeof path, "%s/../../Documents", workdir);
		char real[1024];
		spike_s11_host(realpath(path, real) ? real : path);
		return;  // the extension logs its own "S11 ext done"
	}
	case SPIKE_LXCHILD: spike_lxchild(spike_log, s); break;
	case SPIKE_TERM: {
		char docs[1024], lib[1024], real[1024], real2[1024];
		snprintf(docs, sizeof docs, "%s/../../Documents", workdir);
		snprintf(lib, sizeof lib, "%s/../../Library", workdir);
		spike_term(spike_log, s, realpath(docs, real) ? real : docs, realpath(lib, real2) ? real2 : lib);
		break;
	}
	case SPIKE_BENCH: {
		char docs[1024], lib[1024], real[1024], real2[1024];
		snprintf(docs, sizeof docs, "%s/../../Documents", workdir);
		snprintf(lib, sizeof lib, "%s/../../Library", workdir);
		spike_bench(spike_log, s, realpath(docs, real) ? real : docs, realpath(lib, real2) ? real2 : lib);
		break;
	}
	case SPIKE_JIT:
	case SPIKE_M2: {
		char docs[1024], lib[1024], real[1024], real2[1024];
		snprintf(docs, sizeof docs, "%s/../../Documents", workdir);
		snprintf(lib, sizeof lib, "%s/../../Library", workdir);
		(id == SPIKE_JIT ? spike_jit : spike_m2)(spike_log, s, realpath(docs, real) ? real : docs, realpath(lib, real2) ? real2 : lib);
		break;
	}
	case SPIKE_S4: {
		snprintf(path, sizeof path, "%s/../../Documents", workdir);
		char real[1024];
		spike_s4(spike_log, s, realpath(path, real) ? real : path, workdir);
		break;
	}
	}
	spike_log("---- done ----");
}

void spike_note(const char *msg) { spike_log("%s", msg); }

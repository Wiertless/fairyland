#ifndef SPIKES_RUN_H
#define SPIKES_RUN_H
#include "spikes.h"

typedef void (*spike_sink_fn)(const char *line);
enum spike_id { SPIKE_S1, SPIKE_S2, SPIKE_S2M, SPIKE_S3A, SPIKE_S3B, SPIKE_S3C, SPIKE_S5, SPIKE_S7, SPIKE_S6, SPIKE_S9, SPIKE_S4, SPIKE_M2 };

void spike_log_init(const char *path, spike_sink_fn fn);
void spike_note(const char *msg);
size_t spike_mem_probe(const char *who);
void spike_s5(const char *docs_dir);
void spike_s6(const char *docs_dir);
void spike_s9(const char *docs_dir);
void spike_s9_ext(int idx);
void spike_s5_ext(int idx, const char *docs);
void spike_s5_ext_aux(int idx, void *context, int s6);  // context: the request's NSExtensionContext
void spike_s5_ext_xpc(int idx, void *endpoint);  // endpoint: NSXPCListenerEndpoint from the host
void spike_run(enum spike_id id, const struct spike_signer *s, const char *workdir);
#endif

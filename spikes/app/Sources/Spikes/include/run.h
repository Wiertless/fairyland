#ifndef SPIKES_RUN_H
#define SPIKES_RUN_H
#include "spikes.h"

typedef void (*spike_sink_fn)(const char *line);
enum spike_id { SPIKE_S1, SPIKE_S2, SPIKE_S2M, SPIKE_S3A, SPIKE_S3B, SPIKE_S3C };

void spike_log_init(const char *path, spike_sink_fn fn);
void spike_note(const char *msg);
void spike_run(enum spike_id id, const struct spike_signer *s, const char *workdir);
#endif

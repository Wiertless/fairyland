#ifndef SPIKES_RUN_H
#define SPIKES_RUN_H
#include "spikes.h"

typedef void (*spike_sink_fn)(const char *line);
enum spike_id { SPIKE_S1, SPIKE_S2, SPIKE_S2M, SPIKE_S3A, SPIKE_S3B, SPIKE_S3C, SPIKE_S5, SPIKE_S7, SPIKE_S6, SPIKE_S9, SPIKE_S4, SPIKE_M2, SPIKE_TERM, SPIKE_LXCHILD, SPIKE_BENCH, SPIKE_TXM, SPIKE_S11, SPIKE_JIT };

void spike_log_init(const char *path, spike_sink_fn fn);
void spike_note(const char *msg);
size_t spike_mem_probe(const char *who);
void spike_s5(const char *docs_dir);
void spike_s6(const char *docs_dir);
void spike_s9(const char *docs_dir);
void spike_s9_ext(int idx);
void spike_s5_ext(int idx, const char *docs);
// S11 (docs/JIT.md §6): ext 0 = app, 1 = extension; the host variant then starts one extension.
void spike_s11(int ext);
void spike_s11_host(const char *docs);
void spike_s5_ext_aux(int idx, void *context, int s6);  // context: the request's NSExtensionContext
void spike_s5_ext_xpc(int idx, void *endpoint);  // endpoint: NSXPCListenerEndpoint from the host
void spike_run(enum spike_id id, const struct spike_signer *s, const char *workdir);
// Terminal (lxk tty): UI fd to read guest output from, keystrokes in, output post-processing, window size.
int spike_term_open(void);
void spike_term_input(const char *b, size_t n);
size_t spike_term_output(const char *in, size_t n, char *out, size_t cap);
void spike_term_resize(int rows, int cols);
// lxk child process (extension side): fetch the job from the app, then run(SPIKE_LXCHILD).
int spike_lxchild_prepare(void *context, int job, const char *lib);  // job -1: wait as a spare, -2: as a recycled one
int spike_lxchild_recycle(void);
// display.m: lxk_config.present for the app (kernel server), and the DRM mode from the window size.
struct lxk_config;
// lxk's sound card on the iPad's audio (audio.m): cfg->audio_start / audio_stop
int spike_audio_start(const struct lxk_config *cfg, int token, unsigned rate, unsigned channels, int format);
void spike_audio_stop(const struct lxk_config *cfg, int token);
void spike_keep_running(int on);  // play silence, so that iOS does not suspend the app in the background
void spike_display_present(const struct lxk_config *cfg, int fd, unsigned w, unsigned h, unsigned pitch,
                           unsigned format, unsigned offset);
void spike_display_init(void);  // after SPIKE_LXCHILD: 0 = this process may take another job
void spike_lxchild(spike_log_fn log, const struct spike_signer *s);
void spike_txm(spike_log_fn log);
#endif

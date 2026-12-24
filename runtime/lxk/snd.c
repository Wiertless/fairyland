// A virtual sound card with the kernel's ALSA interface: card 0 with /dev/snd/{controlC0,pcmC0D0p,pcmC0D0c,timer},
// one playback and one capture substream, a mixer (Master, Capture) and the PCM slave timer alsa-lib's dmix and
// dsnoop poll. Stock alsa-lib, PipeWire and PulseAudio use it as they use a real card.
// All state lives in the kernel server. An open file is a socket pair: the guest's fd is one end, which names the
// server's object (SO_SNDTIMEO, as events.c) and so follows dup, fork, exec and SCM_RIGHTS; the server's end sees
// EOF once every copy is closed. The socket is also how poll/epoll see readiness: a playback fd is made unwritable
// by filling its send buffer (the server empties its end to make it writable again); capture, control and timer fds
// are readable while the server has a byte queued.
// The DMA buffer is a shared file that guests mmap; read/write ioctls copy into it in the calling process. The DMA
// pointer moves when the host takes (or gives) frames (lxk_audio_io), else on the clock.
// Mapping status and control is refused (ENXIO), as on non-coherent machines: alsa-lib then uses SYNC_PTR.
// Semantics follow Linux sound/core (pcm_native.c, pcm_lib.c, timer.c); struct layouts are aarch64's.
#include "lxk.h"
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define CARD_ID "Fairyland"
// The driver name picks alsa-lib's card configuration (/usr/share/alsa/cards): an unknown name gets "default" =
// plughw, one player at a time. FM801's is the plain one: default = plug -> dmix / dsnoop, no extra controls.
#define CARD_DRIVER "FM801"
#define CARD_NAME "Fairyland audio"
#define PCM_NAME "Fairyland PCM"
#define AUDIO_GID 18  // Alpine's audio group (devtmpfs: root:audio 0660)

enum { PLAY, CAPT };
// states (SNDRV_PCM_STATE_*); SUSPENDED never happens: a host that cannot play leaves the streams to the clock
enum { ST_OPEN, ST_SETUP, ST_PREPARED, ST_RUNNING, ST_XRUN, ST_DRAINING, ST_PAUSED, ST_SUSPENDED };
enum { ACC_MMAP_I, ACC_MMAP_N, ACC_MMAP_X, ACC_RW_I, ACC_RW_N };
enum { FMT_S16 = 2, FMT_S32 = 10, FMT_FLOAT = 14 };
#define HW_INFO (0x1 /* MMAP */ | 0x2 /* MMAP_VALID */ | 0x100 /* INTERLEAVED */ | 0x200 /* NONINTERLEAVED */ | \
                 0x10000 /* BLOCK_TRANSFER */ | 0x80000 /* PAUSE */)

// Requests to the server (struct lx_ipc; id: the file's)
enum { SND_OPEN, SND_AVAIL, SND_PROC, SND_HW_PARAMS, SND_HW_FREE, SND_SW_PARAMS, SND_STATUS, SND_DELAY, SND_HWSYNC,
       SND_SYNC_PTR, SND_TTSTAMP, SND_PREPARE, SND_RESET, SND_START, SND_DROP, SND_DRAIN, SND_PAUSE, SND_XRUN, SND_REWIND,
       SND_FORWARD, SND_RESERVE, SND_COMMIT, SND_BUFFER, SND_LAYOUT, SND_ELEM_READ, SND_ELEM_WRITE, SND_SUBSCRIBE,
       SND_EVENTS, SND_TREAD, SND_TSELECT, SND_TINFO, SND_TPARAMS, SND_TSTART, SND_TCONTINUE, SND_TSTOP, SND_TSTATUS,
       SND_TREADQ };

// ---- ALSA's structs (aarch64; sizes checked against <sound/asound.h>) ----
struct l_ts { int64_t sec, nsec; };
struct l_interval { uint32_t min, max, flags; };  // openmin 1, openmax 2, integer 4, empty 8
struct l_mask { uint32_t bits[8]; };
struct l_hw_params {
	uint32_t flags;
	struct l_mask masks[3], mres[5];
	struct l_interval iv[12], ires[9];
	uint32_t rmask, cmask, info, msbits, rate_num, rate_den;
	uint64_t fifo_size;
	uint8_t sync[16], reserved[48];
};
struct l_sw_params {
	int32_t tstamp_mode;
	uint32_t period_step, sleep_min;
	uint64_t avail_min, xfer_align, start_threshold, stop_threshold, silence_threshold, silence_size, boundary;
	uint32_t proto, tstamp_type;
	uint8_t reserved[56];
};
struct l_status {
	int32_t state, pad1;
	struct l_ts trigger_tstamp, tstamp;
	uint64_t appl_ptr, hw_ptr;
	int64_t delay;
	uint64_t avail, avail_max, overrange;
	int32_t suspended_state;
	uint32_t audio_tstamp_data;
	struct l_ts audio_tstamp, driver_tstamp;
	uint32_t audio_tstamp_accuracy;
	uint8_t reserved[20];
};
struct l_sync_ptr {
	uint32_t flags, pad;
	union { struct { int32_t state, pad1; uint64_t hw_ptr; struct l_ts tstamp; int32_t suspended_state, pad3;
	                 struct l_ts audio_tstamp; } st; uint8_t res[64]; } s;
	union { struct { uint64_t appl_ptr, avail_min; } ct; uint8_t res[64]; } c;
};
struct l_pcm_info {
	uint32_t device, subdevice;
	int32_t stream, card;
	char id[64], name[80], subname[32];
	int32_t dev_class, dev_subclass;
	uint32_t subdevices_count, subdevices_avail;
	uint8_t pad1[16], reserved[64];
};
struct l_channel_info { uint32_t channel, pad; int64_t offset; uint32_t first, step; };
struct l_xferi { int64_t result; void *buf; uint64_t frames; };  // xfern: buf is the array of channel pointers
struct l_card_info {
	int32_t card, pad;
	char id[16], driver[16], name[32], longname[80], reserved[16], mixername[80], components[128];
};
struct l_elem_id { uint32_t numid; int32_t iface; uint32_t device, subdevice; char name[44]; uint32_t index; };
struct l_elem_list { uint32_t offset, space, used, count; struct l_elem_id *pids; uint8_t reserved[50]; };
struct l_elem_info {
	struct l_elem_id id;
	int32_t type;
	uint32_t access, count;
	int32_t owner;
	union { struct { int64_t min, max, step; } integer; uint8_t reserved[128]; } value;
	uint8_t reserved[64];
};
struct l_elem_value { struct l_elem_id id; uint32_t indirect, pad; int64_t value[128]; uint8_t reserved[128]; };
struct l_ctl_event { int32_t type; uint32_t mask; struct l_elem_id id; };
struct l_timer_id { int32_t dev_class, dev_sclass, card, device, subdevice; };
struct l_timer_info { uint32_t flags; int32_t card; char id[64], name[80]; uint64_t reserved0, resolution; uint8_t reserved[64]; };
struct l_timer_params { uint32_t flags, ticks, queue_size, reserved0, filter; uint8_t reserved[60]; };
struct l_timer_status { struct l_ts tstamp; uint32_t resolution, lost, overrun, queue; uint8_t reserved[64]; };
struct l_tread { int32_t event, pad1; struct l_ts tstamp; uint32_t val, pad2; };
_Static_assert(sizeof(struct l_hw_params) == 608 && sizeof(struct l_sw_params) == 136, "abi");
_Static_assert(sizeof(struct l_status) == 152 && sizeof(struct l_sync_ptr) == 136 && sizeof(struct l_pcm_info) == 288, "abi");
_Static_assert(sizeof(struct l_channel_info) == 24 && sizeof(struct l_xferi) == 24 && sizeof(struct l_card_info) == 376, "abi");
_Static_assert(sizeof(struct l_elem_list) == 80 && sizeof(struct l_elem_info) == 272 && sizeof(struct l_elem_value) == 1224, "abi");
_Static_assert(sizeof(struct l_ctl_event) == 72 && sizeof(struct l_timer_info) == 232 && sizeof(struct l_timer_params) == 80 &&
               sizeof(struct l_timer_status) == 96 && sizeof(struct l_tread) == 32, "abi");

// ---- hw_params refinement (client side: the constraints are constants) ----
// Parameter numbers (SNDRV_PCM_HW_PARAM_*): masks 0-2, intervals 8-19
enum { P_ACCESS, P_FORMAT, P_SUBFORMAT, P_SAMPLE_BITS = 8, P_FRAME_BITS, P_CHANNELS, P_RATE, P_PERIOD_TIME,
       P_PERIOD_SIZE, P_PERIOD_BYTES, P_PERIODS, P_BUFFER_TIME, P_BUFFER_SIZE, P_BUFFER_BYTES, P_TICK_TIME };
enum { OPENMIN = 1, OPENMAX = 2, INTEGER = 4, EMPTY = 8 };
typedef struct l_interval iv_t;

static uint32_t sat(uint64_t v) { return v > UINT32_MAX ? UINT32_MAX : (uint32_t)v; }
static int iv_empty(const iv_t *i) {
	return i->flags & EMPTY || i->min > i->max || (i->min == i->max && i->flags & (OPENMIN | OPENMAX));
}
// i := i ∩ v. -> 1 changed, 0 not, -EINVAL nothing left
static int iv_refine(iv_t *i, const iv_t *v) {
	int changed = 0;
	if (i->flags & EMPTY) return -22;
	if (i->min < v->min) { i->min = v->min; i->flags = (i->flags & ~OPENMIN) | (v->flags & OPENMIN); changed = 1; }
	else if (i->min == v->min && !(i->flags & OPENMIN) && v->flags & OPENMIN) { i->flags |= OPENMIN; changed = 1; }
	if (i->max > v->max) { i->max = v->max; i->flags = (i->flags & ~OPENMAX) | (v->flags & OPENMAX); changed = 1; }
	else if (i->max == v->max && !(i->flags & OPENMAX) && v->flags & OPENMAX) { i->flags |= OPENMAX; changed = 1; }
	if (!(i->flags & INTEGER) && v->flags & INTEGER) { i->flags |= INTEGER; changed = 1; }
	if (i->flags & INTEGER) {
		if (i->flags & OPENMIN) { if (i->min == UINT32_MAX) goto empty; i->min++; i->flags &= ~OPENMIN; }
		if (i->flags & OPENMAX) { if (!i->max) goto empty; i->max--; i->flags &= ~OPENMAX; }
	} else if (!(i->flags & (OPENMIN | OPENMAX)) && i->min == i->max) i->flags |= INTEGER;
	if (iv_empty(i)) goto empty;
	return changed;
empty:
	i->flags |= EMPTY;
	return -22;
}

// a * b / k (b NULL: 1; k must not be 0)
static iv_t iv_mul(const iv_t *a, const iv_t *b, uint32_t k) {
	iv_t c = {0};
	uint64_t lo = (uint64_t)a->min * (b ? b->min : 1), hi = (uint64_t)a->max * (b ? b->max : 1);
	int omin = a->flags & OPENMIN || (b && b->flags & OPENMIN), omax = a->flags & OPENMAX || (b && b->flags & OPENMAX);
	c.min = sat(lo / k);
	if (omin || lo % k) c.flags |= OPENMIN;
	c.max = sat(hi / k);
	if (hi % k && c.max != UINT32_MAX) { c.max++; c.flags |= OPENMAX; }
	else if (omax) c.flags |= OPENMAX;
	if (k == 1 && a->flags & INTEGER && (!b || b->flags & INTEGER)) c.flags |= INTEGER;
	return c;
}
// a * k / b
static iv_t iv_div(const iv_t *a, uint32_t k, const iv_t *b) {
	iv_t c = {0};
	uint64_t lo = (uint64_t)a->min * k, hi = (uint64_t)a->max * k;
	if (b->max) {
		c.min = sat(lo / b->max);
		if (lo % b->max || a->flags & OPENMIN || b->flags & OPENMAX) c.flags |= OPENMIN;
	} else c.min = UINT32_MAX;
	if (b->min) {
		c.max = sat(hi / b->min);
		if (hi % b->min && c.max != UINT32_MAX) { c.max++; c.flags |= OPENMAX; }
		else if (a->flags & OPENMAX || b->flags & OPENMIN) c.flags |= OPENMAX;
	} else c.max = UINT32_MAX;
	return c;
}

enum { MUL, DIV, MULK, MULDIVK };  // a*b, a/b, a*k/b, a*b/k
static const struct rule { uint8_t var, op, a, b; uint32_t k; } rules[] = {
	{P_SAMPLE_BITS, DIV, P_FRAME_BITS, P_CHANNELS, 1},
	{P_FRAME_BITS, MUL, P_SAMPLE_BITS, P_CHANNELS, 1},
	{P_FRAME_BITS, MULK, P_PERIOD_BYTES, P_PERIOD_SIZE, 8},
	{P_FRAME_BITS, MULK, P_BUFFER_BYTES, P_BUFFER_SIZE, 8},
	{P_CHANNELS, DIV, P_FRAME_BITS, P_SAMPLE_BITS, 1},
	{P_RATE, MULK, P_PERIOD_SIZE, P_PERIOD_TIME, 1000000},
	{P_RATE, MULK, P_BUFFER_SIZE, P_BUFFER_TIME, 1000000},
	{P_PERIODS, DIV, P_BUFFER_SIZE, P_PERIOD_SIZE, 1},
	{P_PERIOD_SIZE, DIV, P_BUFFER_SIZE, P_PERIODS, 1},
	{P_PERIOD_SIZE, MULK, P_PERIOD_BYTES, P_FRAME_BITS, 8},
	{P_PERIOD_SIZE, MULDIVK, P_PERIOD_TIME, P_RATE, 1000000},
	{P_BUFFER_SIZE, MUL, P_PERIOD_SIZE, P_PERIODS, 1},
	{P_BUFFER_SIZE, MULK, P_BUFFER_BYTES, P_FRAME_BITS, 8},
	{P_BUFFER_SIZE, MULDIVK, P_BUFFER_TIME, P_RATE, 1000000},
	{P_BUFFER_BYTES, MULDIVK, P_BUFFER_SIZE, P_FRAME_BITS, 8},
	{P_PERIOD_BYTES, MULDIVK, P_PERIOD_SIZE, P_FRAME_BITS, 8},
	{P_BUFFER_TIME, MULK, P_BUFFER_SIZE, P_RATE, 1000000},
	{P_PERIOD_TIME, MULK, P_PERIOD_SIZE, P_RATE, 1000000},
};
// The hardware: any rate the host can convert from, periods of 256 frames (5 ms) up
static const struct { uint8_t var; uint32_t min, max; } limits[] = {
	{P_CHANNELS, 1, 2}, {P_RATE, 8000, 96000}, {P_PERIOD_SIZE, 256, 65536}, {P_PERIODS, 2, 1024},
	{P_BUFFER_SIZE, 512, 1 << 20}, {P_BUFFER_BYTES, 1024, 512 << 10}, {P_PERIOD_BYTES, 512, 256 << 10},
	{P_SAMPLE_BITS, 16, 32},
};
#define ACCESS_BITS (1u << ACC_MMAP_I | 1u << ACC_MMAP_N | 1u << ACC_RW_I | 1u << ACC_RW_N)
#define FORMAT_BITS (1u << FMT_S16 | 1u << FMT_S32 | 1u << FMT_FLOAT)
static int width_of(int fmt) { return fmt == FMT_S16 ? 16 : 32; }
#define IV(p, v) (&(p)->iv[(v) - P_SAMPLE_BITS])

static int mask_refine(struct l_hw_params *p, int var, uint32_t allow) {
	struct l_mask *m = &p->masks[var];
	uint32_t old = m->bits[0], high = 0;
	for (int i = 1; i < 8; i++) high |= m->bits[i], m->bits[i] = 0;
	m->bits[0] &= allow;
	if (!m->bits[0]) return -22;
	if (m->bits[0] == old && !high) return 0;
	p->cmask |= 1u << var;
	return 0;
}

// Narrows p to what the card can do with what is left of each parameter, until nothing changes. 0 or -EINVAL.
static int refine(struct l_hw_params *p) {
	static const uint32_t allow[3] = {ACCESS_BITS, FORMAT_BITS, 1 /* STD */};
	for (int v = 0; v < 3; v++) if (mask_refine(p, v, allow[v])) return -22;
	for (int v = P_SAMPLE_BITS; v <= P_TICK_TIME; v++) if (iv_empty(IV(p, v))) return -22;
	static const uint8_t whole[] = {P_CHANNELS, P_BUFFER_SIZE, P_BUFFER_BYTES, P_SAMPLE_BITS, P_FRAME_BITS, P_PERIOD_SIZE, P_PERIODS};
	for (size_t i = 0; i < sizeof limits / sizeof *limits; i++) {
		int r = iv_refine(IV(p, limits[i].var), &(iv_t){limits[i].min, limits[i].max, 0});
		if (r < 0) return r;
		if (r) p->cmask |= 1u << limits[i].var;
	}
	for (size_t i = 0; i < sizeof whole; i++) {
		int r = iv_refine(IV(p, whole[i]), &(iv_t){0, UINT32_MAX, INTEGER});
		if (r < 0) return r;
		if (r) p->cmask |= 1u << whole[i];
	}
	for (int again = 1, pass = 0; again && pass < 100; pass++) {
		again = 0;
		// format <-> sample bits
		uint32_t fm = p->masks[P_FORMAT].bits[0];
		iv_t w = {UINT32_MAX, 0, INTEGER};
		for (int f = 0; f < 32; f++) {
			if (!(fm >> f & 1)) continue;
			uint32_t b = (uint32_t)width_of(f);
			iv_t t = *IV(p, P_SAMPLE_BITS);
			if (iv_refine(&t, &(iv_t){b, b, INTEGER}) < 0) { p->masks[P_FORMAT].bits[0] &= ~(1u << f); again = 1; p->cmask |= 2; continue; }
			if (b < w.min) w.min = b;
			if (b > w.max) w.max = b;
		}
		if (!p->masks[P_FORMAT].bits[0]) return -22;
		int r = iv_refine(IV(p, P_SAMPLE_BITS), &w);
		if (r < 0) return r;
		if (r) p->cmask |= 1u << P_SAMPLE_BITS, again = 1;
		for (size_t i = 0; i < sizeof rules / sizeof *rules; i++) {
			const struct rule *u = &rules[i];
			const iv_t *a = IV(p, u->a), *b = IV(p, u->b);
			iv_t c = u->op == MUL ? iv_mul(a, b, 1) : u->op == DIV ? iv_div(a, 1, b) : u->op == MULK ? iv_div(a, u->k, b)
			         : iv_mul(a, b, u->k);
			if ((r = iv_refine(IV(p, u->var), &c)) < 0) return r;
			if (r) p->cmask |= 1u << u->var, again = 1;
		}
	}
	return 0;
}

static uint32_t value_of(const iv_t *i) { return i->flags & OPENMIN && !(i->flags & OPENMAX) ? i->max : i->min; }

// What refine and HW_PARAMS report once a parameter has one value
static void fixup(struct l_hw_params *p) {
	const iv_t *b = IV(p, P_SAMPLE_BITS), *r = IV(p, P_RATE);
	p->fifo_size = 0;
	p->info = HW_INFO;
	if (!p->msbits && b->min == b->max) p->msbits = b->min;
	if (!p->rate_den && r->min == r->max) p->rate_num = r->min, p->rate_den = 1;
}

static long hw_refine(struct l_hw_params *p) {
	p->info = 0;
	if (p->rmask & 1u << P_SAMPLE_BITS) p->msbits = 0;
	if (p->rmask & 1u << P_RATE) p->rate_num = p->rate_den = 0;
	if (refine(p)) return -22;
	p->rmask = 0;
	fixup(p);
	return 0;
}

// HW_PARAMS: as the kernel, fix access, format, subformat, then min channels, min rate, min period time, max buffer
// size, min tick time
static long hw_choose(struct l_hw_params *p) {
	p->rmask = ~0u;
	p->msbits = p->rate_num = p->rate_den = 0;
	if (refine(p)) return -22;
	static const uint8_t order[] = {P_ACCESS, P_FORMAT, P_SUBFORMAT, P_CHANNELS, P_RATE, P_PERIOD_TIME, P_BUFFER_SIZE, P_TICK_TIME};
	for (size_t k = 0; k < sizeof order; k++) {
		int v = order[k];
		if (v < P_SAMPLE_BITS) {
			uint32_t *m = &p->masks[v].bits[0], one = *m & -*m;
			if (*m != one) *m = one, p->cmask |= 1u << v;
		} else {
			iv_t *i = IV(p, v);
			iv_t old = *i;
			if (v == P_BUFFER_SIZE) {  // the largest
				if (i->flags & OPENMAX) i->min = i->max - 1, i->flags |= OPENMIN;
				else i->min = i->max, i->flags &= ~OPENMIN;
			} else {
				if (i->flags & OPENMIN) i->max = i->min + 1, i->flags |= OPENMAX;
				else i->max = i->min, i->flags &= ~OPENMAX;
			}
			if (memcmp(&old, i, sizeof old)) p->cmask |= 1u << v;
		}
		if (refine(p)) return -22;
	}
	p->rmask = 0;
	fixup(p);
	return 0;
}

// ---- server state ----
struct pcm {
	int refs, state;
	// hw params
	int access, format, channels;
	uint32_t rate, frame_bytes;
	uint64_t period, periods, size, boundary;
	// sw params
	int tstamp_mode, tstamp_type;
	uint32_t period_step;
	uint64_t avail_min, start_thr, stop_thr, sil_thr, sil_size;
	uint64_t appl, hw;  // modulo boundary
	uint64_t pos;       // frames the DMA moved since prepare
	uint64_t sil_filled, avail_max;
	struct l_ts trigger, tstamp;
	uint64_t moved_ns, chunk, latency;  // of the last move: when, how many frames, the host's delay behind them
	int fd;
	uint8_t *buf;
	size_t buf_len;
	uint64_t gen;  // of the buffer, never reused
};

struct file {
	int id, which, w;  // which: LX_SND_*; w: the server's end
	int ready;         // what the guest's end was last made
	int subscribed;    // control: events wanted
	uint32_t changed;  // control: numids with an event queued
	// timer
	int tread, sel, running;  // sel: stream, -1 none
	uint32_t tflags, ticks, filter, acc;
	struct l_tread q[8];
	int nq;
	struct file *next;
};

static pthread_mutex_t sl = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t clock_cv = PTHREAD_COND_INITIALIZER;
static struct pcm pcms[2] = {{.fd = -1}, {.fd = -1}};
static struct file *files;
static int next_id = 1, eofq = -1;
static uint64_t next_gen = 1;
static int64_t vol[4] = {100, 100, 100, 100}, sw[4] = {1, 1, 1, 1};  // playback L R, capture L R
// The host's stream per direction: token 0 = none
static struct host { int token, format, channels; uint32_t rate; uint64_t seen_ns, idle_ns; } hosts[2];
static int next_token = 2;
static dispatch_queue_t hq;
// The host's hooks, copied at an open: lxk_cfg may be gone (lxk_run returned) while a stream still winds down
static struct lxk_config host_cfg;

static uint64_t now_ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static struct l_ts stamp(const struct pcm *p) {  // the clock the guest asked for (TTSTAMP), as the guest reads it
	struct timespec ts = {0};
	lx_clock_gettime(p->tstamp_type == 0 ? 0 : p->tstamp_type == 1 ? 1 : 4, &ts);
	return (struct l_ts){ts.tv_sec, ts.tv_nsec};
}

static uint64_t avail_of(int s) {
	const struct pcm *p = &pcms[s];
	if (!p->boundary) return 0;
	int64_t a = (int64_t)(s == PLAY ? p->hw + p->size - p->appl : p->hw - p->appl);
	if (a < 0) a += (int64_t)p->boundary;
	else if ((uint64_t)a >= p->boundary) a -= (int64_t)p->boundary;
	return (uint64_t)a;
}
// frames queued for the DMA (playback) / room for it (capture); negative after an underrun
static int64_t hw_avail(int s) { return (int64_t)pcms[s].size - (int64_t)avail_of(s); }
// the DMA runs (a draining capture stream's is stopped)
static int running(const struct pcm *p) { return p->state == ST_RUNNING || (p->state == ST_DRAINING && p == &pcms[PLAY]); }

// ---- readiness ----
static void drain_sock(int fd) {
	char b[1024];
	while (fd >= 0 && recv(fd, b, sizeof b, MSG_DONTWAIT) > 0) {}
}
static void set_readable(struct file *f, int on, int fd) {  // fd: the guest's end, or -1
	if (on) {
		if (!f->ready) (void)!send(f->w, "", 1, MSG_DONTWAIT), f->ready = 1;
	} else if (f->ready && fd >= 0) drain_sock(fd), f->ready = 0;
}
// The guest's end may be blocking: LX_SEND_NOW. [VERIFY] on macOS and iOS: one send of the buffer's size fits whole
// into an empty socket, and leaves it unwritable until the server reads it
#define FILL 4096
static void set_writable(struct file *f, int on, int fd) {
	if (on) {
		if (!f->ready) drain_sock(f->w), f->ready = 1;
	} else if (f->ready && fd >= 0) {
		static const char junk[FILL];
		(void)!send(fd, junk, sizeof junk, LX_SEND_NOW);
		f->ready = 0;
	}
}

static int pcm_ready(int s) {  // as snd_pcm_poll (errors count: they make the fd ready)
	const struct pcm *p = &pcms[s];
	switch (p->state) {
	case ST_RUNNING: case ST_PREPARED: case ST_PAUSED: return avail_of(s) >= p->avail_min;
	case ST_DRAINING: return s == CAPT;
	}
	return 1;
}
// Brings every fd of stream s up to date. One whose guest end is at hand (fd) can also be made not ready.
static void poke(int s, const struct file *mine, int fd) {
	int r = pcm_ready(s);
	for (struct file *f = files; f; f = f->next) {
		if (f->which != s) continue;
		if (s == PLAY) set_writable(f, r, f == mine ? fd : -1);
		else set_readable(f, r, f == mine ? fd : -1);
	}
}

// ---- timer ----
static uint32_t resolution(const struct pcm *p) { return p->rate ? (uint32_t)(p->period * 1000000000ull / p->rate) : 0; }
static void timer_queue(struct file *f, int event, uint32_t val, const struct pcm *p) {
	struct l_tread *last = f->nq ? &f->q[f->nq - 1] : NULL;
	if (event == 1 /* TICK */ && last && last->event == 1) last->val += val, last->tstamp = stamp(p);
	else if (f->nq < 8) f->q[f->nq++] = (struct l_tread){.event = event, .tstamp = stamp(p), .val = val};
	else return;
	(void)!send(f->w, "", 1, MSG_DONTWAIT);  // every event an edge (EPOLLET)
	f->ready = 1;
}
// PCM events 12 MSTART, 13 MSTOP, 14 MCONTINUE, 15 MPAUSE reach running instances that asked for them
static void notify(int s, int event) {
	for (struct file *f = files; f; f = f->next)
		if (f->which == LX_SND_TIMER && f->sel == s && f->running && f->tread && f->filter >> event & 1)
			timer_queue(f, event, event == 12 || event == 14 ? resolution(&pcms[s]) : 0, &pcms[s]);
}
static void tick(int s, uint32_t periods) {
	for (struct file *f = files; f; f = f->next) {
		if (f->which != LX_SND_TIMER || f->sel != s || !f->running || !f->ticks) continue;
		f->acc += periods;
		if (f->acc < f->ticks) continue;
		uint32_t n = f->acc - f->acc % f->ticks;
		f->acc %= f->ticks;
		if (!(f->tflags & 1 /* AUTO */)) f->running = 0;
		if (!f->tread || f->filter & 2) timer_queue(f, 1, n, &pcms[s]);
	}
}

// ---- the host's stream ----
static void host_kick(int s);
static void set_state(int s, int state) {
	struct pcm *p = &pcms[s];
	int was = running(p);
	p->state = state;
	if (running(p) != was) {
		if (!was) hosts[s].seen_ns = p->moved_ns = now_ns();  // time for the host to start before the clock takes over
		host_kick(s);
		pthread_cond_signal(&clock_cv);
	}
}
// snd_pcm_stop: a running or draining stream stops in `state`
static void stop(int s, int state) {
	struct pcm *p = &pcms[s];
	if (p->state == state) return;
	p->trigger = stamp(p);
	p->tstamp = p->trigger;
	set_state(s, state);
	notify(s, 13);
}

// Silence in the ring, `frames` from frame `at` (all three formats: zero bytes)
static void silence(struct pcm *p, uint64_t at, uint64_t frames) {
	if (frames > p->size) frames = p->size;
	while (frames) {
		uint64_t o = at % p->size, n = frames < p->size - o ? frames : p->size - o;
		if (p->access == ACC_MMAP_N || p->access == ACC_RW_N) {
			size_t sample = p->frame_bytes / (size_t)p->channels, plane = sample * p->size;
			for (int c = 0; c < p->channels; c++) memset(p->buf + c * plane + o * sample, 0, n * sample);
		} else memset(p->buf + o * p->frame_bytes, 0, n * p->frame_bytes);
		at += n, frames -= n;
	}
}
// SW_PARAMS silencing ahead of the application pointer (silence_size < boundary; the dmix way is in move())
static void silence_ahead(int s) {
	struct pcm *p = &pcms[s];
	if (s != PLAY || !p->sil_size || p->sil_size >= p->boundary || !p->buf) return;
	int64_t queued = hw_avail(s);
	if (queued < 0) queued = 0;
	uint64_t dist = (uint64_t)queued + p->sil_filled;
	if (dist >= p->sil_thr) return;
	uint64_t n = p->sil_thr - dist < p->sil_size ? p->sil_thr - dist : p->sil_size;
	if (dist + n > p->size) n = p->size - dist;
	silence(p, p->appl + p->sil_filled, n);
	p->sil_filled += n;
}
static void set_appl(int s, uint64_t appl) {
	struct pcm *p = &pcms[s];
	uint64_t fwd = (appl + p->boundary - p->appl) % p->boundary;
	p->sil_filled = fwd < p->sil_filled && fwd <= p->size ? p->sil_filled - fwd : 0;
	p->appl = appl;
}

static float gain(int c) {  // -50 dB .. 0 dB in 0.5 dB steps, 0 = mute (the TLV below)
	return !sw[c] || !vol[c] ? 0 : vol[c] >= 100 ? 1 : powf(10, (float)(vol[c] - 100) * 0.5f / 20);
}
static void scale(void *dst, const void *src, size_t samples, int format, float g) {
	size_t bytes = samples * (size_t)width_of(format) / 8;
	if (!src || g == 0) { memset(dst, 0, bytes); return; }
	if (g == 1) { memcpy(dst, src, bytes); return; }
	for (size_t i = 0; i < samples; i++)
		if (format == FMT_S16) ((int16_t *)dst)[i] = (int16_t)((float)((const int16_t *)src)[i] * g);
		else if (format == FMT_S32) ((int32_t *)dst)[i] = (int32_t)((double)((const int32_t *)src)[i] * g);
		else ((float *)dst)[i] = ((const float *)src)[i] * g;
}
// n frames between ring frame `at` and the host's interleaved buffer h (NULL: nobody there)
static void copy_frames(int s, uint64_t at, uint8_t *h, uint64_t n) {
	struct pcm *p = &pcms[s];
	int ch = p->channels, cg = s == PLAY ? 0 : 2, planar = p->access == ACC_MMAP_N || p->access == ACC_RW_N;
	size_t sample = p->frame_bytes / (size_t)ch;
	float g0 = gain(cg), g1 = ch > 1 ? gain(cg + 1) : g0;
	if (!planar && g0 == g1) {
		if (s == PLAY) { if (h) scale(h, p->buf + at * p->frame_bytes, n * (size_t)ch, p->format, g0); }
		else scale(p->buf + at * p->frame_bytes, h, n * (size_t)ch, p->format, g0);
		return;
	}
	for (uint64_t i = 0; i < n; i++)
		for (int c = 0; c < ch; c++) {
			uint8_t *r = planar ? p->buf + (size_t)c * sample * p->size + (at + i) * sample
			                    : p->buf + (at + i) * p->frame_bytes + (size_t)c * sample;
			uint8_t *o = h ? h + i * p->frame_bytes + (size_t)c * sample : NULL;
			if (s == CAPT) scale(r, o, 1, p->format, c ? g1 : g0);
			else if (o) scale(o, r, 1, p->format, c ? g1 : g0);
		}
}

// The DMA: up to `frames` move between the ring and h
static void move(int s, uint8_t *h, uint64_t frames, uint64_t latency) {
	struct pcm *p = &pcms[s];
	if (!(p->state == ST_RUNNING || (s == PLAY && p->state == ST_DRAINING)) || !p->buf) return;
	uint64_t n = frames;
	// a stream that stops at an underrun must not play what is past the application pointer
	if (p->stop_thr <= p->size || p->state == ST_DRAINING) {
		int64_t left = hw_avail(s);
		if (left < 0) left = 0;
		if (n > (uint64_t)left) n = (uint64_t)left;
	}
	uint64_t old = p->pos;
	for (uint64_t done = 0; done < n;) {
		uint64_t o = (p->hw + done) % p->size, k = n - done < p->size - o ? n - done : p->size - o;
		copy_frames(s, o, h ? h + done * p->frame_bytes : NULL, k);
		if (s == PLAY && p->sil_size >= p->boundary) silence(p, o, k);  // dmix: played frames are silenced at once
		done += k;
	}
	p->hw = (p->hw + n) % p->boundary;
	p->pos += n;
	p->chunk = n;
	p->latency = latency;
	p->moved_ns = now_ns();
	p->tstamp = stamp(p);
	uint64_t a = avail_of(s);
	if (a > p->avail_max) p->avail_max = a;
	if (p->period && p->pos / p->period != old / p->period) tick(s, (uint32_t)(p->pos / p->period - old / p->period));
	if (p->state == ST_DRAINING) { if (a >= p->size) stop(s, ST_SETUP); }
	else if (a >= p->stop_thr) stop(s, ST_XRUN);
	else silence_ahead(s);
	poke(s, NULL, -1);
}

void lxk_audio_io(int token, void *buf, uint32_t frames, uint32_t latency) {
	int s = token & 1;
	pthread_mutex_lock(&sl);
	struct host *h = &hosts[s];
	const struct pcm *p = &pcms[s];
	if (token && h->token == token) {
		h->seen_ns = now_ns();
		// a stream set up anew since the host opened plays nothing until the host has reopened
		if (p->format == h->format && p->channels == h->channels && p->rate == h->rate) move(s, buf, frames, latency);
	}
	pthread_mutex_unlock(&sl);
}

// Opens or closes the host's stream to match the guest's. On hq only, and never under sl while calling the host
// (its stop may wait for the thread that is in lxk_audio_io).
static void host_sync(int s) {
	pthread_mutex_lock(&sl);
	const struct lxk_config cfg = host_cfg;
	if (!cfg.audio_start) { pthread_mutex_unlock(&sl); return; }
	struct host *h = &hosts[s];
	struct pcm *p = &pcms[s];
	int want = running(p), same = h->format == p->format && h->channels == p->channels && h->rate == p->rate;
	uint64_t now = now_ns();
	if (h->token && (!want || !same)) {
		// idle: kept for a moment, so that an xrun or the next file does not restart the device
		if (!want && (!h->idle_ns || now - h->idle_ns < 400000000u)) {
			if (!h->idle_ns) h->idle_ns = now;
			dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 500000000), hq, ^{ host_sync(s); });
			pthread_mutex_unlock(&sl);
			return;
		}
		int old = h->token;
		h->token = 0;
		pthread_mutex_unlock(&sl);
		if (cfg.audio_stop) cfg.audio_stop(&cfg, old);
		pthread_mutex_lock(&sl);
		want = running(p);
	}
	h->idle_ns = 0;
	if (!want || h->token) { pthread_mutex_unlock(&sl); return; }
	int token = next_token | s;
	next_token += 2;
	h->token = token;
	h->format = p->format, h->channels = p->channels, h->rate = p->rate;
	h->seen_ns = now_ns();
	uint32_t rate = p->rate, ch = (uint32_t)p->channels;
	int fmt = p->format == FMT_S16 ? LXK_AUDIO_S16 : p->format == FMT_S32 ? LXK_AUDIO_S32 : LXK_AUDIO_FLOAT;
	pthread_mutex_unlock(&sl);
	int r = cfg.audio_start(&cfg, token, rate, ch, fmt);
	if (r) LOG("[lxk] sound: the host cannot %s %u Hz, %u channels: %d (running on the clock)", s ? "record" : "play", rate, ch, r);
}
static void host_kick(int s) { if (hq) dispatch_async(hq, ^{ host_sync(s); }); }

// Moves the DMA of streams the host does not serve: no hook, a failed start, an interruption, the background.
static void *clock_main(void *arg) {
	(void)arg;
	uint64_t last[2] = {0}, rem[2] = {0};
	pthread_mutex_lock(&sl);
	for (;;) {
		if (!running(&pcms[PLAY]) && !running(&pcms[CAPT])) {
			last[0] = last[1] = 0;
			pthread_cond_wait(&clock_cv, &sl);
			continue;
		}
		uint64_t now = now_ns();
		for (int s = 0; s < 2; s++) {
			const struct pcm *p = &pcms[s];
			if (!running(p)) { last[s] = 0; continue; }
			int hosted = host_cfg.audio_start && now - hosts[s].seen_ns < 200000000u;
			if (!hosted && last[s]) {
				uint64_t dt = now - last[s] < 100000000u ? now - last[s] : 100000000u;  // a frozen app does not jump
				uint64_t t = dt * p->rate + rem[s];
				rem[s] = t % 1000000000u;
				move(s, NULL, t / 1000000000u, 0);
			} else if (!last[s]) rem[s] = 0;
			last[s] = now;
		}
		pthread_mutex_unlock(&sl);
		usleep(4000);
		pthread_mutex_lock(&sl);
	}
	return NULL;
}

// ---- files ----
static struct file *file_of(int id) {
	struct file *f = files;
	while (f && f->id != id) f = f->next;
	return f;
}

static void release(struct file *f) {  // caller holds sl
	for (struct file **p = &files; *p; p = &(*p)->next) if (*p == f) { *p = f->next; break; }
	close(f->w);
	if (f->which == LX_SND_PLAYBACK || f->which == LX_SND_CAPTURE) {
		struct pcm *p = &pcms[f->which];
		if (!--p->refs) {
			if (running(p)) stop(f->which, ST_SETUP);
			p->state = ST_OPEN;
			if (p->buf) munmap(p->buf, p->buf_len), p->buf = NULL;
			if (p->fd >= 0) close(p->fd), p->fd = -1;
			p->rate = 0;
		}
	}
	free(f);
}

// A guest end with no copy left: EV_EOF on the server's (edge triggered: what a playback fd was filled with is no news)
// [VERIFY] on macOS and iOS: a unix stream pair reports the peer's last close this way
static void *eof_main(void *arg) {
	(void)arg;
	for (;;) {
		struct kevent ev;
		if (kevent(eofq, NULL, 0, &ev, 1, NULL) < 1 || !(ev.flags & EV_EOF)) continue;
		pthread_mutex_lock(&sl);
		struct file *f = file_of((int)(intptr_t)ev.udata);
		if (f) release(f);
		pthread_mutex_unlock(&sl);
	}
	return NULL;
}

static void init_once(void) {  // caller holds sl
	if (eofq >= 0) return;
	eofq = kqueue();
	hq = dispatch_queue_create("lxk.sound", DISPATCH_QUEUE_SERIAL);
	pthread_t th;
	pthread_attr_t at;
	pthread_attr_init(&at);
	pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
	pthread_create(&th, &at, eof_main, NULL);
	pthread_create(&th, &at, clock_main, NULL);
	pthread_attr_destroy(&at);
}

// which: LX_SND_*; O_APPEND shares an open substream (dmix's and dsnoop's other clients)
static long srv_open(int which, int flags, int *fd_out) {
	init_once();
	if (lxk_cfg) host_cfg = *lxk_cfg;
	int pcm = which == LX_SND_PLAYBACK || which == LX_SND_CAPTURE, append = (flags & 02000) != 0;
	// one that was closed right before this open: its EOF may not have been seen yet (eof_main). Without it a program
	// that opens the device again with other settings finds it busy
	for (struct file *o = pcm && pcms[which].refs ? files : NULL, *nx; o; o = nx) {
		nx = o->next;
		if (o->which == which && lx_sock_shut(o->w) & 1) release(o);
	}
	if (pcm && append && !pcms[which].refs) return -77;  // EBADFD: dmix then opens as the first
	if (pcm && !append && pcms[which].refs) return -11;
	struct file *f = calloc(1, sizeof *f);
	int sv[2], one = 1;
	if (!f || socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) { free(f); return -24; }
	for (int i = 0; i < 2; i++) {
		fcntl(sv[i], F_SETFD, FD_CLOEXEC);
		setsockopt(sv[i], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
	}
	fcntl(sv[1], F_SETFL, O_NONBLOCK);
	int fill = FILL;  // what set_writable relies on
	setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &fill, sizeof fill);
	setsockopt(sv[1], SOL_SOCKET, SO_RCVBUF, &fill, sizeof fill);
	f->id = next_id++, f->which = which, f->w = sv[1], f->sel = -1;
	struct timeval tv = {.tv_sec = f->id, .tv_usec = LX_SND_MAGIC + which};
	struct kevent ev;
	EV_SET(&ev, sv[1], EVFILT_READ, EV_ADD | EV_CLEAR, 0, 0, (void *)(intptr_t)f->id);
	if (setsockopt(sv[0], SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv) || kevent(eofq, &ev, 1, NULL, 0, NULL)) {
		long e = lx_err(errno);
		close(sv[0]), close(sv[1]), free(f);
		return e;
	}
	if (which == LX_SND_PLAYBACK) f->ready = 1;  // a new socket is writable
	f->next = files;
	files = f;
	if (pcm) {
		struct pcm *p = &pcms[which];
		if (!p->refs++) *p = (struct pcm){.refs = 1, .state = ST_OPEN, .fd = -1};
		poke(which, NULL, -1);
	}
	*fd_out = sv[0];
	return 0;
}

// ---- PCM ioctls, server side ----
struct hwsel { int32_t access, format, channels; uint32_t rate; uint64_t period, periods, size; };

static long srv_hw_params(struct pcm *p, const struct hwsel *h) {
	if (p->state != ST_OPEN && p->state != ST_SETUP && p->state != ST_PREPARED) return -77;
	// shortcut: allowed while the buffer is mapped (Linux: EBADFD); old mappings keep the old buffer
	uint32_t fb = (uint32_t)(width_of(h->format) / 8 * h->channels);
	size_t len = ((size_t)h->size * fb + 0x3fff) & ~(size_t)0x3fff;
	int fd = lx_proc_tmp();
	if (fd < 0) return fd;
	void *b = ftruncate(fd, (off_t)len) ? MAP_FAILED : mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (b == MAP_FAILED) { close(fd); return -12; }
	if (p->buf) munmap(p->buf, p->buf_len);
	if (p->fd >= 0) close(p->fd);
	p->fd = fd, p->buf = b, p->buf_len = len, p->gen = next_gen++;
	p->access = h->access, p->format = h->format, p->channels = h->channels, p->rate = h->rate, p->frame_bytes = fb;
	p->period = h->period, p->periods = h->periods, p->size = h->size;
	p->boundary = h->size;
	while (p->boundary * 2 <= (uint64_t)INT64_MAX - h->size) p->boundary *= 2;
	p->tstamp_mode = 0, p->period_step = 1;
	p->avail_min = h->period, p->start_thr = 1, p->stop_thr = h->size, p->sil_thr = p->sil_size = 0;
	p->appl = p->hw = p->pos = p->sil_filled = 0;
	p->state = ST_SETUP;
	return 0;
}

static long srv_sw_params(int s, struct l_sw_params *w) {
	struct pcm *p = &pcms[s];
	if (p->state == ST_OPEN) return -77;
	if (w->tstamp_mode < 0 || w->tstamp_mode > 1 || (w->proto >= 0x2000c && w->tstamp_type > 2) || !w->avail_min) return -22;
	if (w->silence_size >= p->boundary ? w->silence_threshold != 0
	    : w->silence_size > w->silence_threshold || w->silence_threshold > p->size) return -22;
	p->tstamp_mode = w->tstamp_mode;
	if (w->proto >= 0x2000c) p->tstamp_type = (int)w->tstamp_type;
	p->period_step = w->period_step;
	p->avail_min = w->avail_min, p->start_thr = w->start_threshold, p->stop_thr = w->stop_threshold;
	p->sil_thr = w->silence_threshold, p->sil_size = w->silence_size;
	w->boundary = p->boundary;
	if (running(p)) {
		silence_ahead(s);
		if (p->state == ST_RUNNING && avail_of(s) >= p->stop_thr) { stop(s, ST_XRUN); return -32; }
	}
	return 0;
}

static long hwsync(int s) {
	switch (pcms[s].state) {
	case ST_DRAINING: return s == CAPT ? -77 : 0;
	case ST_RUNNING: case ST_PREPARED: case ST_PAUSED: return 0;
	case ST_SUSPENDED: return -86;
	case ST_XRUN: return -32;
	}
	return -77;
}

// Frames between the application and the speaker or microphone, `now`: what is queued, the host's delay, and what
// of the last chunk it took has not left yet (monotonic, and smooth between the host's calls)
static int64_t delay_of(int s, uint64_t now) {
	const struct pcm *p = &pcms[s];
	int64_t d = s == PLAY ? hw_avail(s) : (int64_t)avail_of(s);
	d += (int64_t)p->latency;
	if (s == PLAY && running(p)) {
		uint64_t gone = now > p->moved_ns ? (now - p->moved_ns) * p->rate / 1000000000u : 0;
		if (gone < p->chunk) d += (int64_t)(p->chunk - gone);
	}
	return d;
}

static void srv_status(int s, struct l_status *o) {
	struct pcm *p = &pcms[s];
	memset(o, 0, sizeof *o);
	o->state = p->state;
	if (p->state == ST_OPEN) return;
	o->trigger_tstamp = p->trigger;
	if (p->tstamp_mode) {
		o->tstamp = running(p) ? p->tstamp : stamp(p);  // running: when hw_ptr was read, so the pair is consistent
		o->driver_tstamp = o->tstamp;
		if (running(p) && p->rate) {
			uint64_t f = p->pos;
			o->audio_tstamp = (struct l_ts){(int64_t)(f / p->rate), (int64_t)(f % p->rate * 1000000000u / p->rate)};
		}
	}
	o->appl_ptr = p->appl, o->hw_ptr = p->hw;
	o->avail = avail_of(s);
	o->delay = running(p) ? delay_of(s, p->moved_ns) : 0;
	o->avail_max = p->avail_max;
	p->avail_max = 0;
}

static long srv_sync_ptr(int s, struct l_sync_ptr *y) {
	struct pcm *p = &pcms[s];
	uint32_t flags = y->flags;
	uint64_t appl = y->c.ct.appl_ptr, amin = y->c.ct.avail_min;
	if (flags & 1 /* HWSYNC */) { long e = hwsync(s); if (e) return e; }
	memset(y, 0, sizeof *y);
	y->flags = flags;
	if (!(flags & 2 /* APPL */)) {
		if (appl != p->appl) {
			if (appl >= p->boundary) return -22;
			set_appl(s, appl);
			silence_ahead(s);
		}
	}
	if (!(flags & 4 /* AVAIL_MIN */)) p->avail_min = amin;
	y->c.ct.appl_ptr = p->appl, y->c.ct.avail_min = p->avail_min;
	y->s.st.state = p->state;
	y->s.st.hw_ptr = p->hw;
	y->s.st.tstamp = p->tstamp;
	if (p->rate) y->s.st.audio_tstamp = (struct l_ts){(int64_t)(p->pos / p->rate), (int64_t)(p->pos % p->rate * 1000000000u / p->rate)};
	return 0;
}

static long start(int s) {
	struct pcm *p = &pcms[s];
	if (p->state != ST_PREPARED) return -77;
	if (s == PLAY && p->stop_thr < p->boundary && hw_avail(s) <= 0) return -32;  // nothing to play
	p->trigger = stamp(p);
	p->tstamp = p->trigger;
	p->chunk = p->latency = 0;
	set_state(s, ST_RUNNING);
	silence_ahead(s);
	notify(s, 12);
	return 0;
}

static long prepare(int s) {
	struct pcm *p = &pcms[s];
	if (p->state == ST_OPEN) return -77;
	if (p->state == ST_PAUSED) p->state = ST_SETUP;
	if (running(p)) return -16;
	p->appl = p->hw = p->pos = p->sil_filled = p->avail_max = 0;
	p->state = ST_PREPARED;
	silence_ahead(s);
	return 0;
}

static long drain(int s) {
	struct pcm *p = &pcms[s];
	if (p->state == ST_OPEN || p->state == ST_SUSPENDED) return -77;
	if (p->state == ST_PAUSED) set_state(s, ST_RUNNING), notify(s, 14);
	if (s == PLAY) {
		if (p->state == ST_PREPARED) {
			if (hw_avail(s) > 0) start(s), p->state = ST_DRAINING;
			else p->state = ST_SETUP;
		} else if (p->state == ST_RUNNING) p->state = ST_DRAINING;
		else if (p->state == ST_XRUN) p->state = ST_SETUP;
	} else if (p->state == ST_RUNNING) stop(s, avail_of(s) ? ST_DRAINING : ST_SETUP);
	return 0;
}

// read / write: where the next contiguous frames go. Answers {n, offset (ring frames), ...}
struct xfer { uint64_t gen, offset, n, size, len; uint32_t frame_bytes, channels, access; };
static long reserve(int s, uint64_t want, int interleaved, struct xfer *x) {
	struct pcm *p = &pcms[s];
	if (p->state == ST_OPEN) return -77;
	if (interleaved ? p->access != ACC_RW_I && p->channels > 1 : p->access != ACC_RW_N) return -22;
	switch (p->state) {
	case ST_PREPARED: case ST_RUNNING: case ST_PAUSED: break;
	case ST_DRAINING: if (s == CAPT) break; return -77;
	case ST_XRUN: return -32;
	case ST_SUSPENDED: return -86;
	default: return -77;
	}
	if (s == CAPT && p->state == ST_PREPARED && want >= p->start_thr) { long e = start(s); if (e) return e; }
	uint64_t a = avail_of(s), o = p->appl % p->size, n = want < a ? want : a;
	if (n > p->size - o) n = p->size - o;
	if (!n && want && s == CAPT && p->state == ST_DRAINING) { p->state = ST_SETUP; return 1; }  // drained
	*x = (struct xfer){p->gen, o, n, p->size, p->buf_len, p->frame_bytes, (uint32_t)p->channels, (uint32_t)p->access};
	return 0;
}

static long commit(int s, uint64_t n, uint64_t gen) {
	struct pcm *p = &pcms[s];
	if (p->gen != gen) return -77;
	switch (p->state) {
	case ST_PREPARED: case ST_RUNNING: case ST_PAUSED: break;
	case ST_DRAINING: if (s == CAPT) break; return -77;
	case ST_XRUN: return -32;
	case ST_SUSPENDED: return -86;
	default: return -77;
	}
	if (n > avail_of(s)) return -22;
	set_appl(s, (p->appl + n) % p->boundary);
	if (s == PLAY && p->state == ST_PREPARED && hw_avail(s) >= (int64_t)p->start_thr) return start(s);
	silence_ahead(s);
	return 0;
}

static long pcm_op(struct file *f, struct lx_ipc *q, int *fd_out) {
	int s = f->which;
	struct pcm *p = &pcms[s];
	switch (q->op) {
	case SND_HW_PARAMS: return srv_hw_params(p, (const struct hwsel *)q->d);
	case SND_HW_FREE:
		if (p->state != ST_SETUP && p->state != ST_PREPARED) return -77;
		p->state = ST_OPEN, p->rate = 0;
		return 0;
	case SND_SW_PARAMS: return srv_sw_params(s, (struct l_sw_params *)q->d);
	case SND_STATUS: srv_status(s, (struct l_status *)q->d); return 0;
	case SND_DELAY: {
		long e = hwsync(s);
		if (!e) { int64_t d = delay_of(s, now_ns()); memcpy(q->d, &d, sizeof d); }
		return e;
	}
	case SND_HWSYNC: return hwsync(s);
	case SND_SYNC_PTR: return srv_sync_ptr(s, (struct l_sync_ptr *)q->d);
	case SND_TTSTAMP: if (q->a < 0 || q->a > 2) return -22; p->tstamp_type = (int)q->a; return 0;
	case SND_PREPARE: return prepare(s);
	case SND_RESET:
		if (p->state != ST_RUNNING && p->state != ST_PREPARED && p->state != ST_PAUSED) return -77;
		p->appl = p->hw, p->sil_filled = 0;
		silence_ahead(s);
		return 0;
	case SND_START: return start(s);
	case SND_DROP:
		if (p->state == ST_OPEN) return -77;
		if (p->state == ST_PAUSED || running(p)) stop(s, ST_SETUP);
		else p->state = ST_SETUP;
		return 0;
	case SND_DRAIN: return drain(s);
	case SND_PAUSE:
		if (q->a) {
			if (p->state != ST_RUNNING) return -77;
			set_state(s, ST_PAUSED);
			notify(s, 15);
		} else {
			if (p->state != ST_PAUSED) return -77;
			set_state(s, ST_RUNNING);
			notify(s, 14);
		}
		return 0;
	case SND_XRUN:
		if (p->state == ST_RUNNING) stop(s, ST_XRUN);
		return p->state == ST_XRUN ? 0 : -77;
	case SND_REWIND: case SND_FORWARD: {
		if (!q->a) return 0;
		long e = hwsync(s);
		if (e) return e;
		int64_t room = q->op == SND_REWIND ? hw_avail(s) : (int64_t)avail_of(s);
		if (room <= 0) return 0;
		uint64_t n = (uint64_t)q->a < (uint64_t)room ? (uint64_t)q->a : (uint64_t)room;
		set_appl(s, (p->appl + (q->op == SND_REWIND ? p->boundary - n : n)) % p->boundary);
		return (long)n;
	}
	case SND_RESERVE: return reserve(s, (uint64_t)q->a, (int)q->b, (struct xfer *)q->d);
	case SND_COMMIT: return commit(s, (uint64_t)q->a, (uint64_t)q->b);
	case SND_LAYOUT:
		if (p->state == ST_OPEN) return -77;
		*(struct xfer *)q->d = (struct xfer){.size = p->size, .frame_bytes = p->frame_bytes, .channels = (uint32_t)p->channels,
		                                     .access = (uint32_t)p->access};
		return 0;
	case SND_BUFFER:
		if (p->fd < 0) return -77;
		q->a = (int64_t)p->buf_len, q->b = (int64_t)p->gen;
		return (*fd_out = fcntl(p->fd, F_DUPFD_CLOEXEC, 3)) < 0 ? -24 : 0;
	}
	return -25;
}

// ---- control and timer, server side ----
static long ctl_op(struct file *f, struct lx_ipc *q) {
	int k = (int)q->a - 1;  // numid - 1: playback volume, switch, capture volume, switch
	int64_t v[2];
	switch (q->op) {
	case SND_ELEM_READ: case SND_ELEM_WRITE: {
		if (k < 0 || k > 3) return -2;
		int64_t *e = (k & 1 ? sw : vol) + (k / 2) * 2, max = k & 1 ? 1 : 100;
		if (q->op == SND_ELEM_READ) { memcpy(q->d, e, sizeof v); return 0; }
		memcpy(v, q->d, sizeof v);
		if (v[0] < 0 || v[0] > max || v[1] < 0 || v[1] > max) return -22;
		if (v[0] == e[0] && v[1] == e[1]) return 0;
		e[0] = v[0], e[1] = v[1];
		for (struct file *o = files; o; o = o->next)
			if (o->which == LX_SND_CONTROL && o->subscribed) o->changed |= 1u << k, set_readable(o, 1, -1);
		return 1;
	}
	case SND_SUBSCRIBE:
		if (q->a < 0) return f->subscribed;
		f->subscribed = q->a != 0;
		if (!f->subscribed) f->changed = 0;
		return 0;
	case SND_EVENTS: {  // a: room; -> the numids taken, as a bit mask
		if (!f->subscribed) return -77;
		uint32_t got = 0;
		for (int i = 0, n = 0; i < 4 && n < q->a; i++)
			if (f->changed >> i & 1) got |= 1u << i, n++;
		f->changed &= ~got;
		return got ? (long)got : -11;
	}
	}
	return -25;
}

static long timer_op(struct file *f, struct lx_ipc *q) {
	switch (q->op) {
	case SND_TREAD: if (f->sel >= 0) return -16; f->tread = q->a != 0; return 0;
	case SND_TSELECT: {
		struct l_timer_id t;
		memcpy(&t, q->d, sizeof t);
		// the PCM's slave timer: subdevice = substream * 2 + direction
		if (t.dev_class != 3 || t.card || t.device || (t.subdevice != 0 && t.subdevice != 1)) return -19;
		f->sel = t.subdevice, f->running = 0, f->nq = 0, f->ticks = 1, f->filter = 2;
		return 0;
	}
	case SND_TINFO: {
		if (f->sel < 0) return -77;
		uint64_t r = resolution(&pcms[f->sel]);
		memcpy(q->d, &r, sizeof r);
		return f->sel;
	}
	case SND_TPARAMS: {
		struct l_timer_params t;
		memcpy(&t, q->d, sizeof t);
		if (f->sel < 0) return -77;
		if (t.queue_size && (t.queue_size < 32 || t.queue_size > 1024)) return -22;
		f->tflags = t.flags, f->ticks = t.ticks, f->filter = t.filter;
		f->running = 0, f->acc = 0, f->nq = 0;
		if (t.flags & 4 /* EARLY_EVENT */) {  // readable at once: the first poll looks at the stream
			f->q[0] = (struct l_tread){.event = f->tread ? 6 : 0};
			f->nq = 1;
			set_readable(f, 1, -1);
		}
		return 0;
	}
	case SND_TSTART: case SND_TCONTINUE:
		if (f->sel < 0) return -77;
		f->running = 1;
		if (q->op == SND_TSTART) f->acc = 0;
		return 0;
	case SND_TSTOP:
		if (f->sel < 0) return -77;
		if (f->running && f->tread && f->filter >> 3 & 1) timer_queue(f, 3, 0, &pcms[f->sel]);
		f->running = 0;
		return 0;
	case SND_TSTATUS: {
		if (f->sel < 0) return -77;
		struct l_timer_status st = {.resolution = resolution(&pcms[f->sel]), .queue = (uint32_t)f->nq};
		st.tstamp = stamp(&pcms[f->sel]);
		memcpy(q->d, &st, sizeof st);
		return 0;
	}
	case SND_TREADQ: {  // a: room in bytes -> bytes
		size_t rec = f->tread ? sizeof(struct l_tread) : 8, got = 0;
		if ((size_t)q->a < rec) return -22;
		while (f->nq && got + rec <= (size_t)q->a && got + rec <= sizeof q->d) {
			if (f->tread) memcpy(q->d + got, &f->q[0], rec);
			else {
				uint32_t o[2] = {f->sel >= 0 ? resolution(&pcms[f->sel]) : 0, f->q[0].val};
				memcpy(q->d + got, o, rec);
			}
			got += rec;
			memmove(f->q, f->q + 1, sizeof *f->q * (size_t)--f->nq);
		}
		return got ? (long)got : -11;
	}
	}
	return -25;
}

// The stream's /proc/asound files that change with it: status, hw_params, sw_params
static const char *const state_names[] = {"OPEN", "SETUP", "PREPARED", "RUNNING", "XRUN", "DRAINING", "PAUSED", "SUSPENDED"};
static void proc_text(int what, int s, FILE *o) {  // server: what changes with the stream. caller holds sl
	const struct pcm *p = &pcms[s];
	if (!p->refs || p->state == ST_OPEN) { fputs("closed\n", o); return; }
	if (what == 0) {
		fprintf(o, "state: %s\n-----\nhw_ptr      : %llu\nappl_ptr    : %llu\n", state_names[p->state],
		        (unsigned long long)p->hw, (unsigned long long)p->appl);
		return;
	}
	if (what == 1) {
		static const char *const acc[] = {"MMAP_INTERLEAVED", "MMAP_NONINTERLEAVED", "MMAP_COMPLEX", "RW_INTERLEAVED", "RW_NONINTERLEAVED"};
		fprintf(o, "access: %s\nformat: %s\nsubformat: STD\nchannels: %d\nrate: %u (%u/1)\nperiod_size: %llu\nbuffer_size: %llu\n",
		        acc[p->access], p->format == FMT_S16 ? "S16_LE" : p->format == FMT_S32 ? "S32_LE" : "FLOAT_LE", p->channels,
		        p->rate, p->rate, (unsigned long long)p->period, (unsigned long long)p->size);
		return;
	}
	fprintf(o, "tstamp_mode: %s\nperiod_step: %u\navail_min: %llu\nstart_threshold: %llu\nstop_threshold: %llu\n"
	           "silence_threshold: %llu\nsilence_size: %llu\nboundary: %llu\n", p->tstamp_mode ? "ENABLE" : "NONE", p->period_step,
	        (unsigned long long)p->avail_min, (unsigned long long)p->start_thr, (unsigned long long)p->stop_thr,
	        (unsigned long long)p->sil_thr, (unsigned long long)p->sil_size, (unsigned long long)p->boundary);
}

long lx_snd_server(struct lx_ipc *q, int fd_in, int *fd_out) {
	pthread_mutex_lock(&sl);
	long r = -19;
	if (q->op == SND_OPEN) r = srv_open((int)q->a, (int)q->b, fd_out);
	else if (q->op == SND_AVAIL) r = !pcms[q->a & 1].refs;  // subdevices free
	else if (q->op == SND_PROC) {
		int d = fd_in < 0 ? -1 : fcntl(fd_in, F_DUPFD_CLOEXEC, 3);
		FILE *o = d < 0 ? NULL : fdopen(d, "w");
		if (o) { proc_text((int)q->a, (int)q->b, o); fclose(o); r = 0; }
		else if (d >= 0) close(d);
	} else {
		struct file *f = file_of(q->id);
		if (f && (f->which == LX_SND_PLAYBACK || f->which == LX_SND_CAPTURE)) {
			r = pcm_op(f, q, fd_out);
			// readiness follows what the call changed; the caller's own fd can also become not ready
			if (q->op != SND_STATUS && q->op != SND_BUFFER) poke(f->which, f, fd_in);
		} else if (f && f->which == LX_SND_CONTROL) {
			r = ctl_op(f, q);
			if (q->op == SND_EVENTS && !f->changed) set_readable(f, 0, fd_in);
			else if (q->op == SND_EVENTS) f->ready = 0, drain_sock(fd_in), set_readable(f, 1, -1);
		} else if (f) {
			r = timer_op(f, q);
			if (!f->nq) f->ready = 1, set_readable(f, 0, fd_in);
		}
	}
	pthread_mutex_unlock(&sl);
	return r;
}

// ---- the calling process ----
static const char *const nodes[] = {"pcmC0D0p", "pcmC0D0c", "controlC0", "timer"};  // by LX_SND_*
static const int minors[] = {16, 24, 0, 33};

const char *lx_snd_name(int which) { return nodes[which]; }
// "/dev/snd/NAME" -> LX_SND_*, else -1
int lx_snd_path(const char *g) {
	if (strncmp(g, "/dev/snd/", 9)) return -1;
	for (int i = 0; i < 4; i++) if (!strcmp(g + 9, nodes[i])) return i;
	return -1;
}
void lx_snd_stat(struct stat *st, int which) {
	st->st_mode = S_IFCHR | 0660;
	st->st_rdev = makedev(116, minors[which]);
	st->st_uid = 0, st->st_gid = AUDIO_GID;
	st->st_ino = (ino_t)(0x7900 + which);
	st->st_dev = makedev(0, 5);
	st->st_nlink = 1;
	st->st_size = 0;
}

static int id_of(int host) {  // the server's file a guest fd names, or 0
	struct timeval tv = {0};
	socklen_t n = sizeof tv;
	if (getsockopt(host, SOL_SOCKET, SO_SNDTIMEO, &tv, &n) || tv.tv_usec < LX_SND_MAGIC || tv.tv_usec > LX_SND_MAGIC + 3) return 0;
	return (int)tv.tv_sec;
}
int lx_snd_kind(int host) {  // lx_file.tty of an fd received over a socket
	struct timeval tv = {0};
	socklen_t n = sizeof tv;
	if (getsockopt(host, SOL_SOCKET, SO_SNDTIMEO, &tv, &n) || tv.tv_usec < LX_SND_MAGIC || tv.tv_usec > LX_SND_MAGIC + 3) return 0;
	return LX_DEV_SND + ((int)tv.tv_usec - LX_SND_MAGIC);
}

static long ask(int op, int host, int64_t a, int64_t b, void *io, size_t len) {
	struct lx_ipc q = {.op = op, .id = host < 0 ? 0 : id_of(host), .a = a, .b = b};
	if (io && len) memcpy(q.d, io, len);
	long r = lk_snd(&q, host, NULL);
	if (r >= 0 && io && len) memcpy(io, q.d, len);
	return r;
}

long lx_snd_open(int which, long flags) {
	struct stat st = {0};
	lx_snd_stat(&st, which);
	long want = (flags & 3) == 0 ? 4 : (flags & 3) == 1 ? 2 : 6, e = lx_may(&st, (int)want);
	if (e) return e;
	for (int tries = 0;; tries++) {
		struct lx_ipc q = {.op = SND_OPEN, .a = which, .b = flags};
		int fd = -1;
		long r = lk_snd(&q, -1, &fd);
		if (!r && fd < 0) return -24;
		if (!r) {
			// alsa-lib reads both back (F_GETFL): an appending open leaves the stream's pointers alone
			fcntl(fd, F_SETFL, (flags & 04000 ? O_NONBLOCK : 0) | (flags & 02000 ? O_APPEND : 0));
			return lx_fd_install(fd, 0, -1, (flags & 02000000) != 0, LX_DEV_SND + which);
		}
		if (r != -11) return r;
		// Busy; a blocking open waits for the substream. Its last fd may be closed and the server not see it for another
		// 0.2-0.5 ms (measured after a fork and SCM_RIGHTS; who still has it then is not known), so not at the first no
		if (flags & 04000 && tries >= 10) return -16;
		if (flags & 04000) { lx_nap(&(struct timespec){0, 1000000}, NULL); continue; }
		if (atomic_load(&lx_exiting) || lx_signal_deliverable(lx_self())) return -4;
		usleep(20000);
	}
}

// Sleeps until the fd says it is ready (a signal is seen within 20 ms)
static void nap(int host, int events) {
	struct pollfd p = {.fd = host, .events = (short)events};
	if (poll(&p, 1, 20) > 0) usleep(1000);  // ready, yet nothing to do: not a busy loop
}

// The DMA buffers this process has mapped for read and write, by generation
static struct map { uint64_t gen; uint8_t *p; size_t len; } maps[4];
static pthread_mutex_t maplock = PTHREAD_MUTEX_INITIALIZER;

static uint8_t *buffer_of(int host, uint64_t gen, size_t len) {  // caller holds maplock
	static int next;
	for (int i = 0; i < 4; i++) if (maps[i].gen == gen) return maps[i].p;
	struct lx_ipc q = {.op = SND_BUFFER, .id = id_of(host)};
	int fd = -1;
	if (lk_snd(&q, host, &fd) || fd < 0) return NULL;
	void *p = (uint64_t)q.b == gen && (size_t)q.a == len ? mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
	close(fd);
	if (p == MAP_FAILED) return NULL;
	struct map *m = &maps[next++ % 4];
	if (m->p) munmap(m->p, m->len);
	*m = (struct map){gen, p, len};
	return p;
}

// Frames to or from the stream: interleaved (buf) or one buffer per channel (bufs). -> frames done, or -errno
static long transfer(int host, int capture, uint8_t *buf, void *const *bufs, uint64_t frames) {
	uint64_t done = 0;
	long err = 0;
	while (done < frames) {
		struct xfer x = {0};
		err = ask(SND_RESERVE, host, (int64_t)(frames - done), !bufs, &x, sizeof x);
		if (err) { if (err == 1) err = 0; break; }
		if (!x.n) {
			if (fcntl(host, F_GETFL) & O_NONBLOCK) { err = -11; break; }
			if (atomic_load(&lx_exiting) || lx_signal_deliverable(lx_self())) { err = -4; break; }
			nap(host, capture ? POLLIN : POLLOUT);
			continue;
		}
		pthread_mutex_lock(&maplock);
		uint8_t *ring = buffer_of(host, x.gen, x.len);
		if (ring) {
			size_t sample = x.frame_bytes / x.channels;
			int planar = x.access == ACC_RW_N;
			for (uint32_t c = 0; c < (bufs ? x.channels : 1); c++) {
				uint8_t *r = ring + (planar ? c * sample * x.size + x.offset * sample : x.offset * x.frame_bytes);
				size_t unit = bufs ? sample : x.frame_bytes;
				uint8_t *u = bufs ? bufs[c] : buf;
				if (u) u += done * unit;
				if (!u) { if (!capture) memset(r, 0, x.n * unit); }
				else if (capture ? lx_copy(u, r, x.n * unit) : lx_copy(r, u, x.n * unit)) err = -14;
			}
		}
		pthread_mutex_unlock(&maplock);
		if (!ring) err = -77;
		if (err) break;
		err = ask(SND_COMMIT, host, (int64_t)x.n, (int64_t)x.gen, NULL, 0);
		if (err) break;
		done += x.n;
	}
	return done ? (long)done : err;
}

// ---- the mixer: Master (playback) and Capture, stereo volume (0-100 = -50..0 dB) and switch ----
static const char *const elem_names[] = {"Master Playback Volume", "Master Playback Switch", "Capture Volume", "Capture Switch"};
static void elem_id(struct l_elem_id *id, int k) {
	*id = (struct l_elem_id){.numid = (uint32_t)k + 1, .iface = 2 /* MIXER */};
	snprintf(id->name, sizeof id->name, "%s", elem_names[k]);
}
static int elem_find(const struct l_elem_id *id) {  // -> index or -1
	if (id->numid) return id->numid <= 4 ? (int)id->numid - 1 : -1;
	for (int k = 0; k < 4; k++)
		if (id->iface == 2 && !id->device && !id->subdevice && !id->index && !strncmp(id->name, elem_names[k], sizeof id->name)) return k;
	return -1;
}

static long ctl_ioctl(int host, unsigned nr, void *arg) {
	switch (nr) {
	case 0x00: *(int32_t *)arg = 0x20009; return 0;  // PVERSION
	case 0x01: {  // CARD_INFO
		struct l_card_info *c = arg;
		memset(c, 0, sizeof *c);
		strcpy(c->id, CARD_ID), strcpy(c->driver, CARD_DRIVER), strcpy(c->name, CARD_NAME), strcpy(c->longname, CARD_NAME);
		strcpy(c->mixername, "Fairyland mixer");
		return 0;
	}
	case 0x10: {  // ELEM_LIST
		struct l_elem_list *l = arg;
		l->count = 4;
		l->used = 0;
		for (uint32_t k = l->offset; k < 4 && l->used < l->space; k++) elem_id(&l->pids[l->used++], (int)k);
		return 0;
	}
	case 0x11: {  // ELEM_INFO
		struct l_elem_info *i = arg;
		int k = elem_find(&i->id);
		if (k < 0) return -2;
		memset(i, 0, sizeof *i);
		elem_id(&i->id, k);
		i->type = k & 1 ? 1 /* BOOLEAN */ : 2 /* INTEGER */;
		i->access = k & 1 ? 3 /* READWRITE */ : 3 | 1 << 4 /* TLV_READ */;
		i->count = 2;
		i->value.integer.max = k & 1 ? 1 : 100;
		return 0;
	}
	case 0x12: case 0x13: {  // ELEM_READ, ELEM_WRITE
		struct l_elem_value *v = arg;
		int k = elem_find(&v->id);
		if (k < 0) return -2;
		int64_t d[2] = {v->value[0], v->value[1]};
		long r = ask(nr == 0x12 ? SND_ELEM_READ : SND_ELEM_WRITE, host, k + 1, 0, d, sizeof d);
		if (r < 0) return r;
		elem_id(&v->id, k);
		if (nr == 0x12) v->value[0] = d[0], v->value[1] = d[1];
		return r;
	}
	case 0x14: case 0x15: return 0;  // ELEM_LOCK, UNLOCK
	case 0x16: {  // SUBSCRIBE_EVENTS: -1 asks
		int32_t *v = arg;
		long r = ask(SND_SUBSCRIBE, host, *v, 0, NULL, 0);
		if (r >= 0 && *v < 0) *v = (int32_t)r;
		return r < 0 ? r : 0;
	}
	case 0x1a: {  // TLV_READ {numid, length, tlv[]}: DECLARE_TLV_DB_SCALE(-5000, 50, mute)
		uint32_t *t = arg;
		if (!t[0] || t[0] > 4 || !(t[0] & 1)) return -6;
		static const uint32_t db[4] = {1 /* DB_SCALE */, 8, (uint32_t)-5000, 50 | 0x10000};
		if (t[1] < sizeof db) return -12;
		memcpy(t + 2, db, sizeof db);
		return 0;
	}
	case 0x20: case 0x40: case 0x42: *(int32_t *)arg = -1; return 0;  // HWDEP, RAWMIDI, UMP next device: none
	case 0x30: { int32_t *d = arg; *d = *d < 0 ? 0 : -1; return 0; }  // PCM_NEXT_DEVICE
	case 0x31: {  // PCM_INFO
		struct l_pcm_info *i = arg;
		if (i->device || i->stream < 0 || i->stream > 1) return -6;
		if (i->subdevice) return -6;
		int stream = i->stream;
		long av = ask(SND_AVAIL, -1, stream, 0, NULL, 0);
		memset(i, 0, sizeof *i);
		i->stream = stream;
		strcpy(i->id, PCM_NAME), strcpy(i->name, PCM_NAME), strcpy(i->subname, "subdevice #0");
		i->subdevices_count = 1;
		i->subdevices_avail = av > 0;
		return 0;
	}
	case 0x32: return 0;  // PCM_PREFER_SUBDEVICE
	case 0xd0: return 0;  // POWER
	case 0xd1: *(int32_t *)arg = 0; return 0;  // POWER_STATE: D0
	}
	return nr == 0x17 || nr == 0x18 || nr == 0x19 ? -1 : -25;  // ELEM_ADD, REPLACE, REMOVE: EPERM
}

static long pcm_ioctl(int host, int capture, unsigned nr, void *arg) {
	int32_t *ip = arg;
	switch (nr) {
	case 0x00: *ip = 0x2000f; return 0;  // PVERSION 2.0.15
	case 0x01: {  // INFO
		struct l_pcm_info *i = arg;
		memset(i, 0, sizeof *i);
		i->stream = capture;
		strcpy(i->id, PCM_NAME), strcpy(i->name, PCM_NAME), strcpy(i->subname, "subdevice #0");
		i->subdevices_count = 1;
		return 0;
	}
	case 0x02: return ask(SND_TTSTAMP, host, *ip ? 1 : 0, 0, NULL, 0);  // TSTAMP (old)
	case 0x03: return ask(SND_TTSTAMP, host, *ip, 0, NULL, 0);
	case 0x04: return 0;  // USER_PVERSION
	case 0x10: return hw_refine(arg);
	case 0x11: {
		struct l_hw_params p = *(struct l_hw_params *)arg;
		long r = hw_choose(&p);
		if (r) return r;
		struct hwsel h = {.access = __builtin_ctz(p.masks[P_ACCESS].bits[0]), .format = __builtin_ctz(p.masks[P_FORMAT].bits[0]),
		                  .channels = (int32_t)value_of(IV(&p, P_CHANNELS)), .rate = value_of(IV(&p, P_RATE)),
		                  .period = value_of(IV(&p, P_PERIOD_SIZE)), .periods = value_of(IV(&p, P_PERIODS)),
		                  .size = value_of(IV(&p, P_BUFFER_SIZE))};
		if ((r = ask(SND_HW_PARAMS, host, 0, 0, &h, sizeof h))) return r;
		*(struct l_hw_params *)arg = p;
		return 0;
	}
	case 0x12: return ask(SND_HW_FREE, host, 0, 0, NULL, 0);
	case 0x13: return ask(SND_SW_PARAMS, host, 0, 0, arg, sizeof(struct l_sw_params));
	case 0x20: case 0x24: return ask(SND_STATUS, host, 0, 0, arg, sizeof(struct l_status));
	case 0x21: return ask(SND_DELAY, host, 0, 0, arg, sizeof(int64_t));
	case 0x22: return ask(SND_HWSYNC, host, 0, 0, NULL, 0);
	case 0x23: return ask(SND_SYNC_PTR, host, 0, 0, arg, sizeof(struct l_sync_ptr));
	case 0x32: {  // CHANNEL_INFO
		struct l_channel_info *c = arg;
		struct xfer x;
		long r = ask(SND_LAYOUT, host, 0, 0, &x, sizeof x);
		if (r) return r;
		if (c->channel >= x.channels) return -22;
		uint32_t width = x.frame_bytes / x.channels * 8;
		c->offset = 0;
		if (x.access == ACC_MMAP_N || x.access == ACC_RW_N) {
			c->first = (uint32_t)(c->channel * x.size * width);
			c->step = width;
		} else c->first = c->channel * width, c->step = x.frame_bytes * 8;
		return 0;
	}
	case 0x40: return ask(SND_PREPARE, host, 0, 0, NULL, 0);
	case 0x41: return ask(SND_RESET, host, 0, 0, NULL, 0);
	case 0x42: return ask(SND_START, host, 0, 0, NULL, 0);
	case 0x43: return ask(SND_DROP, host, 0, 0, NULL, 0);
	case 0x44: {  // DRAIN: nonblocking says EAGAIN and drains on; else waits
		long r = ask(SND_DRAIN, host, 0, 0, NULL, 0);
		if (r) return r;
		if (fcntl(host, F_GETFL) & O_NONBLOCK) return -11;
		for (;;) {
			struct l_status st;
			if ((r = ask(SND_STATUS, host, 0, 0, &st, sizeof st))) return r;
			if (st.state != ST_DRAINING || capture) return 0;
			if (atomic_load(&lx_exiting) || lx_signal_deliverable(lx_self())) return -4;
			usleep(3000);
		}
	}
	case 0x45: return ask(SND_PAUSE, host, (int)(uintptr_t)arg != 0, 0, NULL, 0);  // the value itself
	case 0x46: case 0x49: {  // REWIND, FORWARD {frames}: replaced by how many it moved
		uint64_t *f = arg, n = *f;
		*f = 0;
		long r = ask(nr == 0x46 ? SND_REWIND : SND_FORWARD, host, (int64_t)n, 0, NULL, 0);
		*f = (uint64_t)r;
		return r < 0 ? r : 0;
	}
	case 0x47: return -38;  // RESUME: never suspended
	case 0x48: return ask(SND_XRUN, host, 0, 0, NULL, 0);
	case 0x50: case 0x51: case 0x52: case 0x53: {  // WRITEI, READI, WRITEN, READN
		if ((nr == 0x51 || nr == 0x53) != capture) return -25;
		struct l_xferi *x = arg;
		if (!x->buf && x->frames) return -22;
		long r = x->frames ? transfer(host, capture, nr < 0x52 ? x->buf : NULL, nr < 0x52 ? NULL : x->buf, x->frames) : 0;
		x->result = r;
		return r < 0 ? r : 0;
	}
	case 0x60: case 0x61: return -38;  // LINK, UNLINK (shortcut: not offered; alsa-lib starts streams one by one)
	}
	return -25;
}

static long timer_ioctl(int host, unsigned nr, void *arg) {
	switch (nr) {
	case 0x00: *(int32_t *)arg = 0x20007; return 0;
	case 0x02: case 0xa4: return ask(SND_TREAD, host, *(int32_t *)arg, 0, NULL, 0);
	case 0x10: return ask(SND_TSELECT, host, 0, 0, arg, sizeof(struct l_timer_id));
	case 0x11: {  // INFO
		uint64_t res = 0;
		long r = ask(SND_TINFO, host, 0, 0, &res, sizeof res);
		if (r < 0) return r;
		struct l_timer_info *i = arg;
		memset(i, 0, sizeof *i);
		i->flags = 1 /* SLAVE */;
		snprintf(i->id, sizeof i->id, "PCM %s 0-0-0", r ? "capture" : "playback");
		strcpy(i->name, i->id);
		i->resolution = res;
		return 0;
	}
	case 0x12: return ask(SND_TPARAMS, host, 0, 0, arg, sizeof(struct l_timer_params));
	case 0x14: return ask(SND_TSTATUS, host, 0, 0, arg, sizeof(struct l_timer_status));
	case 0xa0: return ask(SND_TSTART, host, 0, 0, NULL, 0);
	case 0xa1: case 0xa3: return ask(SND_TSTOP, host, 0, 0, NULL, 0);
	case 0xa2: return ask(SND_TCONTINUE, host, 0, 0, NULL, 0);
	}
	return -25;
}

long lx_snd_ioctl(int host, int tty, unsigned long req, void *arg) {
	unsigned type = (unsigned)(req >> 8) & 0xff, nr = (unsigned)req & 0xff, size = (unsigned)(req >> 16) & 0x3fff;
	int which = tty - LX_DEV_SND;
	if (size && !arg && !(type == 'A' && nr == 0x45)) return -14;  // PAUSE's argument is a value
	if (which == LX_SND_CONTROL && type == 'U') return ctl_ioctl(host, nr, arg);
	if (which == LX_SND_TIMER && type == 'T') return timer_ioctl(host, nr, arg);
	if ((which == LX_SND_PLAYBACK || which == LX_SND_CAPTURE) && type == 'A') return pcm_ioctl(host, which, nr, arg);
	// alsa-lib asks a PCM fd for control things through its own ctl fd; anything else is no tty either
	return -25;
}

// read(2) / write(2): control events, timer records, or frames (RW interleaved)
long lx_snd_rw(int host, int tty, void *buf, size_t n, int write) {
	int which = tty - LX_DEV_SND, nonblock = (fcntl(host, F_GETFL) & O_NONBLOCK) != 0;
	if (which == LX_SND_PLAYBACK || which == LX_SND_CAPTURE) {
		if (write != (which == LX_SND_PLAYBACK)) return -9;
		struct xfer x;
		long r = ask(SND_LAYOUT, host, 0, 0, &x, sizeof x);
		if (r) return r;
		if (n % x.frame_bytes) return -22;
		r = n ? transfer(host, which == LX_SND_CAPTURE, buf, NULL, n / x.frame_bytes) : 0;
		return r > 0 ? r * (long)x.frame_bytes : r;
	}
	if (write) return -9;
	for (;;) {
		long r;
		if (which == LX_SND_CONTROL) {
			if (n < sizeof(struct l_ctl_event)) return -22;
			r = ask(SND_EVENTS, host, (int64_t)(n / sizeof(struct l_ctl_event)), 0, NULL, 0);
			if (r > 0) {
				struct l_ctl_event *e = buf;
				int got = 0;
				for (int k = 0; k < 4; k++)
					if (r >> k & 1) {
						memset(&e[got], 0, sizeof *e);
						e[got].mask = 1;  // SNDRV_CTL_EVENT_MASK_VALUE
						elem_id(&e[got++].id, k);
					}
				return got * (long)sizeof *e;
			}
		} else {
			struct lx_ipc q = {.op = SND_TREADQ, .id = id_of(host), .a = (int64_t)n};
			r = lk_snd(&q, host, NULL);
			if (r > 0) { memcpy(buf, q.d, (size_t)r); return r; }
		}
		if (r != -11 || nonblock) return r;
		if (atomic_load(&lx_exiting) || lx_signal_deliverable(lx_self())) return -4;
		nap(host, POLLIN);
	}
}

// mmap of a PCM fd: the DMA buffer at offset 0. The status and control pages are refused, as on machines whose DMA
// is not coherent: alsa-lib then uses SYNC_PTR.
long lx_snd_mmap(int host, uint64_t addr, uint64_t len, int prot, uint64_t off, int fixed) {
	if (off) return -6;
	struct lx_ipc q = {.op = SND_BUFFER, .id = id_of(host)};
	int fd = -1;
	long r = lk_snd(&q, host, &fd);
	if (r) return r;
	if (fd < 0) return -24;
	r = len > (uint64_t)q.a ? -22 : lx_vm_map(addr, len, prot & ~PROT_EXEC, 1, fd, 0, fixed, LX_VMA_SHARED, NULL);
	close(fd);
	return r;
}

// ---- discovery: /proc/asound, /sys, udev, /dev/snd ----
static const char *const proc_dirs[] = {"asound", "asound/card0", "asound/card0/pcm0p", "asound/card0/pcm0c",
                                        "asound/card0/pcm0p/sub0", "asound/card0/pcm0c/sub0"};
// p: a path below /proc. The names in directory p, space separated ("/" marks a directory), or NULL
const char *lx_snd_proc_dir(const char *p) {
	static const char *const in[] = {"card0/ cards devices modules pcm version", "id pcm0c/ pcm0p/", "info sub0/", "info sub0/",
	                                 "hw_params info status sw_params", "hw_params info status sw_params"};
	for (int i = 0; i < 6; i++) if (!strcmp(p, proc_dirs[i])) return in[i];
	return NULL;
}

int lx_snd_proc(const char *p, FILE *f) {
	if (!strcmp(p, "asound/version")) fputs("Advanced Linux Sound Architecture Driver Version k6.6.0-fairyland.\n", f);
	else if (!strcmp(p, "asound/cards"))
		fprintf(f, " 0 [%-15s]: %s - %s\n                      %s\n", CARD_ID, CARD_DRIVER, CARD_NAME, CARD_NAME);
	else if (!strcmp(p, "asound/devices"))
		fputs("  0: [ 0]   : control\n 16: [ 0- 0]: digital audio playback\n 24: [ 0- 0]: digital audio capture\n"
		      " 33:        : timer\n", f);
	else if (!strcmp(p, "asound/modules")) fputs(" 0 snd_fairyland\n", f);
	else if (!strcmp(p, "asound/pcm")) fprintf(f, "00-00: %s : %s : playback 1 : capture 1\n", PCM_NAME, PCM_NAME);
	else if (!strcmp(p, "asound/card0/id")) fputs(CARD_ID "\n", f);
	else if (!strncmp(p, "asound/card0/pcm0", 17) && (p[17] == 'p' || p[17] == 'c')) {
		int s = p[17] == 'c';
		const char *t = p + 18;
		if (!strncmp(t, "/sub0", 5)) t += 5;
		if (!strcmp(t, "/info"))
			fprintf(f, "card: 0\ndevice: 0\nsubdevice: 0\nstream: %s\nid: %s\nname: %s\nsubname: subdevice #0\nclass: 0\nsubclass: 0\n"
			           "subdevices_count: 1\nsubdevices_avail: %ld\n", s ? "CAPTURE" : "PLAYBACK", PCM_NAME, PCM_NAME,
			        ask(SND_AVAIL, -1, s, 0, NULL, 0));
		else {
			int what = !strcmp(t, "/status") ? 0 : !strcmp(t, "/hw_params") ? 1 : !strcmp(t, "/sw_params") ? 2 : -1;
			if (what < 0 || strncmp(p + 18, "/sub0", 5)) return 0;
			int fd = lx_proc_tmp();
			if (fd < 0) return 1;
			struct lx_ipc q = {.op = SND_PROC, .a = what, .b = s};
			char b[1024];
			ssize_t n;
			if (!lk_snd(&q, fd, NULL))
				for (off_t at = 0; (n = pread(fd, b, sizeof b, at)) > 0; at += n) fwrite(b, 1, (size_t)n, f);
			close(fd);
		}
	} else return 0;
	return 1;
}

// Root process, at startup (sysfs.c): /sys, the udev database entries and /dev/snd
void lx_snd_sysfs(void) {
#define DEV "/sys/devices/platform/lxksnd"
#define CARD DEV "/sound/card0"
	lx_sysfs_put(DEV "/uevent", "DRIVER=lxksnd\nMODALIAS=platform:lxksnd\n");
	lx_sysfs_put(DEV "/modalias", "platform:lxksnd\n");
	lx_sysfs_link(DEV "/subsystem", "../../../bus/platform");
	// for libudev-zero, which has no udev database and lists only what /sys/dev has: the properties PipeWire wants in
	// the card's uevent, and a number (of no node) for it
	lx_sysfs_put(CARD "/uevent", "SOUND_INITIALIZED=1\nSOUND_FORM_FACTOR=internal\n");
	lx_sysfs_link("/sys/dev/char/116:255", "../../devices/platform/lxksnd/sound/card0");
	lx_sysfs_put(CARD "/id", CARD_ID "\n");
	lx_sysfs_put(CARD "/number", "0\n");
	lx_sysfs_link(CARD "/subsystem", "../../../../../class/sound");
	lx_sysfs_link(CARD "/device", "../../../lxksnd");
	lx_sysfs_link("/sys/class/sound/card0", "../../devices/platform/lxksnd/sound/card0");
	lx_sysfs_put("/sys/class/sound/version", "k6.6.0-fairyland\n");
	// SOUND_INITIALIZED: PipeWire and PulseAudio skip a card udev has not finished with
	lx_sysfs_put("/run/udev/data/+sound:card0",
	             "I:1\nE:SOUND_INITIALIZED=1\nE:SOUND_FORM_FACTOR=internal\nE:ID_PATH=platform-lxksnd\nE:ID_PATH_TAG=platform-lxksnd\n"
	             "G:seat\nQ:seat\nV:1\n");
	for (int i = 0; i < 4; i++) {
		char p[200], t[200], dir[100];
		int timer = i == LX_SND_TIMER;
		snprintf(dir, sizeof dir, "%s/%s", timer ? "/sys/devices/virtual/sound" : CARD, nodes[i]);
		snprintf(p, sizeof p, "%s/uevent", dir);
		snprintf(t, sizeof t, "MAJOR=116\nMINOR=%d\nDEVNAME=snd/%s\n", minors[i], nodes[i]);
		lx_sysfs_put(p, t);
		snprintf(p, sizeof p, "%s/dev", dir);
		snprintf(t, sizeof t, "116:%d\n", minors[i]);
		lx_sysfs_put(p, t);
		if (i == LX_SND_PLAYBACK || i == LX_SND_CAPTURE) {
			snprintf(p, sizeof p, "%s/pcm_class", dir);
			lx_sysfs_put(p, "generic\n");
		}
		snprintf(p, sizeof p, "%s/subsystem", dir);
		lx_sysfs_link(p, timer ? "../../../../class/sound" : "../../../../../../class/sound");
		if (!timer) { snprintf(p, sizeof p, "%s/device", dir); lx_sysfs_link(p, ".."); }
		snprintf(p, sizeof p, "/sys/class/sound/%s", nodes[i]);
		snprintf(t, sizeof t, "../../devices/%s/%s", timer ? "virtual/sound" : "platform/lxksnd/sound/card0", nodes[i]);
		lx_sysfs_link(p, t);
		snprintf(p, sizeof p, "/sys/dev/char/116:%d", minors[i]);
		lx_sysfs_link(p, t);
		snprintf(p, sizeof p, "/run/udev/data/c116:%d", minors[i]);
		lx_sysfs_put(p, "I:1\nG:seat\nG:uaccess\nQ:seat\nQ:uaccess\nV:1\n");
		snprintf(p, sizeof p, "/dev/snd/%s", nodes[i]);
		lx_sysfs_touch(p);
	}
}

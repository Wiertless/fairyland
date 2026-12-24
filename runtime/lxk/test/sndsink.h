// The test driver's sound host: takes and gives frames at the clock's pace. What is played goes to
// $LXK_WAV/NN-RATE-CHANNELS.wav (one file per start, always 16 bit); the microphone hears a 1 kHz triangle.
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static struct sink {
	int token, format;
	uint32_t rate, ch;
	atomic_int quit;
	pthread_t th;
	FILE *wav;
	uint32_t bytes;
} sinks[2];

static uint64_t sink_ns(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

// A sound card's clock is punctual: real-time, as CoreAudio's threads. Without, a 5 ms sleep can end 50 ms late
// and the sink then takes all of it at once, which no player with a small buffer survives
static void sink_realtime(void) {
	mach_timebase_info_data_t tb;
	mach_timebase_info(&tb);
	uint32_t ms = (uint32_t)(1000000ull * tb.denom / tb.numer);
	struct thread_time_constraint_policy p = {5 * ms, ms, 2 * ms, 1};
	thread_policy_set(pthread_mach_thread_np(pthread_self()), THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&p,
	                  THREAD_TIME_CONSTRAINT_POLICY_COUNT);
}

static void sink_header(struct sink *s) {  // rewritten after every chunk: the file is complete at any moment
	struct { char riff[4]; uint32_t size; char wave[4], fmt[4]; uint32_t flen; uint16_t tag, ch; uint32_t rate, byterate;
	         uint16_t align, bits; char data[4]; uint32_t dlen; } h = {
	    {'R', 'I', 'F', 'F'}, 36 + s->bytes, {'W', 'A', 'V', 'E'}, {'f', 'm', 't', ' '}, 16, 1, (uint16_t)s->ch, s->rate,
	    s->rate * s->ch * 2, (uint16_t)(s->ch * 2), 16, {'d', 'a', 't', 'a'}, s->bytes};
	fseek(s->wav, 0, SEEK_SET);
	fwrite(&h, 1, sizeof h, s->wav);
	fseek(s->wav, 0, SEEK_END);
	fflush(s->wav);
}

static void *sink_main(void *arg) {
	struct sink *s = arg;
	int capture = s->token & 1;
	uint64_t from = sink_ns(), done = 0, phase = 0;
	static _Thread_local uint8_t buf[9600 * 8];
	sink_realtime();
	while (!atomic_load(&s->quit)) {
		usleep(5000);
		uint64_t due = (sink_ns() - from) * s->rate / 1000000000u;
		if (due - done > 9600) done = due - 9600;  // the machine stalled
		uint32_t n = (uint32_t)(due - done);
		done = due;
		if (!n) continue;
		memset(buf, 0, sizeof buf);
		for (uint32_t i = 0; capture && i < n; i++, phase++) {
			uint32_t at = (uint32_t)(phase * 1000 % s->rate);
			double v = at < s->rate / 2 ? 4.0 * at / s->rate - 1 : 3 - 4.0 * at / s->rate;
			for (uint32_t c = 0; c < s->ch; c++)
				if (s->format == LXK_AUDIO_S16) ((int16_t *)buf)[i * s->ch + c] = (int16_t)(v * 8000);
				else if (s->format == LXK_AUDIO_S32) ((int32_t *)buf)[i * s->ch + c] = (int32_t)(v * 8000) * 65536;
				else ((float *)buf)[i * s->ch + c] = (float)(v * 0.25);
		}
		lxk_audio_io(s->token, buf, n, 0);
		if (capture || !s->wav) continue;
		for (uint32_t i = 0; i < n * s->ch; i++) {
			float f = s->format == LXK_AUDIO_FLOAT ? ((float *)buf)[i] : 0;
			int16_t v = s->format == LXK_AUDIO_S16 ? ((int16_t *)buf)[i]
			            : s->format == LXK_AUDIO_S32 ? (int16_t)(((int32_t *)buf)[i] >> 16)
			            : (int16_t)(f > 1 ? 32767 : f < -1 ? -32767 : f * 32767);
			fwrite(&v, 1, 2, s->wav);
		}
		s->bytes += n * s->ch * 2;
		sink_header(s);
	}
	return NULL;
}

static int sink_start(const struct lxk_config *cfg, int token, uint32_t rate, uint32_t ch, int format) {
	(void)cfg;
	static int files;
	struct sink *s = &sinks[token & 1];
	*s = (struct sink){.token = token, .format = format, .rate = rate, .ch = ch};
	const char *dir = getenv("LXK_WAV");
	if (dir && !(token & 1)) {
		char p[1024];
		snprintf(p, sizeof p, "%s/%02d-%u-%u.wav", dir, files++, rate, ch);
		if ((s->wav = fopen(p, "w+b"))) sink_header(s);
		else perror(p);
	}
	return pthread_create(&s->th, NULL, sink_main, s);
}
static void sink_stop(const struct lxk_config *cfg, int token) {
	(void)cfg;
	struct sink *s = &sinks[token & 1];
	if (s->token != token) return;
	atomic_store(&s->quit, 1);
	pthread_join(s->th, NULL);
	if (s->wav) fclose(s->wav), s->wav = NULL;
}

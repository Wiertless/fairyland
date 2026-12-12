// S3a/S3b/S3c: register behaviour on iPadOS. Every result here is an observation, not an assumption.
#include "spikes.h"
#include <pthread.h>
#include "lx_abi.h"
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

#define MAGIC 0x5a5a1818c0ffee18ull

// x18 is reserved on Apple platforms, so the compiler never allocates it: anything that changes it is the OS.
static inline void set_x18(uint64_t v) { __asm__ volatile("mov x18, %0" ::"r"(v) : "x18"); }
static inline uint64_t get_x18(void) { uint64_t v; __asm__ volatile("mov %0, x18" : "=r"(v)); return v; }
static inline uint64_t get_tpidr(void) { uint64_t v; __asm__ volatile("mrs %0, tpidr_el0" : "=r"(v)); return v; }
static inline void set_tpidr(uint64_t v) { __asm__ volatile("msr tpidr_el0, %0" ::"r"(v)); }
static inline uint64_t get_tpidrro(void) { uint64_t v; __asm__ volatile("mrs %0, tpidrro_el0" : "=r"(v)); return v; }

static volatile sig_atomic_t got_sig;
static void on_usr1(int s) { (void)s; got_sig = 1; }

static sigjmp_buf trap_jb;
static void on_trap(int s) { siglongjmp(trap_jb, s); }

struct res { unsigned ok, zero, other; uint64_t last_bad; };
static void tally(struct res *r, uint64_t got) {
	if (got == MAGIC) r->ok++;
	else if (got == 0) r->zero++;
	else { r->other++; r->last_bad = got; }
}
static void report(spike_log_fn log, const char *what, const struct res *r) {
	log("  %-28s kept=%u zeroed=%u other=%u%s", what, r->ok, r->zero, r->other, r->other ? " (see last_bad)" : "");
	if (r->other) log("    last_bad=0x%016llx", (unsigned long long)r->last_bad);
}

static void *spinner(void *arg) { volatile int *stop = arg; while (!*stop) sched_yield(); return NULL; }

void spike_s3a(spike_log_fn log) {
	log("S3a: does XNU preserve user x18?");
	struct res r;
	// 1. Immediately read back (sanity: our own asm works).
	memset(&r, 0, sizeof r); for (int i = 0; i < 1000; i++) { set_x18(MAGIC); tally(&r, get_x18()); }
	report(log, "no syscall", &r);
	// 2. Across a cheap syscall.
	memset(&r, 0, sizeof r); for (int i = 0; i < 100000; i++) { set_x18(MAGIC); (void)getpid(); tally(&r, get_x18()); }
	report(log, "getpid x100000", &r);
	// 3. Across voluntary context switches, with a competing thread to force real switches.
	volatile int stop = 0; pthread_t th; pthread_create(&th, NULL, spinner, (void *)&stop);
	memset(&r, 0, sizeof r); for (int i = 0; i < 100000; i++) { set_x18(MAGIC); sched_yield(); tally(&r, get_x18()); }
	report(log, "sched_yield x100000", &r);
	memset(&r, 0, sizeof r); for (int i = 0; i < 200; i++) { set_x18(MAGIC); usleep(1000); tally(&r, get_x18()); }
	report(log, "usleep(1ms) x200", &r);
	// 4. Preemption without syscalls: spin ~20 ms per round; read x18 every iteration.
	memset(&r, 0, sizeof r);
	for (int i = 0; i < 100; i++) {
		set_x18(MAGIC);
		uint64_t bad = MAGIC;
		for (volatile long k = 0; k < 2000000; k++) { uint64_t v = get_x18(); if (v != MAGIC) { bad = v; break; } }
		tally(&r, bad);
	}
	report(log, "busy-spin preemption x100", &r);
	stop = 1; pthread_join(th, NULL);
	// 5. Across signal delivery.
	signal(SIGUSR1, on_usr1);
	memset(&r, 0, sizeof r); for (int i = 0; i < 1000; i++) { got_sig = 0; set_x18(MAGIC); raise(SIGUSR1); tally(&r, get_x18()); }
	report(log, "raise(SIGUSR1) x1000", &r);
	set_x18(0);
}

void spike_s3b(spike_log_fn log) {
	log("S3b: is TPIDR_EL0 user-writable and preserved?");
	uint64_t orig = get_tpidr();
	log("  initial tpidr_el0=0x%016llx tpidrro_el0=0x%016llx", (unsigned long long)orig, (unsigned long long)get_tpidrro());
	struct sigaction sa = {0}, oill, osegv, obus;
	sa.sa_handler = on_trap;
	sigaction(SIGILL, &sa, &oill); sigaction(SIGSEGV, &sa, &osegv); sigaction(SIGBUS, &sa, &obus);
	int sig = sigsetjmp(trap_jb, 1);
	if (sig) {
		log("  msr tpidr_el0 TRAPPED with signal %d -> not user-writable", sig);
	} else {
		set_tpidr(MAGIC);
		uint64_t back = get_tpidr();
		log("  write+read back: 0x%016llx (%s)", (unsigned long long)back, back == MAGIC ? "kept" : "CHANGED");
		struct res r;
		volatile int stop = 0; pthread_t th; pthread_create(&th, NULL, spinner, (void *)&stop);
		memset(&r, 0, sizeof r);
		for (int i = 0; i < 1000000; i++) { set_tpidr(MAGIC); sched_yield(); tally(&r, get_tpidr()); }
		report(log, "sched_yield x1000000", &r);
		memset(&r, 0, sizeof r); for (int i = 0; i < 200; i++) { set_tpidr(MAGIC); usleep(1000); tally(&r, get_tpidr()); }
		report(log, "usleep(1ms) x200", &r);
		stop = 1; pthread_join(th, NULL);
		signal(SIGUSR1, on_usr1);
		memset(&r, 0, sizeof r); for (int i = 0; i < 1000; i++) { set_tpidr(MAGIC); raise(SIGUSR1); tally(&r, get_tpidr()); }
		report(log, "raise(SIGUSR1) x1000", &r);
		set_tpidr(orig);
		log("  restored original value");
	}
	sigaction(SIGILL, &oill, NULL); sigaction(SIGSEGV, &osegv, NULL); sigaction(SIGBUS, &obus, NULL);
}

// S3c: the key is created from a constructor, as early as our image allows; spike_s3c reports it.
static pthread_key_t early_key;
static int early_rc = -1;
__attribute__((constructor(101))) static void make_key(void) { early_rc = pthread_key_create(&early_key, NULL); }

// S4/lxk: claim the fixed slot the converted stubs use (lx_abi.h). Keys come out in increasing order; the ones
// below the slot are handed back. [VERIFY on each new iPadOS: allocation order]
static pthread_key_t lx_key = (pthread_key_t)-1;
__attribute__((constructor(102))) static void claim_lx_slot(void) {
	pthread_key_t got[400]; int n = 0;
	while (n < 400 && !pthread_key_create(&got[n], NULL) && got[n] < LX_IOS_TSD_SLOT) n++;
	if (n < 400 && got[n] == LX_IOS_TSD_SLOT) lx_key = got[n];
	else if (n < 400) pthread_key_delete(got[n]);
	for (int i = 0; i < n; i++) pthread_key_delete(got[i]);
}
unsigned long spike_lx_key(void) { return (unsigned long)lx_key; }

unsigned long spike_s3c_key(void) { return early_rc ? ~0ul : (unsigned long)early_key; }

void spike_s3c(spike_log_fn log) {
	log("S3c: fixed TSD slot readable from asm via tpidrro_el0?");
	log("  early pthread_key_create rc=%d key=%lu  (run the app several times: must be identical)",
	    early_rc, (unsigned long)early_key);
	if (early_rc) return;
	static int marker;
	pthread_setspecific(early_key, &marker);
	uint64_t base = get_tpidrro();
	log("  tpidrro_el0=0x%016llx (low 3 bits=%llu)", (unsigned long long)base, (unsigned long long)(base & 7));
	void **tsd = (void **)(base & ~7ull);  // [VERIFY] low bits may hold the CPU number on some XNU versions
	void *via_asm = tsd[early_key];
	log("  tsd[key]=%p  &marker=%p  -> %s", via_asm, (void *)&marker, via_asm == &marker ? "PASS" : "MISMATCH");
	pthread_key_t k2; pthread_key_create(&k2, NULL);
	log("  a second key created now = %lu", (unsigned long)k2);
	pthread_key_delete(k2);
}

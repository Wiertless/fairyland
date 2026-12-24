// Priority-inheritance futexes as PipeWire's loops and pthread mutexes use them, wake bitsets, WAKE_OP
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static volatile int at;
#define CHECK(x) do { at = __LINE__; if (!(x)) { printf("pifutex: FAIL %s (line %d, errno %d)\n", #x, __LINE__, errno); return 1; } } while (0)
enum { WAIT = 0, WAKE = 1, WAKE_OP = 5, LOCK_PI = 6, UNLOCK_PI = 7, TRYLOCK_PI = 8, WAIT_BITSET = 9, WAKE_BITSET = 10,
       WAIT_REQUEUE_PI = 11, CMP_REQUEUE_PI = 12, LOCK_PI2 = 13, PRIVATE = 128 };
#define WAITERS 0x80000000u
#define DIED 0x40000000u
typedef _Atomic uint32_t word;

static long fx(word *a, int op, uint32_t val, const void *ts, word *b, uint32_t v3) { return syscall(SYS_futex, a, op, val, ts, b, v3); }
static uint32_t tid(void) { return (uint32_t)syscall(SYS_gettid); }
static struct timespec in_ms(clockid_t c, long ms) {
	struct timespec t;
	clock_gettime(c, &t);
	t.tv_nsec += ms * 1000000;
	t.tv_sec += t.tv_nsec / 1000000000, t.tv_nsec %= 1000000000;
	return t;
}
static void ms(long n) { struct timespec t = {n / 1000, n % 1000 * 1000000}; nanosleep(&t, NULL); }

static word w, w2;
static atomic_int stage, got;
static uint32_t other;

static void *holder(void *arg) {  // takes w, keeps it until stage 2
	other = tid();
	fx(&w, LOCK_PI | PRIVATE, 0, NULL, NULL, 0);
	stage = 1;
	while (stage != 2) ms(1);
	if (!arg) fx(&w, UNLOCK_PI | PRIVATE, 0, NULL, NULL, 0);
	return NULL;
}

static int basics(void) {
	pthread_t t;
	uint32_t me = tid();
	CHECK(!fx(&w, LOCK_PI | PRIVATE, 0, NULL, NULL, 0) && w == me);
	CHECK(fx(&w, LOCK_PI | PRIVATE, 0, NULL, NULL, 0) == -1 && errno == EDEADLK);
	CHECK(!fx(&w, UNLOCK_PI | PRIVATE, 0, NULL, NULL, 0) && w == 0);
	CHECK(fx(&w, UNLOCK_PI | PRIVATE, 0, NULL, NULL, 0) == -1 && errno == EPERM);
	CHECK(!fx(&w, TRYLOCK_PI | PRIVATE, 0, NULL, NULL, 0) && w == me);
	CHECK(!fx(&w, UNLOCK_PI, 0, NULL, NULL, 0) && w == 0);
	stage = 0;
	CHECK(!pthread_create(&t, NULL, holder, NULL));
	while (stage != 1) ms(1);
	CHECK((w & 0x3fffffff) == other);
	CHECK(fx(&w, TRYLOCK_PI | PRIVATE, 0, NULL, NULL, 0) == -1 && errno == EAGAIN);
	struct timespec ts = in_ms(CLOCK_REALTIME, 60), t0 = in_ms(CLOCK_MONOTONIC, 50), t1;
	CHECK(fx(&w, LOCK_PI | PRIVATE, 0, &ts, NULL, 0) == -1 && errno == ETIMEDOUT);
	clock_gettime(CLOCK_MONOTONIC, &t1);
	CHECK(t1.tv_sec > t0.tv_sec || (t1.tv_sec == t0.tv_sec && t1.tv_nsec >= t0.tv_nsec));
	ts = in_ms(CLOCK_MONOTONIC, 30);
	if (fx(&w, LOCK_PI2 | PRIVATE, 0, &ts, NULL, 0) == -1) CHECK(errno == ETIMEDOUT || errno == ENOSYS);
	CHECK((w & 0x3fffffff) == other);
	ts.tv_nsec = 1000000000;
	CHECK(fx(&w, LOCK_PI | PRIVATE, 0, &ts, NULL, 0) == -1 && errno == EINVAL);
	stage = 2;
	CHECK(!fx(&w, LOCK_PI | PRIVATE, 0, NULL, NULL, 0) && (w & 0x3fffffff) == me);
	CHECK(!pthread_join(t, NULL));
	CHECK(!fx(&w, UNLOCK_PI | PRIVATE, 0, NULL, NULL, 0));
	// its owner is gone
	stage = 0;
	CHECK(!pthread_create(&t, NULL, holder, (void *)1));
	while (stage != 1) ms(1);
	stage = 2;
	CHECK(!pthread_join(t, NULL));
	ms(20);
	CHECK(fx(&w, LOCK_PI | PRIVATE, 0, NULL, NULL, 0) == -1 && errno == ESRCH);
	w = 0;
	return 0;
}

// the owner ends while somebody waits: that one gets it, and is told
static void *heir(void *arg) {
	(void)arg;
	stage = 3;
	long r = fx(&w, LOCK_PI | PRIVATE, 0, NULL, NULL, 0);
	got = !r && (w & 0x3fffffff) == tid() && w & DIED;
	w = 0;
	return NULL;
}
static int orphan(void) {
	pthread_t a, b;
	stage = got = 0;
	CHECK(!pthread_create(&a, NULL, holder, (void *)1));
	while (stage != 1) ms(1);
	CHECK(!pthread_create(&b, NULL, heir, NULL));
	while (stage != 3) ms(1);
	ms(50);
	stage = 2;
	CHECK(!pthread_join(a, NULL) && !pthread_join(b, NULL) && got);
	return 0;
}

enum { THREADS = 6, ROUNDS = 20000 };
static long count;
static void *adder(void *arg) {
	(void)arg;
	uint32_t me = tid(), z;
	for (int i = 0; i < ROUNDS; i++) {
		z = 0;
		if (!atomic_compare_exchange_strong(&w, &z, me) && fx(&w, LOCK_PI | PRIVATE, 0, NULL, NULL, 0)) return (void *)1;
		count++;
		z = me;
		if (!atomic_compare_exchange_strong(&w, &z, 0) && fx(&w, UNLOCK_PI | PRIVATE, 0, NULL, NULL, 0)) return (void *)1;
	}
	return NULL;
}
static int contend(void) {
	pthread_t t[THREADS];
	void *r;
	count = 0;
	for (int i = 0; i < THREADS; i++) CHECK(!pthread_create(&t[i], NULL, adder, NULL));
	for (int i = 0; i < THREADS; i++) CHECK(!pthread_join(t[i], &r) && !r);
	CHECK(count == THREADS * ROUNDS && w == 0);
	return 0;
}

// a handler without SA_RESTART does not end the wait
static atomic_int handled;
static void on(int s) { (void)s; handled++; }
static void *waiter(void *arg) {
	(void)arg;
	other = tid();
	stage = 1;
	got = !fx(&w, LOCK_PI | PRIVATE, 0, NULL, NULL, 0);
	fx(&w, UNLOCK_PI | PRIVATE, 0, NULL, NULL, 0);
	return NULL;
}
static int interrupted(void) {
	struct sigaction sa = {.sa_handler = on};
	pthread_t t;
	sigaction(SIGUSR1, &sa, NULL);
	stage = got = 0;
	CHECK(!fx(&w, LOCK_PI | PRIVATE, 0, NULL, NULL, 0));
	CHECK(!pthread_create(&t, NULL, waiter, NULL));
	while (stage != 1) ms(1);
	ms(20);
	for (int i = 0; i < 5; i++) pthread_kill(t, SIGUSR1), ms(5);
	CHECK(!fx(&w, UNLOCK_PI | PRIVATE, 0, NULL, NULL, 0));
	CHECK(!pthread_join(t, NULL) && got && handled >= 1);
	return 0;
}

static pthread_mutex_t *mx;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static int turn;
static void *ping(void *arg) {
	int me = arg != NULL;
	for (int i = 0; i < 500; i++) {
		pthread_mutex_lock(mx);
		while (turn != me) pthread_cond_wait(&cv, mx);
		turn = !me;
		pthread_cond_broadcast(&cv);
		pthread_mutex_unlock(mx);
	}
	return NULL;
}
static void *dies(void *arg) { (void)arg; pthread_mutex_lock(mx); return NULL; }

static int mutexes(void) {
	static pthread_mutex_t m;
	pthread_mutexattr_t a;
	pthread_t t[2];
	pthread_mutexattr_init(&a);
	CHECK(!pthread_mutexattr_setprotocol(&a, PTHREAD_PRIO_INHERIT));
	CHECK(!pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE));
	mx = &m;
	CHECK(!pthread_mutex_init(mx, &a));
	CHECK(!pthread_mutex_lock(mx) && !pthread_mutex_lock(mx) && !pthread_mutex_unlock(mx) && !pthread_mutex_unlock(mx));
	CHECK(!pthread_create(&t[0], NULL, ping, NULL) && !pthread_create(&t[1], NULL, ping, (void *)1));
	CHECK(!pthread_join(t[0], NULL) && !pthread_join(t[1], NULL));
	CHECK(!pthread_mutex_destroy(mx));
	CHECK(!pthread_mutexattr_settype(&a, PTHREAD_MUTEX_NORMAL) && !pthread_mutexattr_setrobust(&a, PTHREAD_MUTEX_ROBUST));
	CHECK(!pthread_mutex_init(mx, &a) && !pthread_create(&t[0], NULL, dies, NULL) && !pthread_join(t[0], NULL));
	CHECK(pthread_mutex_lock(mx) == EOWNERDEAD && !pthread_mutex_consistent(mx) && !pthread_mutex_unlock(mx));
	CHECK(!pthread_mutex_lock(mx) && !pthread_mutex_unlock(mx) && !pthread_mutex_destroy(mx));
	// between processes, one of which is killed while it holds it
	struct { pthread_mutex_t m; long n; _Atomic int held; } *s = mmap(NULL, 16384, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	CHECK(s != MAP_FAILED && !pthread_mutexattr_setpshared(&a, PTHREAD_PROCESS_SHARED) && !pthread_mutex_init(&s->m, &a));
	pid_t kid[3];
	int st;
	for (int k = 0; k < 3; k++) {
		if (!(kid[k] = fork())) {
			for (int i = 0; i < 2000; i++) { if (pthread_mutex_lock(&s->m)) _exit(1); s->n++; if (pthread_mutex_unlock(&s->m)) _exit(2); }
			_exit(0);
		}
	}
	for (int k = 0; k < 3; k++) CHECK(waitpid(kid[k], &st, 0) == kid[k] && !st);
	CHECK(s->n == 6000);
	if (!(kid[0] = fork())) { pthread_mutex_lock(&s->m); s->held = 1; for (;;) pause(); }
	while (!s->held) ms(1);
	if (!(kid[1] = fork())) _exit(pthread_mutex_lock(&s->m) == EOWNERDEAD && !pthread_mutex_consistent(&s->m) && !pthread_mutex_unlock(&s->m) ? 0 : 1);
	ms(50);
	CHECK(!kill(kid[0], SIGKILL) && waitpid(kid[0], &st, 0) == kid[0]);
	CHECK(waitpid(kid[1], &st, 0) == kid[1] && !st);
	CHECK(!pthread_mutex_lock(&s->m) && !pthread_mutex_unlock(&s->m));
	return 0;
}

static void *requeued(void *arg) {
	(void)arg;
	stage++;
	long r = fx(&w2, WAIT_REQUEUE_PI | PRIVATE, 7, NULL, &w, 0);
	if (!r && (w & 0x3fffffff) == tid()) got++;
	fx(&w, UNLOCK_PI | PRIVATE, 0, NULL, NULL, 0);
	return NULL;
}
static int requeue(void) {
	pthread_t t[3];
	stage = got = 0;
	w = 0, w2 = 7;
	CHECK(fx(&w2, WAIT_REQUEUE_PI | PRIVATE, 6, NULL, &w, 0) == -1 && errno == EAGAIN);
	struct timespec ts = in_ms(CLOCK_MONOTONIC, 20);
	CHECK(fx(&w2, WAIT_REQUEUE_PI | PRIVATE, 7, &ts, &w, 0) == -1 && errno == ETIMEDOUT);
	CHECK(!fx(&w, LOCK_PI | PRIVATE, 0, NULL, NULL, 0));
	for (int i = 0; i < 3; i++) CHECK(!pthread_create(&t[i], NULL, requeued, NULL));
	while (stage != 3) ms(1);
	ms(50);
	CHECK(fx(&w2, CMP_REQUEUE_PI | PRIVATE, 1, (void *)100, &w, 6) == -1 && errno == EAGAIN);
	CHECK(fx(&w2, CMP_REQUEUE_PI | PRIVATE, 1, (void *)100, &w, 7) == 3);
	ms(20);
	CHECK(!got);
	CHECK(!fx(&w, UNLOCK_PI | PRIVATE, 0, NULL, NULL, 0));
	for (int i = 0; i < 3; i++) CHECK(!pthread_join(t[i], NULL));
	CHECK(got == 3);
	return 0;
}

static void *bitwait(void *arg) {
	uint32_t b = (uint32_t)(uintptr_t)arg;
	stage++;
	if (!fx(&w, WAIT_BITSET | PRIVATE, 0, NULL, NULL, b)) got |= (int)b;
	return NULL;
}
static int bitsets(void) {
	pthread_t t[2];
	stage = got = 0, w = 0;
	CHECK(fx(&w, WAIT_BITSET | PRIVATE, 0, NULL, NULL, 0) == -1 && errno == EINVAL);
	CHECK(fx(&w, WAKE_BITSET | PRIVATE, 1, NULL, NULL, 0) == -1 && errno == EINVAL);
	CHECK(!pthread_create(&t[0], NULL, bitwait, (void *)1) && !pthread_create(&t[1], NULL, bitwait, (void *)2));
	while (stage != 2) ms(1);
	ms(50);
	CHECK(fx(&w, WAKE_BITSET | PRIVATE, 9, NULL, NULL, 4) == 0);
	CHECK(fx(&w, WAKE_BITSET | PRIVATE, 9, NULL, NULL, 2) == 1 && !pthread_join(t[1], NULL) && got == 2);
	CHECK(fx(&w, WAKE | PRIVATE, 9, NULL, NULL, 0) == 1 && !pthread_join(t[0], NULL) && got == 3);
	// WAKE_OP: *b |= 1 << 4, waiters of a woken; those of b because its old value was > 2
	stage = got = 0, w = 0, w2 = 3;
	CHECK(!pthread_create(&t[0], NULL, bitwait, (void *)1));
	while (stage != 1) ms(1);
	ms(50);
	CHECK(fx(&w, WAKE_OP | PRIVATE, 1, (void *)1, &w2, 1u << 31 | 2u << 28 | 4u << 24 | 4u << 12 | 2) == 1 && w2 == 19);
	CHECK(!pthread_join(t[0], NULL));
	stage = got = 0;
	CHECK(!pthread_create(&t[0], NULL, bitwait, (void *)1));
	while (stage != 1) ms(1);
	ms(50);
	CHECK(fx(&w2, WAKE_OP | PRIVATE, 1, (void *)1, &w, 0u << 28 | 1u << 24 | 5u << 12 | 0) == 0 && w == 5);  // set 5; old != 0? no
	CHECK(fx(&w2, WAKE_OP | PRIVATE, 1, (void *)1, &w, 1u << 28 | 0u << 24 | 0xfffu << 12 | 5) == 1 && w == 4);  // add -1; old == 5
	CHECK(!pthread_join(t[0], NULL));
	CHECK(fx((word *)((char *)&w + 1), WAKE | PRIVATE, 1, NULL, NULL, 0) == -1 && errno == EINVAL);
	struct timespec bad = {-1, 0};
	CHECK(fx(&w, WAIT | PRIVATE, 4, &bad, NULL, 0) == -1 && errno == EINVAL);
	return 0;
}

static void late(int sig) {
	(void)sig;
	char b[60];
	int n = snprintf(b, sizeof b, "pifutex FAIL: hangs at line %d\n", at);
	(void)!write(1, b, (size_t)n);
	_exit(1);
}

int main(void) {
	signal(SIGALRM, late), alarm(45);
	if (basics() || orphan() || contend() || interrupted() || mutexes() || requeue() || bitsets()) return 1;
	puts("pifutex ok");
	return 0;
}

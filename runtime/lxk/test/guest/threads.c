// lxk guest test: pthreads (clone + futex + CLONE_CHILD_CLEARTID join), mutex, condvar ping-pong, timed wait.
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <time.h>

#define N 8
#define ITERS 20000
static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static long counter;
static int turn, rounds;
static __thread int tls_id;

static void *worker(void *arg) {
	tls_id = (int)(long)arg;
	for (int i = 0; i < ITERS; i++) { pthread_mutex_lock(&m); counter++; pthread_mutex_unlock(&m); }
	return (void *)(long)tls_id;
}

static void *pong(void *arg) {
	(void)arg;
	for (int i = 0; i < 1000; i++) {
		pthread_mutex_lock(&m);
		while (turn != 1) pthread_cond_wait(&cv, &m);
		turn = 0; rounds++;
		pthread_cond_signal(&cv);
		pthread_mutex_unlock(&m);
	}
	return NULL;
}

int main(void) {
	pthread_t t[N];
	tls_id = -1;
	for (long i = 0; i < N; i++) if (pthread_create(&t[i], NULL, worker, (void *)i)) { puts("create failed"); return 1; }
	long sum = 0;
	for (int i = 0; i < N; i++) { void *r; pthread_join(t[i], &r); sum += (long)r; }
	if (counter != (long)N * ITERS || sum != N * (N - 1) / 2 || tls_id != -1) {
		printf("FAIL counter %ld sum %ld tls %d\n", counter, sum, tls_id); return 1;
	}
	pthread_t p;
	pthread_create(&p, NULL, pong, NULL);
	for (int i = 0; i < 1000; i++) {
		pthread_mutex_lock(&m);
		turn = 1; pthread_cond_signal(&cv);
		while (turn != 0) pthread_cond_wait(&cv, &m);
		pthread_mutex_unlock(&m);
	}
	pthread_join(p, NULL);
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_nsec += 50 * 1000000; if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
	pthread_mutex_lock(&m);
	int e = pthread_cond_timedwait(&cv, &m, &ts);
	pthread_mutex_unlock(&m);
	printf("threads ok %ld rounds %d timedwait %s\n", counter, rounds, e == ETIMEDOUT ? "ETIMEDOUT" : "?");
	return e == ETIMEDOUT && rounds == 1000 ? 0 : 1;
}

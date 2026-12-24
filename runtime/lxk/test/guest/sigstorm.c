// Signals for the process as fast as they are taken: two threads that block them send one each and wait until its handler
// ran, a third does something else all the while, and nothing may get lost (it would hang: alarm). Prints "sigstorm ok".
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static sem_t taken[2];
static volatile int stop, done, how;
static volatile long ops, sent;
static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static pthread_once_t once;
static void nothing(void) {}
static void on(int s) { int e = errno; sem_post(&taken[s == SIGUSR2]); errno = e; }

static void *sender(void *a) {
	int which = a != NULL;
	while (!stop) {
		while (sem_wait(&taken[which])) {}
		kill(getpid(), which ? SIGUSR2 : SIGUSR1);
		__atomic_add_fetch(&sent, 1, __ATOMIC_RELAXED);
	}
	while (sem_wait(&taken[which])) {}  // the last one is taken too
	return NULL;
}

static void *worker(void *a) {
	sigset_t s;
	(void)a;
	sigemptyset(&s), sigaddset(&s, SIGUSR1), sigaddset(&s, SIGUSR2);
	pthread_sigmask(SIG_UNBLOCK, &s, NULL);
	char buf[64];
	int p[2];
	if (pipe(p)) return NULL;
	for (; !done; ops++) switch (how) {
	case 0: break;                                                                       // only its own code
	case 1: once = (pthread_once_t)PTHREAD_ONCE_INIT, pthread_once(&once, nothing); break;
	case 2: if (!pthread_mutex_trylock(&m)) pthread_mutex_unlock(&m); break;
	case 3: {  // a wait with a timeout, which no signal ends early
		struct timespec t, e;
		clock_gettime(CLOCK_REALTIME, &t);
		e = t;
		e.tv_nsec += 2000000;
		if (e.tv_nsec >= 1000000000) e.tv_sec++, e.tv_nsec -= 1000000000;
		pthread_mutex_lock(&m);
		int r = pthread_cond_timedwait(&cv, &m, &e);
		pthread_mutex_unlock(&m);
		if (r != ETIMEDOUT && r) printf("cond_timedwait: %d\n", r);
		break;
	}
	case 4: if (write(p[1], buf, 64) != 64 || read(p[0], buf, 64) != 64) printf("pipe: errno %d\n", errno); break;
	case 5: { pid_t k = fork(); if (!k) _exit(0); while (waitpid(k, NULL, 0) < 0 && errno == EINTR) {} break; }
	}
	close(p[0]), close(p[1]);
	return NULL;
}

int main(void) {
	static const char *const names[] = {"code", "once", "trylock", "timedwait", "pipe", "fork"};
	sigset_t s;
	struct sigaction sa = {.sa_handler = on};
	sigaction(SIGUSR1, &sa, NULL), sigaction(SIGUSR2, &sa, NULL);
	sigemptyset(&s), sigaddset(&s, SIGUSR1), sigaddset(&s, SIGUSR2);
	pthread_sigmask(SIG_BLOCK, &s, NULL);
	setvbuf(stdout, NULL, _IOLBF, 0);
	for (how = 0; how < 6; how++) {
		pthread_t w, a, b;
		stop = done = 0, ops = sent = 0;
		sem_init(&taken[0], 0, 1), sem_init(&taken[1], 0, 1);
		alarm(20);
		pthread_create(&w, NULL, worker, NULL), pthread_create(&a, NULL, sender, NULL), pthread_create(&b, NULL, sender, &s);
		nanosleep(&(struct timespec){0, 400000000}, NULL);
		stop = 1;
		pthread_join(a, NULL), pthread_join(b, NULL);
		done = 1;
		pthread_join(w, NULL);
		printf("%s: %ld signals, %ld rounds\n", names[how], sent, ops);
	}
	puts("sigstorm ok");
	return 0;
}

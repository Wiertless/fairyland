// Cross-process semaphores (shared futexes): parent and a fork child each map one file MAP_SHARED (the child maps
// it again, at another address) and ping-pong two pshared sem_t 1000 times. Polling wakeups (1-20 ms each) would take
// seconds; a real cross-process wake takes microseconds. Prints "shmsem ok".
#include <fcntl.h>
#include <semaphore.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define N 1000

static double now(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

int main(void) {
	char path[] = "/tmp/shmsem.XXXXXX";
	int fd = mkstemp(path);
	if (fd < 0 || ftruncate(fd, 16384)) { puts("shmsem FAIL file"); return 1; }
	unlink(path);
	sem_t *s = mmap(NULL, 16384, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (s == MAP_FAILED || sem_init(&s[0], 1, 0) || sem_init(&s[1], 1, 0)) { puts("shmsem FAIL init"); return 1; }
	fflush(stdout);
	pid_t p = fork();
	if (p == 0) {
		sem_t *q = mmap(NULL, 16384, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);  // fresh view of the shared file
		if (q == MAP_FAILED) _exit(2);
		for (int i = 0; i <= N; i++) { sem_wait(&q[0]); sem_post(&q[1]); }
		_exit(0);
	}
	sem_post(&s[0]); sem_wait(&s[1]);  // warm-up round: the child has started (not timed)
	double t0 = now();
	for (int i = 0; i < N; i++) { sem_post(&s[0]); sem_wait(&s[1]); }
	double dt = now() - t0;
	int st;
	waitpid(p, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) { printf("shmsem FAIL child status %#x\n", st); return 1; }
	if (dt >= 2) { printf("shmsem FAIL %d round trips took %.3f s\n", N, dt); return 1; }
	printf("shmsem ok\n");
	fprintf(stderr, "shmsem: %d round trips %.1f ms\n", N, dt * 1e3);
	return 0;
}

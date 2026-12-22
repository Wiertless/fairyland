// How to get 64 MiB of anonymous memory into a file another process maps privately, fastest (macOS experiment).
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define N (64ull << 20)
static char *mem;
static int fd;
static double ms(void) { return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6; }
static int nt;
static void *part(void *a) {
	uint64_t i = (uint64_t)(uintptr_t)a, len = N / (uint64_t)nt;
	if (pwrite(fd, mem + i * len, len, (off_t)(i * len)) != (ssize_t)len) perror("pwrite");
	return NULL;
}
static void run(const char *name, int threads, int map, int nocache) {
	double w = 0, r = 0, c = 0;
	const int reps = 10;
	for (int k = 0; k < reps; k++) {
		char path[] = "/tmp/imgexp.XXXXXX";
		fd = mkstemp(path);
		unlink(path);
		if (nocache) fcntl(fd, F_NOCACHE, 1);
		double t0 = ms();
		if (map) {
			ftruncate(fd, N);
			char *m = mmap(NULL, N, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
			memcpy(m, mem, N);
			munmap(m, N);
		} else {
			nt = threads;
			pthread_t th[8];
			for (int i = 1; i < threads; i++) pthread_create(&th[i], NULL, part, (void *)(uintptr_t)i);
			part(0);
			for (int i = 1; i < threads; i++) pthread_join(th[i], NULL);
		}
		double t1 = ms();
		volatile char *m = mmap(NULL, N, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
		for (uint64_t o = 0; o < N; o += 16384) m[o]++;
		munmap((void *)m, N);
		double t2 = ms();
		close(fd);
		double t3 = ms();
		w += t1 - t0; r += t2 - t1; c += t3 - t2;
	}
	printf("imgexp %-12s write %6.1f ms, map+touch+unmap %6.1f ms, close %6.1f ms\n", name, w / reps, r / reps, c / reps);
}
int main(void) {
	mem = mmap(NULL, N, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
	memset(mem, 1, N);
	run("pwrite", 1, 0, 0);
	run("pwrite-2", 2, 0, 0);
	run("pwrite-4", 4, 0, 0);
	run("mmap+memcpy", 1, 1, 0);
	run("nocache", 1, 0, 1);
	return 0;
}

// MAP_SHARED memory across fork: anonymous, file-backed (at an offset, split by mprotect / munmap, PROT_NONE at
// fork), memfd (with mremap), a grandchild, and a process-shared mutex + condition variable. Private memory stays
// private. Every wait has a timeout. Prints "shmfork ok".
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define U 16384ul  // a multiple of every page size we meet
#define CHECK(c) do { if (!(c)) { printf("shmfork FAIL line %d errno %d\n", __LINE__, errno); exit(1); } } while (0)

struct sync {
	pthread_mutex_t m;
	pthread_cond_t c;
	int turn, rounds;
};

static void reap(pid_t p) {
	int st;
	CHECK(waitpid(p, &st, 0) == p);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) { printf("shmfork FAIL child status %#x\n", st); exit(1); }
}

static void until(_Atomic int *f, int v) {  // waits (5 s at most) for *f == v
	for (int i = 0; i < 5000 && atomic_load(f) != v; i++) usleep(1000);
	CHECK(atomic_load(f) == v);
}

// Takes turns (me = 0 / 1) under the shared mutex, 100 rounds each.
static void pingpong(struct sync *s, int me) {
	for (int i = 0; i < 100; i++) {
		struct timespec dl;
		clock_gettime(CLOCK_REALTIME, &dl);
		dl.tv_sec += 5;
		CHECK(!pthread_mutex_timedlock(&s->m, &dl));
		while (s->turn != me) CHECK(!pthread_cond_timedwait(&s->c, &s->m, &dl));
		s->turn = !me;
		s->rounds++;
		pthread_cond_broadcast(&s->c);
		pthread_mutex_unlock(&s->m);
	}
}

static char *map(size_t n, int flags, int fd, off_t off) {
	char *p = mmap(NULL, n, PROT_READ | PROT_WRITE, flags, fd, off);
	CHECK(p != MAP_FAILED);
	return p;
}

int main(void) {
	alarm(30);
	_Atomic int *flag = (void *)map(U, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	int *priv = (void *)map(U, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	struct sync *s = (void *)map(U, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	pthread_mutexattr_t ma;
	pthread_condattr_t ca;
	CHECK(!pthread_mutexattr_init(&ma) && !pthread_mutexattr_setpshared(&ma, PTHREAD_PROCESS_SHARED));
	CHECK(!pthread_condattr_init(&ca) && !pthread_condattr_setpshared(&ca, PTHREAD_PROCESS_SHARED));
	CHECK(!pthread_mutex_init(&s->m, &ma) && !pthread_cond_init(&s->c, &ca));

	// anonymous, cut into pieces: [0,1) rw, [1,2) PROT_NONE, [2,3) unmapped, [3,4) read-only, [4,6) rw
	char *a = map(6 * U, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	for (int i = 0; i < 6; i++) a[i * U] = (char)('a' + i);
	CHECK(!mprotect(a + U, U, PROT_NONE) && !munmap(a + 2 * U, U) && !mprotect(a + 3 * U, U, PROT_READ));

	// a file: the same range mapped twice, one of them at an offset
	char path[] = "/tmp/shmfork.XXXXXX";
	int fd = mkstemp(path);
	CHECK(fd >= 0 && !ftruncate(fd, 4 * U));
	unlink(path);
	char *f0 = map(3 * U, MAP_SHARED, fd, 0), *f1 = map(U, MAP_SHARED, fd, 2 * U);
	char *fro = mmap(NULL, U, PROT_READ, MAP_SHARED, fd, 3 * U);
	CHECK(fro != MAP_FAILED);
	strcpy(f0 + 2 * U, "before");
	CHECK(!strcmp(f1, "before"));

	int mfd = memfd_create("shmfork", MFD_CLOEXEC);
	CHECK(mfd >= 0 && !ftruncate(mfd, U));
	char *m = map(U, MAP_SHARED, mfd, 0);
	strcpy(m, "memfd");

	fflush(stdout);
	pid_t p = fork();
	CHECK(p >= 0);
	if (!p) {
		alarm(20);
		CHECK(a[0] == 'a' && a[3 * U] == 'd' && a[4 * U] == 'e' && a[5 * U] == 'f');
		CHECK(!mprotect(a + U, U, PROT_READ | PROT_WRITE) && a[U] == 'b');
		CHECK(!strcmp(f1, "before") && !strcmp(m, "memfd"));
		priv[0] = 7;
		pingpong(s, 1);
		until(flag, 1);  // the parent has written
		CHECK(a[0] == 'P' && a[5 * U] == 'Q' && !strcmp(f0, "parent") && !strcmp(fro, "ro") && !strcmp(m, "parent memfd"));
		a[U] = 'C';
		a[4 * U] = 'D';
		strcpy(f1, "child");
		strcpy(m, "child memfd");
		// DONTNEED keeps shared data
		CHECK(!madvise(a + 4 * U, U, MADV_DONTNEED) && a[4 * U] == 'D');
		CHECK(!madvise(m, U, MADV_DONTNEED) && !strcmp(m, "child memfd"));
		// mremap of shared memory: grow (the file first), it stays the same memory; then shrink
		CHECK(!ftruncate(mfd, 4 * U));
		char *g = mremap(m, U, 3 * U, MREMAP_MAYMOVE);
		CHECK(g != MAP_FAILED && !strcmp(g, "child memfd"));
		strcpy(g + 2 * U, "grown");
		g = mremap(g, 3 * U, U, 0);
		CHECK(g != MAP_FAILED && !strcmp(g, "child memfd"));
		strcpy(g, "after mremap");
		pid_t q = fork();  // grandchild: still the same memory
		CHECK(q >= 0);
		if (!q) {
			alarm(10);
			CHECK(a[U] == 'C' && !strcmp(g, "after mremap"));
			a[5 * U] = 'G';
			strcpy(f0 + 2 * U, "grandchild");
			strcpy(g, "grandchild memfd");
			CHECK(!munmap(a, 2 * U));
			atomic_store(flag, 2);
			_exit(0);
		}
		reap(q);
		CHECK(a[0] == 'P' && a[5 * U] == 'G');  // unmapping in the grandchild left ours
		_exit(0);
	}
	pingpong(s, 0);
	a[0] = 'P';
	a[5 * U] = 'Q';
	strcpy(f0, "parent");
	CHECK(pwrite(fd, "ro", 3, 3 * U) == 3);
	strcpy(m, "parent memfd");
	atomic_store(flag, 1);
	until(flag, 2);
	reap(p);
	CHECK(s->rounds == 200);
	CHECK(priv[0] == 0);
	CHECK(!mprotect(a + U, U, PROT_READ) && a[U] == 'C');
	CHECK(a[4 * U] == 'D' && a[5 * U] == 'G' && a[3 * U] == 'd');
	CHECK(!strcmp(f1, "grandchild") && !strcmp(m, "grandchild memfd"));
	char buf[16];
	CHECK(pread(fd, buf, 11, 2 * U) == 11 && !strcmp(buf, "grandchild"));
	CHECK(pread(mfd, buf, 6, 2 * U) == 6 && !strcmp(buf, "grown"));
	puts("shmfork ok");
	return 0;
}

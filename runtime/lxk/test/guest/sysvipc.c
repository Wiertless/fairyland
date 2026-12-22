// System V shared memory and semaphores across processes: keys and IPC_PRIVATE, IPC_STAT (attach counts through
// fork, munmap, exit), IPC_RMID, atomic semop, blocking with wakeup / timeout / signal / removal, SEM_UNDO on exit and
// on SIGKILL. Every wait has a timeout. Prints "sysvipc ok".
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/mman.h>
#include <sys/sem.h>
#include <sys/shm.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define U 16384ul
#define CHECK(c) do { if (!(c)) { printf("sysvipc FAIL line %d errno %d\n", __LINE__, errno); exit(1); } } while (0)
#define FAILS(call, e) CHECK((long)(call) == -1 && errno == (e))

union semun { int val; struct semid_ds *buf; unsigned short *array; };

static int shmid = -1, semid = -1;
static void cleanup(void) {
	if (shmid >= 0) shmctl(shmid, IPC_RMID, NULL);
	if (semid >= 0) semctl(semid, 0, IPC_RMID);
}

static void reap(pid_t p) {
	int st;
	CHECK(waitpid(p, &st, 0) == p);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) { printf("sysvipc FAIL child status %#x\n", st); exit(1); }
}

static unsigned long nattch(int id) {
	struct shmid_ds ds;
	CHECK(!shmctl(id, IPC_STAT, &ds));
	return ds.shm_nattch;
}

static int op(int num, int n, int flg) {  // blocks 5 s at most
	struct sembuf b = {num, n, flg};
	struct timespec t = {5, 0};
	return semtimedop(semid, &b, 1, &t);
}

static int val(int num) { return semctl(semid, num, GETVAL); }

static void until_waiter(int num, int cmd) {
	for (int i = 0; i < 5000 && semctl(semid, num, cmd) != 1; i++) usleep(1000);
	CHECK(semctl(semid, num, cmd) == 1);
}

static void on_usr1(int s) { (void)s; }

static void shm_tests(void) {
	shmid = shmget(IPC_PRIVATE, 3 * U + 5, IPC_CREAT | 0600);
	CHECK(shmid >= 0);
	struct shmid_ds ds;
	CHECK(!shmctl(shmid, IPC_STAT, &ds));
	CHECK(ds.shm_segsz == 3 * U + 5 && ds.shm_nattch == 0 && ds.shm_cpid == getpid() && (ds.shm_perm.mode & 0777) == 0600);
	char *p = shmat(shmid, NULL, 0);
	CHECK(p != (void *)-1 && p[0] == 0);
	CHECK(nattch(shmid) == 1);
	strcpy(p, "one");
	char *ro = shmat(shmid, NULL, SHM_RDONLY);
	CHECK(ro != (void *)-1 && ro != p && !strcmp(ro, "one") && nattch(shmid) == 2);
	CHECK(!shmdt(ro) && nattch(shmid) == 1);
	FAILS(shmdt(ro), EINVAL);
	FAILS(shmdt(p + U), EINVAL);

	fflush(stdout);
	pid_t c = fork();
	CHECK(c >= 0);
	if (!c) {
		alarm(10);
		CHECK(nattch(shmid) == 2 && !strcmp(p, "one"));
		strcpy(p + 2 * U, "child");
		char *q = shmat(shmid, NULL, 0);
		CHECK(q != (void *)-1 && !strcmp(q + 2 * U, "child") && nattch(shmid) == 3);
		_exit(0);  // exit detaches both
	}
	reap(c);
	CHECK(!strcmp(p + 2 * U, "child") && nattch(shmid) == 1);

	// removed while attached: the memory stays until the last detach
	CHECK(!shmctl(shmid, IPC_RMID, NULL));
	CHECK(!strcmp(p, "one") && nattch(shmid) == 1);
	CHECK(!shmdt(p));
	CHECK(shmctl(shmid, IPC_STAT, &ds) == -1 && (errno == EINVAL || errno == EIDRM));
	shmid = -1;

	// keys; a child that attaches by key; munmap instead of shmdt
	key_t key = 0x66790000 | (getpid() & 0xffff);
	FAILS(shmget(key, U, 0600), ENOENT);
	shmid = shmget(key, U, IPC_CREAT | IPC_EXCL | 0600);
	CHECK(shmid >= 0);
	FAILS(shmget(key, U, IPC_CREAT | IPC_EXCL | 0600), EEXIST);
	FAILS(shmget(key, 2 * U, 0600), EINVAL);
	CHECK(shmget(key, 0, 0) == shmid);
	p = shmat(shmid, NULL, 0);
	CHECK(p != (void *)-1);
	c = fork();
	CHECK(c >= 0);
	if (!c) {
		alarm(10);
		CHECK(!munmap(p, U) && nattch(shmid) == 1);
		int id = shmget(key, 0, 0);
		char *q = shmat(id, NULL, 0);
		CHECK(id == shmid && q != (void *)-1);
		strcpy(q, "by key");
		_exit(0);
	}
	reap(c);
	CHECK(!strcmp(p, "by key") && nattch(shmid) == 1);
	CHECK(!shmdt(p) && !shmctl(shmid, IPC_RMID, NULL));
	FAILS(shmget(key, U, 0600), ENOENT);
	shmid = -1;
}

static void sem_tests(void) {
	semid = semget(IPC_PRIVATE, 3, IPC_CREAT | 0600);
	CHECK(semid >= 0);
	struct semid_ds ds;
	union semun a = {.buf = &ds};
	CHECK(!semctl(semid, 0, IPC_STAT, a) && ds.sem_nsems == 3 && (ds.sem_perm.mode & 0777) == 0600);
	CHECK(val(0) == 0);
	a.val = 2;
	CHECK(!semctl(semid, 0, SETVAL, a) && val(0) == 2 && semctl(semid, 0, GETPID) == getpid());
	unsigned short v[3] = {1, 0, 5}, w[3] = {9, 9, 9};
	a.array = v;
	CHECK(!semctl(semid, 0, SETALL, a));
	a.array = w;
	CHECK(!semctl(semid, 0, GETALL, a) && w[0] == 1 && w[1] == 0 && w[2] == 5);
	FAILS(semctl(semid, 3, GETVAL), EINVAL);
	FAILS(op(3, 1, 0), EFBIG);
	FAILS(op(2, 32767, 0), ERANGE);

	// all or nothing
	struct sembuf two[2] = {{0, -1, IPC_NOWAIT}, {1, -1, IPC_NOWAIT}};
	FAILS(semop(semid, two, 2), EAGAIN);
	CHECK(val(0) == 1 && val(1) == 0);
	struct timespec shortly = {0, 50000000};
	struct sembuf take = {1, -1, 0};
	FAILS(semtimedop(semid, &take, 1, &shortly), EAGAIN);

	// a blocked process is counted and woken; wait-for-zero
	fflush(stdout);
	pid_t c = fork();
	CHECK(c >= 0);
	if (!c) {
		alarm(10);
		CHECK(!op(1, -1, 0));
		CHECK(!op(0, 0, 0));  // wait for zero
		CHECK(!op(1, 3, 0));
		_exit(0);
	}
	until_waiter(1, GETNCNT);
	CHECK(!op(1, 1, 0));
	until_waiter(0, GETZCNT);
	CHECK(!op(0, -1, 0));
	reap(c);
	CHECK(val(1) == 3 && val(0) == 0);

	// a signal interrupts, even with SA_RESTART
	struct sigaction sa = {.sa_handler = on_usr1, .sa_flags = SA_RESTART};
	sigaction(SIGUSR1, &sa, NULL);
	c = fork();
	CHECK(c >= 0);
	if (!c) {
		alarm(10);
		FAILS(op(0, -1, 0), EINTR);
		_exit(0);
	}
	until_waiter(0, GETNCNT);
	usleep(50000);
	CHECK(!kill(c, SIGUSR1));
	reap(c);
	CHECK(semctl(semid, 0, GETNCNT) == 0);

	// SEM_UNDO: taken back when the process ends, however it ends
	a.val = 5;
	CHECK(!semctl(semid, 0, SETVAL, a));
	c = fork();
	CHECK(c >= 0);
	if (!c) {
		alarm(10);
		CHECK(!op(0, -3, SEM_UNDO) && !op(2, 4, SEM_UNDO) && val(0) == 2);
		_exit(0);
	}
	reap(c);
	CHECK(val(0) == 5 && val(2) == 5);
	c = fork();
	CHECK(c >= 0);
	if (!c) {
		alarm(10);
		CHECK(!op(0, -5, SEM_UNDO) && !op(1, 1, 0));
		pause();
		_exit(1);
	}
	CHECK(!op(1, -4, 0));  // 3 + its 1: it holds semaphore 0
	CHECK(val(0) == 0);
	CHECK(!kill(c, SIGKILL));
	CHECK(!op(0, -5, 0));  // the undo wakes us
	int st;
	CHECK(waitpid(c, &st, 0) == c && WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL);
	// SETVAL forgets the adjustments
	c = fork();
	CHECK(c >= 0);
	if (!c) {
		alarm(10);
		CHECK(!op(0, 2, SEM_UNDO));
		a.val = 7;
		CHECK(!semctl(semid, 0, SETVAL, a));
		_exit(0);
	}
	reap(c);
	CHECK(val(0) == 7);

	// removal wakes the blocked
	c = fork();
	CHECK(c >= 0);
	if (!c) {
		alarm(10);
		FAILS(op(1, -1, 0), EIDRM);
		_exit(0);
	}
	until_waiter(1, GETNCNT);
	CHECK(!semctl(semid, 0, IPC_RMID));
	reap(c);
	FAILS(val(0), EINVAL);
	semid = -1;

	key_t key = 0x66780000 | (getpid() & 0xffff);
	FAILS(semget(key, 1, 0600), ENOENT);
	semid = semget(key, 2, IPC_CREAT | IPC_EXCL | 0600);
	CHECK(semid >= 0);
	FAILS(semget(key, 1, IPC_CREAT | IPC_EXCL | 0600), EEXIST);
	FAILS(semget(key, 3, 0), EINVAL);
	CHECK(semget(key, 0, 0) == semid);
	CHECK(!semctl(semid, 0, IPC_RMID));
	semid = -1;
}

int main(void) {
	alarm(30);
	atexit(cleanup);
	shm_tests();
	sem_tests();
	puts("sysvipc ok");
	return 0;
}

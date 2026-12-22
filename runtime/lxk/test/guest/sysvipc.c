// System V shared memory, semaphores and message queues across processes: keys and IPC_PRIVATE, IPC_STAT (attach counts through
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
#include <sys/msg.h>
#include <sys/sem.h>
#include <sys/shm.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define U 16384ul
#define CHECK(c) do { if (!(c)) { printf("sysvipc FAIL line %d errno %d\n", __LINE__, errno); exit(1); } } while (0)
#define FAILS(call, e) CHECK((long)(call) == -1 && errno == (e))

union semun { int val; struct semid_ds *buf; unsigned short *array; };

static int shmid = -1, semid = -1, msqid = -1;
static void cleanup(void) {
	if (shmid >= 0) shmctl(shmid, IPC_RMID, NULL);
	if (semid >= 0) semctl(semid, 0, IPC_RMID);
	if (msqid >= 0) msgctl(msqid, IPC_RMID, NULL);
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
	// a read-only attachment cannot be made writable, not in part and not in a child
	FAILS(mprotect(ro, U, PROT_READ | PROT_WRITE), EACCES);
	CHECK(!mprotect(ro + U, U, PROT_NONE));
	FAILS(mprotect(ro + U, U, PROT_WRITE), EACCES);
	CHECK(!mprotect(ro + U, U, PROT_READ));
	pid_t r = fork();
	CHECK(r >= 0);
	if (!r) {
		FAILS(mprotect(ro, U, PROT_WRITE), EACCES);
		FAILS(mprotect(ro + U, U, PROT_WRITE), EACCES);
		CHECK(!mprotect(p, U, PROT_READ) && !mprotect(p, U, PROT_READ | PROT_WRITE));
		_exit(0);
	}
	reap(r);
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

	// up to 500 operations in one call, all or nothing, blocking too
	static struct sembuf many[501];
	for (int i = 0; i < 501; i++) many[i] = (struct sembuf){(unsigned short)(i & 1 ? 2 : 1), 1, 0};
	CHECK(!semop(semid, many, 500) && val(1) == 250 && val(2) == 255);
	FAILS(semop(semid, many, 501), E2BIG);
	for (int i = 0; i < 500; i++) many[i].sem_op = -1;
	many[499] = (struct sembuf){1, -2, IPC_NOWAIT};
	FAILS(semop(semid, many, 500), EAGAIN);
	CHECK(val(1) == 250 && val(2) == 255);
	many[499].sem_flg = 0;
	fflush(stdout);
	pid_t big = fork();
	CHECK(big >= 0);
	if (!big) {
		alarm(10);
		struct timespec t = {5, 0};
		CHECK(!semtimedop(semid, many, 500, &t));
		_exit(0);
	}
	until_waiter(1, GETNCNT);
	CHECK(!op(1, 2, 0));  // 252 wanted, 250 there
	reap(big);
	CHECK(val(1) == 0 && val(2) == 6);
	CHECK(!op(2, -1, 0));
	CHECK(val(2) == 5 && !op(1, 0, IPC_NOWAIT));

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

struct msg { long type; char text[8192]; };
static struct msg m;

static void send_msg(long type, const char *text) {
	m.type = type;
	strcpy(m.text, text);
	CHECK(!msgsnd(msqid, &m, strlen(text), IPC_NOWAIT));
}
static void want(long type, int flags, long got, const char *text) {
	memset(&m, 0, sizeof m);
	CHECK(msgrcv(msqid, &m, sizeof m.text, type, flags | IPC_NOWAIT) == (ssize_t)strlen(text));
	CHECK(m.type == got && !memcmp(m.text, text, strlen(text)));
}
static unsigned long qnum(void) {
	struct msqid_ds ds;
	CHECK(!msgctl(msqid, IPC_STAT, &ds));
	return ds.msg_qnum;
}
// a child blocked in msgrcv or msgsnd: a moment to get there
static void blocked(pid_t c) {
	int st;
	usleep(150000);
	CHECK(waitpid(c, &st, WNOHANG) == 0);
}

static void msg_tests(void) {
	msqid = msgget(IPC_PRIVATE, IPC_CREAT | 0600);
	CHECK(msqid >= 0);
	struct msqid_ds ds;
	CHECK(!msgctl(msqid, IPC_STAT, &ds));
	CHECK(!ds.msg_qnum && ds.msg_qbytes == 16384 && !ds.msg_stime && ds.msg_ctime && (ds.msg_perm.mode & 0777) == 0600);
	FAILS(msgrcv(msqid, &m, sizeof m.text, 0, IPC_NOWAIT), ENOMSG);
	m.type = 0;
	FAILS(msgsnd(msqid, &m, 1, 0), EINVAL);
	m.type = 1;
	FAILS(msgsnd(msqid, &m, 8193, 0), EINVAL);
	FAILS(msgrcv(msqid, &m, (size_t)-1, 0, 0), EINVAL);
	FAILS(msgsnd(-1, &m, 1, 0), EINVAL);

	// selection by type
	send_msg(3, "three");
	send_msg(1, "one");
	send_msg(2, "two");
	send_msg(1, "uno");
	send_msg(5, "five");
	CHECK(!msgctl(msqid, IPC_STAT, &ds) && ds.msg_qnum == 5 && ds.msg_lspid == getpid() && ds.msg_stime);
	want(2, 0, 2, "two");
	want(3, MSG_EXCEPT, 1, "one");
	want(-4, 0, 1, "uno");     // the lowest type up to 4
	want(-4, 0, 3, "three");
	FAILS(msgrcv(msqid, &m, sizeof m.text, -4, IPC_NOWAIT), ENOMSG);
	FAILS(msgrcv(msqid, &m, 3, 0, IPC_NOWAIT), E2BIG);  // stays queued
	CHECK(qnum() == 1);
	memset(&m, 0, sizeof m);
	CHECK(msgrcv(msqid, &m, 3, 0, MSG_NOERROR | IPC_NOWAIT) == 3 && m.type == 5 && !strcmp(m.text, "fiv"));
	CHECK(qnum() == 0 && !msgctl(msqid, IPC_STAT, &ds) && ds.msg_lrpid == getpid() && ds.msg_rtime);
	m.type = 9;
	CHECK(!msgsnd(msqid, &m, 0, 0) && msgrcv(msqid, &m, 0, 9, 0) == 0);  // empty text

	// a receiver blocks until its type arrives
	fflush(stdout);
	pid_t c = fork();
	CHECK(c >= 0);
	if (!c) {
		alarm(10);
		CHECK(msgrcv(msqid, &m, sizeof m.text, 7, 0) == 5 && !memcmp(m.text, "seven", 5));
		_exit(0);
	}
	blocked(c);
	send_msg(8, "eight");
	blocked(c);
	send_msg(7, "seven");
	reap(c);
	want(0, 0, 8, "eight");

	// a sender blocks while the queue is full
	m.type = 1;
	memset(m.text, 'x', sizeof m.text);
	CHECK(!msgsnd(msqid, &m, 8192, 0) && !msgsnd(msqid, &m, 8192, 0));
	FAILS(msgsnd(msqid, &m, 1, IPC_NOWAIT), EAGAIN);
	c = fork();
	CHECK(c >= 0);
	if (!c) {
		alarm(10);
		m.type = 2;
		CHECK(!msgsnd(msqid, &m, 100, 0));
		_exit(0);
	}
	blocked(c);
	CHECK(msgrcv(msqid, &m, sizeof m.text, 1, 0) == 8192 && m.text[8191] == 'x');
	reap(c);
	CHECK(msgrcv(msqid, &m, sizeof m.text, 2, IPC_NOWAIT) == 100 && msgrcv(msqid, &m, sizeof m.text, 1, IPC_NOWAIT) == 8192);

	// a signal interrupts, even with SA_RESTART; a stop without a handler does not
	struct sigaction sa = {.sa_handler = on_usr1, .sa_flags = SA_RESTART};
	sigaction(SIGUSR1, &sa, NULL);
	c = fork();
	CHECK(c >= 0);
	if (!c) {
		alarm(10);
		FAILS(msgrcv(msqid, &m, sizeof m.text, 0, 0), EINTR);
		_exit(0);
	}
	blocked(c);
	CHECK(!kill(c, SIGUSR1));
	reap(c);
	c = fork();
	CHECK(c >= 0);
	if (!c) {
		alarm(10);
		CHECK(msgrcv(msqid, &m, sizeof m.text, 0, 0) == 4);
		_exit(0);
	}
	blocked(c);
	CHECK(!kill(c, SIGSTOP));
	usleep(100000);
	CHECK(!kill(c, SIGCONT));
	blocked(c);
	send_msg(1, "cont");
	reap(c);

	// limits: anyone may lower the queue's size, only root raise it
	ds.msg_qbytes = 10;
	CHECK(!msgctl(msqid, IPC_SET, &ds));
	FAILS(msgsnd(msqid, &m, 11, IPC_NOWAIT), EAGAIN);
	ds.msg_qbytes = 16385;
	if (geteuid()) FAILS(msgctl(msqid, IPC_SET, &ds), EPERM);
	ds.msg_qbytes = 16384;
	CHECK(!msgctl(msqid, IPC_SET, &ds));

	// removal wakes the blocked
	c = fork();
	CHECK(c >= 0);
	if (!c) {
		alarm(10);
		FAILS(msgrcv(msqid, &m, sizeof m.text, 0, 0), EIDRM);
		_exit(0);
	}
	blocked(c);
	CHECK(!msgctl(msqid, IPC_RMID, NULL));
	reap(c);
	FAILS(msgctl(msqid, IPC_STAT, &ds), EINVAL);
	msqid = -1;

	key_t key = 0x66770000 | (getpid() & 0xffff);
	FAILS(msgget(key, 0600), ENOENT);
	msqid = msgget(key, IPC_CREAT | IPC_EXCL | 0600);
	CHECK(msqid >= 0);
	FAILS(msgget(key, IPC_CREAT | IPC_EXCL | 0600), EEXIST);
	CHECK(msgget(key, 0) == msqid);
	CHECK(!msgctl(msqid, IPC_RMID, NULL));
	msqid = -1;
}

// /proc/sysvipc/<name> has a line whose second column is id
static int listed(const char *name, int id) {
	char path[64], line[512];
	snprintf(path, sizeof path, "/proc/sysvipc/%s", name);
	FILE *f = fopen(path, "r");
	CHECK(f && fgets(line, sizeof line, f) && strstr(line, "perms"));
	int found = 0, key, i;
	while (fgets(line, sizeof line, f)) found |= sscanf(line, "%d %d", &key, &i) == 2 && i == id;
	fclose(f);
	return found;
}

// ipcs: the *_INFO commands give the highest index, *_STAT on an index gives the id there
static void info_tests(void) {
	shmid = shmget(IPC_PRIVATE, U, IPC_CREAT | 0600);
	semid = semget(IPC_PRIVATE, 2, IPC_CREAT | 0600);
	msqid = msgget(IPC_PRIVATE, IPC_CREAT | 0600);
	CHECK(shmid >= 0 && semid >= 0 && msqid >= 0);
	send_msg(1, "abc");
	struct shm_info si;
	struct shminfo sl;
	struct shmid_ds shm;
	int max = shmctl(0, SHM_INFO, (struct shmid_ds *)&si), found = 0;
	CHECK(max >= 0 && si.used_ids >= 1 && si.shm_tot >= 1);
	CHECK(shmctl(0, IPC_INFO, (struct shmid_ds *)&sl) >= 0 && sl.shmmax >= U && sl.shmmin == 1);
	for (int i = 0; i <= max; i++)
		if (shmctl(i, SHM_STAT, &shm) == shmid) found = shm.shm_segsz == U;
	CHECK(found);

	struct seminfo se;
	struct semid_ds sem;
	union semun a = {.buf = (void *)&se};
	max = semctl(0, 0, SEM_INFO, a);
	CHECK(max >= 0 && se.semusz >= 1 && se.semaem >= 2 && se.semvmx == 32767);
	CHECK(semctl(0, 0, IPC_INFO, a) >= 0 && se.semopm >= 32 && se.semmsl >= 250);
	a.buf = &sem;
	found = 0;
	for (int i = 0; i <= max; i++)
		if (semctl(i, 0, SEM_STAT, a) == semid) found = sem.sem_nsems == 2;
	CHECK(found);

	struct msginfo mi;
	struct msqid_ds q;
	max = msgctl(0, MSG_INFO, (struct msqid_ds *)&mi);
	CHECK(max >= 0 && mi.msgpool >= 1 && mi.msgmap >= 1 && mi.msgtql >= 3);  // queues, messages, bytes
	CHECK(msgctl(0, IPC_INFO, (struct msqid_ds *)&mi) >= 0 && mi.msgmax == 8192 && mi.msgmnb == 16384);
	found = 0;
	for (int i = 0; i <= max; i++)
		if (msgctl(i, MSG_STAT, &q) == msqid) found = q.msg_qnum == 1;
	CHECK(found);

	CHECK(listed("shm", shmid) && listed("sem", semid) && listed("msg", msqid));
	CHECK(!shmctl(shmid, IPC_RMID, NULL) && !semctl(semid, 0, IPC_RMID) && !msgctl(msqid, IPC_RMID, NULL));
	CHECK(!listed("shm", shmid) && !listed("sem", semid) && !listed("msg", msqid));
	shmid = semid = msqid = -1;
}

int main(void) {
	alarm(60);
	atexit(cleanup);
	shm_tests();
	sem_tests();
	msg_tests();
	info_tests();
	puts("sysvipc ok");
	return 0;
}

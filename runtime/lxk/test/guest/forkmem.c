// fork memory semantics: a big sparse heap, touched pages and untouched ones, a private file mapping and a
// grandchild (fork from a fork child). Child sees the parent's data as of fork; writes after fork are not shared
// in either direction. Prints "forkmem ok".
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define SZ (256ul << 20)
#define STEP (1ul << 20)
static char *h, *fm;

static int fail(const char *w) { printf("forkmem FAIL %s\n", w); fflush(stdout); return 1; }

// every MiB: byte 0 = tag + MiB index, byte 1 untouched (0); fm: file bytes, page 0 written privately
// zero: also read untouched pages (makes them resident); first: h[0]'s tag if not `tag` (grandchild)
static int check(char tag, char ftag, int zero, char first) {
	for (size_t o = 0; o < SZ; o += STEP) {
		if (h[o] != (char)((o ? tag : first) + o / STEP)) return fail("heap data");
		if (h[o + 1] || (zero && h[o + STEP / 2])) return fail("heap zero");
	}
	if (fm[0] != ftag || fm[1] != 'i' || fm[16384] != 'F') return fail("private file mapping");
	return 0;
}
static void set(char tag, char ftag) {
	for (size_t o = 0; o < SZ; o += STEP) h[o] = (char)(tag + o / STEP);
	fm[0] = ftag;
}

static int child(int depth, int p) {  // returns exit code; p: pipe to say "written" to the parent
	if (depth) return check('a', 'B', 1, 'b');  // the child's own changes before forking it, the rest from 'a'
	if (check('a', 'X', 0, 'a')) return 1;
	h[0] = 'b';
	fm[0] = 'B';
	pid_t g = fork();
	if (g < 0) return fail("fork in child");
	if (g == 0) _exit(child(1, -1));
	int st;
	if (waitpid(g, &st, 0) != g || !WIFEXITED(st) || WEXITSTATUS(st)) return fail("grandchild");
	set('c', 'C');  // must not reach the parent (or this child's own parent)
	if (p >= 0 && write(p, "w", 1) != 1) return fail("pipe");
	return check('c', 'C', 1, 'c');
}

int main(void) {
	h = mmap(NULL, SZ, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	char path[] = "/tmp/forkmem.XXXXXX";
	int fd = mkstemp(path);
	if (h == MAP_FAILED || fd < 0) return fail("setup");
	unlink(path);
	char buf[32768];
	memset(buf, 'F', sizeof buf);
	memcpy(buf, "fi", 2);
	if (write(fd, buf, sizeof buf) != sizeof buf) return fail("file");
	fm = mmap(NULL, sizeof buf, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
	if (fm == MAP_FAILED) return fail("file mmap");
	set('a', 'X');
	int p[2], q[2];
	if (pipe(p) || pipe(q)) return fail("pipe");
	pid_t c = fork();
	if (c < 0) return fail("fork");
	if (c == 0) {
		char x;
		if (read(q[0], &x, 1) != 1) _exit(fail("pipe"));  // parent has written its post-fork data
		_exit(child(0, p[1]));
	}
	set('p', 'P');  // after fork, before the child looks: must not reach the child
	if (write(q[1], "g", 1) != 1) return fail("pipe");
	char x;
	if (read(p[0], &x, 1) != 1) return fail("child did not run");
	int st;
	if (waitpid(c, &st, 0) != c || !WIFEXITED(st) || WEXITSTATUS(st)) return fail("child");
	if (check('p', 'P', 1, 'p')) return 1;
	puts("forkmem ok");
	return 0;
}

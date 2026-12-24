// What ways to hand a fork child its parent's memory cost on Darwin (process.c). cc -O2 -o fc forkcost.c && ./fc
// file: written, then mapped copy-on-write; entry: a copy-on-write memory entry, sent as a Mach message.
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;
static double us(void) { return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000; }
#define T(name, ...) do { double t0_ = us(); __VA_ARGS__; printf("%-46s %10.1f us\n", name, us() - t0_); fflush(stdout); } while (0)
#define PG 16384ul

static int tmpf(void) {
	char p[] = "/tmp/fcXXXXXX";
	int fd = mkstemp(p);
	unlink(p);
	return fd;
}
static void touch(char *p, size_t n, int w) { for (size_t i = 0; i < n; i += PG) if (w) p[i + 8]++; else (void)*(volatile char *)(p + i); }

struct msg { mach_msg_header_t h; mach_msg_body_t b; mach_msg_port_descriptor_t d[2]; uint64_t size; mach_msg_trailer_t t; };
static kern_return_t send_port(mach_port_t to, mach_port_t what, int disp, uint64_t size) {
	struct msg m = {.h = {.msgh_bits = MACH_MSGH_BITS_SET(MACH_MSG_TYPE_COPY_SEND, 0, 0, MACH_MSGH_BITS_COMPLEX), .msgh_size = offsetof(struct msg, t), .msgh_remote_port = to},
	                .b = {1}, .size = size};
	m.d[0] = (mach_msg_port_descriptor_t){.name = what, .disposition = disp, .type = MACH_MSG_PORT_DESCRIPTOR};
	return mach_msg(&m.h, MACH_SEND_MSG | MACH_SEND_TIMEOUT, m.h.msgh_size, 0, 0, 1000, 0);
}
static mach_port_t recv_port(mach_port_t at, uint64_t *size) {
	struct msg m;
	kern_return_t e = mach_msg(&m.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof m, at, 5000, 0);
	if (e) { printf("receive: %s\n", mach_error_string(e)); return 0; }
	*size = m.size;
	return m.d[0].name;
}

static int child(void) {
	mach_port_array_t a;
	mach_msg_type_number_t n = 0;
	kern_return_t e = mach_ports_lookup(mach_task_self(), &a, &n);
	if (e || !n || !a[0]) { printf("child: no registered port (%s, %u)\n", mach_error_string(e), n); return 1; }
	mach_port_t me;
	mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &me);
	if ((e = send_port(a[0], me, MACH_MSG_TYPE_MAKE_SEND, 0))) { printf("child: send: %s\n", mach_error_string(e)); return 1; }
	uint64_t size;
	mach_port_t ent = recv_port(me, &size);
	if (!ent) return 1;
	mach_vm_address_t at = 0x9000000000;
	T("child: map the entry at a fixed address", e = mach_vm_map(mach_task_self(), &at, size, 0, VM_FLAGS_FIXED, ent, 0, FALSE, VM_PROT_READ | VM_PROT_WRITE, VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_NONE));
	if (e) { printf("child: map: %s\n", mach_error_string(e)); return 1; }
	printf("child sees %d\n", *(int *)at);
	T("child: read every page", touch((char *)at, size, 0));
	T("child: write every page", touch((char *)at, size, 1));
	*(int *)at = 99;
	e = mprotect((void *)at, PG, PROT_NONE) || mprotect((void *)at, PG, PROT_READ | PROT_WRITE);
	printf("child: mprotect %s, mmap over it %s\n", e ? strerror(errno) : "ok", mmap((void *)at, PG, PROT_READ, MAP_FIXED | MAP_PRIVATE | MAP_ANON, -1, 0) == MAP_FAILED ? strerror(errno) : "ok");
	return 0;
}

static void entry(size_t n, const char *self) {
	char *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
	touch(p, n, 1);
	*(int *)p = 42;
	memory_object_size_t size = n;
	mach_port_t ent = 0;
	kern_return_t e;
	T("entry: make (copy)", e = mach_make_memory_entry_64(mach_task_self(), &size, (mach_vm_address_t)p, MAP_MEM_VM_COPY | VM_PROT_READ | VM_PROT_WRITE, &ent, 0));
	if (e) { printf("entry: %s\n", mach_error_string(e)); munmap(p, n); return; }
	*(int *)p = 7;  // must not be seen through the entry
	mach_vm_address_t at = 0;
	T("entry: map in this process", e = mach_vm_map(mach_task_self(), &at, size, 0, VM_FLAGS_ANYWHERE, ent, 0, FALSE, VM_PROT_READ | VM_PROT_WRITE, VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_NONE));
	if (e) printf("entry: map: %s\n", mach_error_string(e));
	else {
		printf("the copy has %d, the original %d\n", *(int *)at, *(int *)p);
		T("entry: read every page of the copy", touch((char *)at, n, 0));
		T("entry: write every page of the original", touch(p, n, 1));
		T("entry: write every page of the copy", touch((char *)at, n, 1));
		munmap((void *)at, n);
	}
	mach_port_t hub;
	mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &hub);
	mach_port_insert_right(mach_task_self(), hub, hub, MACH_MSG_TYPE_MAKE_SEND);
	if ((e = mach_ports_register(mach_task_self(), &hub, 1))) printf("register: %s\n", mach_error_string(e));
	posix_spawnattr_t a;
	posix_spawnattr_init(&a);
	posix_spawnattr_setflags(&a, POSIX_SPAWN_CLOEXEC_DEFAULT);
	posix_spawn_file_actions_t fa;
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_adddup2(&fa, 1, 1);
	pid_t pid;
	char *argv[] = {(char *)self, "--child", NULL};
	if (posix_spawn(&pid, self, &fa, &a, argv, environ)) { perror("spawn"); return; }
	uint64_t z;
	mach_port_t to = recv_port(hub, &z);
	if (to) {
		T("entry: send", e = send_port(to, ent, MACH_MSG_TYPE_COPY_SEND, n));
		if (e) printf("entry: send: %s\n", mach_error_string(e));
	}
	int st;
	waitpid(pid, &st, 0);
	T("entry: drop", mach_port_deallocate(mach_task_self(), ent));
	munmap(p, n);
}

static void file(size_t n) {
	char *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
	touch(p, n, 1);
	int fd = tmpf();
	T("file: write, new", if (pwrite(fd, p, n, 0) != (ssize_t)n) perror("pwrite"));
	T("file: write again", pwrite(fd, p, n, 0));
	char *q;
	T("file: map copy-on-write", q = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0));
	T("file: read every page", touch(q, n, 0));
	T("file: write every page", touch(q, n, 1));
	T("file: write it while it is mapped", pwrite(fd, p, n, 0));
	T("file: unmap", munmap(q, n));
	T("file: write again", pwrite(fd, p, n, 0));
	T("file: truncate", ftruncate(fd, 0));
	T("file: write, truncated", pwrite(fd, p, n, 0));
	T("file: close", close(fd));
	fd = tmpf();
	ftruncate(fd, (off_t)n);
	T("file: map shared", q = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
	T("file: memcpy to the mapping", memcpy(q, p, n));
	munmap(q, n), close(fd);
	munmap(p, n);
	pid_t k;
	p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
	touch(p, n, 1);
	T("native fork, exit, wait", if (!(k = fork())) _exit(0); waitpid(k, NULL, 0));
	T("write every page after it", touch(p, n, 1));
	munmap(p, n);
}

int main(int argc, char **argv) {
	if (argc > 1) return child();
	for (size_t mb = 1; mb <= 512; mb *= 8) {
		printf("-- %zu MiB\n", mb);
		file(mb << 20);
		entry(mb << 20, argv[0]);
	}
	return 0;
}

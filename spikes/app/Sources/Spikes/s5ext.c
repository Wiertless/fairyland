// S5 extension side, C part: shared memory + fd passing back to the host, memory probe in instance 0.
#include "run.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <stdlib.h>
#include <unistd.h>
#ifdef __APPLE__
#include <os/proc.h>
#else
static size_t os_proc_available_memory(void) { return 0; }
#endif

void spike_s5_ext(int idx, const char *docs) {
	char path[1024], line[300];
	snprintf(path, sizeof path, "%s/s5.shm", docs);
	int fd = open(path, O_RDWR);
	uint32_t *shm = fd < 0 ? MAP_FAILED : mmap(NULL, 0x4000, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (fd >= 0) close(fd);
	if (shm == MAP_FAILED) {
		snprintf(line, sizeof line, "[ext %d] shm open/mmap failed: %s", idx, strerror(errno));
	} else {
		snprintf(line, sizeof line, "[ext %d] shm magic=0x%08x (%s)", idx, shm[0], shm[0] == 0x5a5a0005 ? "ok" : "WRONG");
		if (idx >= 0 && idx < 16) shm[1 + idx] = 0x5e000000u + (uint32_t)idx;
	}
	spike_note(line);

	struct sockaddr_un sa = {.sun_family = AF_UNIX};
	snprintf(sa.sun_path, sizeof sa.sun_path, "%s/s5.sock", docs);
	int s = socket(AF_UNIX, SOCK_STREAM, 0);
	if (connect(s, (struct sockaddr *)&sa, sizeof sa) != 0) {
		snprintf(line, sizeof line, "[ext %d] AF_UNIX connect failed: %s", idx, strerror(errno));
	} else {
		char dummy; struct iovec iov = {&dummy, 1};
		union { struct cmsghdr h; char buf[CMSG_SPACE(sizeof(int))]; } u;
		struct msghdr m = {0};
		m.msg_iov = &iov; m.msg_iovlen = 1; m.msg_control = u.buf; m.msg_controllen = sizeof u.buf;
		int got = -1;
		if (recvmsg(s, &m, 0) == 1) {
			struct cmsghdr *cm = CMSG_FIRSTHDR(&m);
			if (cm && cm->cmsg_type == SCM_RIGHTS) memcpy(&got, CMSG_DATA(cm), sizeof got);
		}
		if (got >= 0) {
			char msg[64]; int n = snprintf(msg, sizeof msg, "hello from ext %d\n", idx);
			ssize_t w = write(got, msg, n);
			snprintf(line, sizeof line, "[ext %d] received fd %d via SCM_RIGHTS, wrote %zd bytes", idx, got, w);
			close(got);
		} else {
			snprintf(line, sizeof line, "[ext %d] recvmsg: no fd (%s)", idx, strerror(errno));
		}
	}
	close(s);
	spike_note(line);
	if (idx == 0) spike_mem_probe("[ext 0] S5 memory");
	if (idx >= 1 && idx <= 4) {  // run 12: 11 x 512 MiB incompressible across extensions -> system memory pressure, later launches stalled
		// Aggregate budget probe, scaled down: 4 x 512 MiB held until the request ends.
		size_t sz = (size_t)512 << 20;
		char *p = malloc(sz);
		if (p) arc4random_buf(p, sz);  // incompressible: memset pages were compressed away (run 11)
		snprintf(line, sizeof line, "[ext %d] holding 512 MiB: %s, available now %zu MiB", idx, p ? "ok" : "malloc failed",
		         os_proc_available_memory() >> 20);
		spike_note(line);
	}
}

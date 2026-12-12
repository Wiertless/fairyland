// Terminal for guests. iOS denies openpty (sandbox, EPERM), so lxk has its own line discipline:
//   UI keystrokes -> lxk_tty_input (ISIG, canonical editing, echo) -> write(ui_fd) -> guest reads its tty fd
//   guest writes its tty fd -> UI reads ui_fd -> lxk_tty_output (OPOST/ONLCR) -> terminal emulator
// Both ends of one socketpair. Echo is written into the guest end, so it reaches the UI in order with the guest's
// own output. Termios/winsize/pgrp ioctls are answered here; which guest fds are the tty is tracked in fs.c.
#include "lxk.h"
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

// Linux termios (kernel struct for TCGETS, 36 bytes) and flag values.
struct ltermios { uint32_t iflag, oflag, cflag, lflag; uint8_t line, cc[19]; };
enum { VINTR = 0, VQUIT = 1, VERASE = 2, VKILL = 3, VEOF = 4, VTIME = 5, VMIN = 6, VSTART = 8, VSTOP = 9, VSUSP = 10,
       VEOL = 11, VREPRINT = 12, VWERASE = 14, VLNEXT = 15 };
#define ISTRIP 0x20
#define INLCR 0x40
#define IGNCR 0x80
#define ICRNL 0x100
#define OPOST 0x1
#define ONLCR 0x4
#define ISIG 0x1
#define ICANON 0x2
#define ECHO 0x8
#define ECHOE 0x10
#define ECHOK 0x20
#define ECHONL 0x40
#define NOFLSH 0x80
#define ECHOCTL 0x200

static struct {
	int guest_fd, ui_fd;
	pthread_mutex_t lock;
	struct ltermios t;
	uint16_t rows, cols;
	char line[4096];
	size_t n;
	_Atomic int eof_pending;
	struct lx_thread *_Atomic reader;  // guest thread blocked in read() on the tty, for ^D
	int pgrp, sid;                     // foreground process group, session (kernel server side)
} tty = {.guest_fd = -1, .ui_fd = -1, .lock = PTHREAD_MUTEX_INITIALIZER, .rows = 24, .cols = 80};

static void defaults(void) {
	memset(&tty.t, 0, sizeof tty.t);
	tty.t.iflag = ICRNL | 0x400 /* IXON */ | 0x4000 /* IUTF8 */;
	tty.t.oflag = OPOST | ONLCR;
	tty.t.cflag = 0xbf;  // B38400 | CS8 | CREAD
	tty.t.lflag = ISIG | ICANON | ECHO | ECHOE | ECHOK | ECHOCTL | 0x800 /* ECHOKE */ | 0x8000 /* IEXTEN */;
	const uint8_t cc[] = {[VINTR] = 3, [VQUIT] = 0x1c, [VERASE] = 0x7f, [VKILL] = 0x15, [VEOF] = 4, [VTIME] = 0,
	                      [VMIN] = 1, [VSTART] = 0x11, [VSTOP] = 0x13, [VSUSP] = 0x1a, [VREPRINT] = 0x12,
	                      [VWERASE] = 0x17, [VLNEXT] = 0x16};
	memcpy(tty.t.cc, cc, sizeof cc);
}

int lxk_tty_create(int *guest_fd) {
	int sv[2];
	if (tty.ui_fd >= 0) { *guest_fd = tty.guest_fd; return tty.ui_fd; }
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) return -1;
	defaults();
	tty.guest_fd = sv[0];
	tty.ui_fd = sv[1];
	*guest_fd = sv[0];
	return sv[1];
}

static void echo(const char *s, size_t n) {
	if (n) (void)!write(tty.guest_fd, s, n);
}

static void echo_char(uint8_t c) {
	if (!(tty.t.lflag & ECHO)) return;
	if ((tty.t.lflag & ECHOCTL) && c < 32 && c != '\n' && c != '\t') {
		char b[2] = {'^', (char)(c + 64)};
		echo(b, 2);
	} else if ((tty.t.lflag & ECHOCTL) && c == 0x7f) echo("^?", 2);
	else echo((const char *)&c, 1);
}

static void push(const char *s, size_t n) {
	if (n) (void)!write(tty.ui_fd, s, n);
}

static void erase_one(void) {
	if (!tty.n) return;
	do tty.n--; while (tty.n && (tty.line[tty.n] & 0xc0) == 0x80);  // whole UTF-8 sequence
	if ((tty.t.lflag & ECHO) && (tty.t.lflag & ECHOE)) echo("\b \b", 3);
}

void lxk_tty_input(const char *buf, size_t len) {
	pthread_mutex_lock(&tty.lock);
	for (size_t i = 0; i < len; i++) {
		uint8_t c = (uint8_t)buf[i];
		const uint32_t ifl = tty.t.iflag, lfl = tty.t.lflag;
		const uint8_t *cc = tty.t.cc;
		if (ifl & ISTRIP) c &= 0x7f;
		if (c == '\r') { if (ifl & IGNCR) continue; if (ifl & ICRNL) c = '\n'; }
		else if (c == '\n' && (ifl & INLCR)) c = '\r';
		if (lfl & ISIG) {
			int sig = c == cc[VINTR] ? 2 : c == cc[VQUIT] ? 3 : c == cc[VSUSP] ? 20 : 0;
			if (sig && c) {
				if (!(lfl & NOFLSH)) tty.n = 0;
				echo_char(c);
				pthread_mutex_unlock(&tty.lock);
				lk_tty_signal(tty.pgrp, sig);  // the foreground group, in whichever processes it runs
				pthread_mutex_lock(&tty.lock);
				continue;
			}
		}
		if (!(lfl & ICANON)) {
			push((const char *)&c, 1);
			echo_char(c);
			continue;
		}
		if (c == cc[VERASE] || c == 8) { erase_one(); continue; }
		if (c == cc[VWERASE]) {
			while (tty.n && tty.line[tty.n - 1] == ' ') erase_one();
			while (tty.n && tty.line[tty.n - 1] != ' ') erase_one();
			continue;
		}
		if (c == cc[VKILL]) { while (tty.n) erase_one(); continue; }
		if (c == cc[VEOF]) {
			if (tty.n) { push(tty.line, tty.n); tty.n = 0; }
			else lk_tty_eof(tty.pgrp);  // read() in the foreground group returns 0 once
			continue;
		}
		if (tty.n < sizeof tty.line - 1) tty.line[tty.n++] = (char)c;
		if (c == '\n' || c == cc[VEOL]) {
			if ((lfl & ECHO) || (lfl & ECHONL)) echo("\n", 1);
			push(tty.line, tty.n);
			tty.n = 0;
		} else echo_char(c);
	}
	pthread_mutex_unlock(&tty.lock);
}

size_t lxk_tty_output(const char *in, size_t n, char *out, size_t cap) {
	int onlcr = (tty.t.oflag & (OPOST | ONLCR)) == (OPOST | ONLCR);
	size_t o = 0;
	for (size_t i = 0; i < n && o + 2 <= cap; i++) {
		if (onlcr && in[i] == '\n') out[o++] = '\r';
		out[o++] = in[i];
	}
	return o;
}

void lxk_tty_resize(int rows, int cols) {
	tty.rows = (uint16_t)rows;
	tty.cols = (uint16_t)cols;
	if (tty.pgrp > 0) lk_tty_signal(tty.pgrp, 28);  // SIGWINCH
}

void lx_tty_set_pgrp(int pid) { tty.pgrp = tty.sid = pid; }

// ^D on an empty line (via the kernel server, in the reading process): its read() returns 0 once.
void lx_tty_eof_local(void) {
	atomic_store(&tty.eof_pending, 1);
	struct lx_thread *r = atomic_load(&tty.reader);
	if (r) lx_kick_thread(r);
}

// read() on a tty fd: ^D on an empty line ends one read with 0.
long lx_tty_read(int fd, void *buf, size_t n) {
	if (atomic_exchange(&tty.eof_pending, 0)) return 0;
	atomic_store(&tty.reader, lx_self());
	ssize_t k = read(fd, buf, n);
	int e = errno;
	atomic_store(&tty.reader, NULL);
	if (k < 0 && e == EINTR && atomic_exchange(&tty.eof_pending, 0)) return 0;
	return k < 0 ? lx_err(e) : k;
}

long lx_tty_readv(int fd, const struct iovec *iov, int cnt) {
	if (atomic_exchange(&tty.eof_pending, 0)) return 0;
	atomic_store(&tty.reader, lx_self());
	ssize_t k = readv(fd, iov, cnt);
	int e = errno;
	atomic_store(&tty.reader, NULL);
	if (k < 0 && e == EINTR && atomic_exchange(&tty.eof_pending, 0)) return 0;
	return k < 0 ? lx_err(e) : k;
}

// tty ioctls: FIONREAD is about this process's socket; the rest is the kernel server's tty state.
long lx_tty_ioctl(int fd, unsigned long req, void *arg) {
	switch (req) {
	case 0x541b: { int v = 0; ioctl(fd, FIONREAD, &v); *(int32_t *)arg = v; return 0; }  // FIONREAD
	case 0x5401: case 0x5402: case 0x5403: case 0x5404: return lk_tty(req, arg, sizeof(struct ltermios));
	case 0x5413: case 0x5414: return lk_tty(req, arg, 8);
	case 0x540f: case 0x5410: case 0x5429: return lk_tty(req, arg, 4);
	case 0x540b: case 0x5409: case 0x540a: case 0x540e: case 0x5422: { int32_t v = 0; return lk_tty(req, &v, 0); }
	}
	return -25;  // ENOTTY
}

long lx_tty_ioctl_local(unsigned long req, void *arg) {
	switch (req) {
	case 0x5401: memcpy(arg, &tty.t, sizeof tty.t); return 0;  // TCGETS
	case 0x5402: case 0x5403: case 0x5404:                       // TCSETS, TCSETSW, TCSETSF
		pthread_mutex_lock(&tty.lock);
		memcpy(&tty.t, arg, sizeof tty.t);
		if (req == 0x5404) tty.n = 0;
		pthread_mutex_unlock(&tty.lock);
		return 0;
	case 0x5413: {  // TIOCGWINSZ
		uint16_t w[4] = {tty.rows, tty.cols, 0, 0};
		memcpy(arg, w, sizeof w);
		return 0;
	}
	case 0x5414: {  // TIOCSWINSZ
		uint16_t w[4];
		memcpy(w, arg, sizeof w);
		tty.rows = w[0]; tty.cols = w[1];
		if (tty.pgrp > 0) lk_tty_signal(tty.pgrp, 28);
		return 0;
	}
	case 0x540f: *(int32_t *)arg = tty.pgrp; return 0;  // TIOCGPGRP
	case 0x5429: *(int32_t *)arg = tty.sid; return 0;   // TIOCGSID
	case 0x5410: tty.pgrp = *(int32_t *)arg; return 0;  // TIOCSPGRP (shortcut: no SIGTTOU / same-session check)
	case 0x540e: case 0x5422: return 0;                // TIOCSCTTY, TIOCNOTTY
	case 0x540b: pthread_mutex_lock(&tty.lock); tty.n = 0; pthread_mutex_unlock(&tty.lock); return 0;  // TCFLSH
	case 0x5409: case 0x540a: return 0;                // TCSBRK, TCXONC
	}
	return -25;
}

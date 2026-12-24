// Terminal for guests. iOS denies openpty (sandbox, EPERM), so lxk has its own line discipline:
//   UI keystrokes -> lxk_tty_input (ISIG, canonical editing, echo) -> write(ui_fd) -> guest reads its tty fd
//   guest writes its tty fd -> UI reads ui_fd -> lxk_tty_output (OPOST/ONLCR) -> terminal emulator
// Both ends of one socketpair. Echo is written into the guest end, so it reaches the UI in order with the guest's
// own output. Termios/winsize/pgrp ioctls are answered here; which guest fds are the tty is tracked in fs.c.
#include "lxk.h"
#include <ctype.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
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
#define IXON 0x400
#define IXANY 0x800
#define IEXTEN 0x8000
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
#define TOSTOP 0x100

#define NTTY 32  // 0: the console (the app's terminal view), 1..: ptys (/dev/pts/<id - 1>)

// Server side (the kernel server owns every tty's state; others reach it with lk_tty requests).
struct tty {
	int used, guest_fd, ui_fd;  // ui_fd: console: the UI's end; pty: the server's end, pumped to/from master
	int master;                 // pty: the server's end of the master socketpair (-1: console)
	struct ltermios t;
	uint16_t rows, cols;
	char line[4096];
	size_t n;
	int pgrp, sid;  // foreground process group, session
	uint8_t opened, hup;  // pty: a slave has been given out; the last one is closed
	uint8_t stopped, tco, lnext;  // output held by ^S, by tcflow; the next character is taken as it is (^V)
	char *iq;             // input the slave's socket had no room for
	size_t iqn, iqcap;
	char eq[512];         // pty: echo that found the output queue full
	size_t eqn;
};
static struct tty ttys[NTTY] = {{.guest_fd = -1, .ui_fd = -1, .master = -1, .rows = 24, .cols = 80}};
static pthread_mutex_t tlock = PTHREAD_MUTEX_INITIALIZER;  // all ttys' line state
#define con (&ttys[0])

// TIOCPKT: this process's reads of the pty master lead with a status byte.
// shortcut: only the process that set it (not its fork children), and only TIOCPKT_DATA, no flush/stop notices
static _Atomic char packet[NTTY];

#define LX_PTY_TAG 9000000  // lx_tty_kind
static void tag(int fd, int id, int master) {
	// a send timeout of months, which no write gets to: it goes wherever the socket goes
	struct timeval tv = {.tv_sec = LX_PTY_TAG + 2 * id + master};
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
}

static int okid(int id) { return id >= 0 && id < NTTY; }

static void defaults(struct tty *T) {
	memset(&T->t, 0, sizeof T->t);
	T->t.iflag = ICRNL | 0x400 /* IXON */ | 0x4000 /* IUTF8 */;
	T->t.oflag = OPOST | ONLCR;
	T->t.cflag = 0xbf;  // B38400 | CS8 | CREAD
	T->t.lflag = ISIG | ICANON | ECHO | ECHOE | ECHOK | ECHOCTL | 0x800 /* ECHOKE */ | 0x8000 /* IEXTEN */;
	const uint8_t cc[] = {[VINTR] = 3, [VQUIT] = 0x1c, [VERASE] = 0x7f, [VKILL] = 0x15, [VEOF] = 4, [VTIME] = 0,
	                      [VMIN] = 1, [VSTART] = 0x11, [VSTOP] = 0x13, [VSUSP] = 0x1a, [VREPRINT] = 0x12,
	                      [VWERASE] = 0x17, [VLNEXT] = 0x16};
	memcpy(T->t.cc, cc, sizeof cc);
	T->rows = 24; T->cols = 80;
	T->n = 0;
	T->stopped = T->tco = T->lnext = 0;
}

int lxk_tty_create(int *guest_fd) {
	int sv[2];
	if (con->ui_fd >= 0) { *guest_fd = con->guest_fd; return con->ui_fd; }
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) return -1;
	defaults(con);
	con->used = 1;
	con->guest_fd = sv[0];
	tag(sv[0], 0, 0);
	con->ui_fd = sv[1];
	*guest_fd = sv[0];
	return sv[1];
}

// Echo goes through the slave's end, to keep its place in the slave's output. It must not wait for room there: the
// caller is the thread that makes the room (^C while a program floods the terminal).
static void echo(struct tty *T, const char *s, size_t n) {
	if (!n || T->hup) return;
	ssize_t k = T->eqn ? 0 : send(T->guest_fd, s, n, LX_SEND_NOW);
	if (T == con || k == (ssize_t)n) return;
	if (k < 0) k = 0;
	n -= (size_t)k;
	if (n > sizeof T->eq - T->eqn) n = sizeof T->eq - T->eqn;  // the rest is lost, as on Linux
	memcpy(T->eq + T->eqn, s + k, n);
	T->eqn += n;
}

static void echo_char(struct tty *T, uint8_t c) {
	if (!(T->t.lflag & ECHO)) return;
	if ((T->t.lflag & ECHOCTL) && c < 32 && c != '\n' && c != '\t') {
		char b[2] = {'^', (char)(c + 64)};
		echo(T, b, 2);
	} else if ((T->t.lflag & ECHOCTL) && c == 0x7f) echo(T, "^?", 2);
	else echo(T, (const char *)&c, 1);
}

#define IQ_STOP 4096  // with that much input waiting the pump reads no more from the master: its writer waits, as on Linux

static void input_flush(struct tty *T) {  // what waits, as far as there is room now. Caller holds tlock
	ssize_t k = T->iqn ? send(T->ui_fd, T->iq, T->iqn, LX_SEND_NOW) : 0;
	if (k > 0) T->iqn -= (size_t)k, memmove(T->iq, T->iq + k, T->iqn);
}
static void con_flush(void) {  // the console has no pump
	pthread_mutex_lock(&tlock);
	input_flush(con);
	int more = con->iqn != 0;
	pthread_mutex_unlock(&tlock);
	if (more) dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 20000000), dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ con_flush(); });
}
static void push(struct tty *T, const char *s, size_t n) {  // input for the slave; never waits. Caller holds tlock
	if (!n || T->hup) return;
	ssize_t k = T->iqn ? 0 : send(T->ui_fd, s, n, LX_SEND_NOW);
	if (k == (ssize_t)n) return;
	if (k > 0) s += k, n -= (size_t)k;
	if (T->iqn + n > T->iqcap) {
		size_t cap = T->iqn + n + 8192;
		char *q = cap > 4 << 20 ? NULL : realloc(T->iq, cap);  // that much only from a paste into the console: it is cut
		if (!q) return;
		T->iq = q, T->iqcap = cap;
	}
	int first = !T->iqn;
	memcpy(T->iq + T->iqn, s, n);
	T->iqn += n;
	if (T == con && first) dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 20000000), dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ con_flush(); });
}
static void input_drop(struct tty *T) {  // TCIFLUSH: all that has not been read. Caller holds tlock
	char b[4096];
	T->n = T->iqn = 0;
	while (T->guest_fd >= 0 && recv(T->guest_fd, b, sizeof b, MSG_DONTWAIT) > 0) {}
}

static void erase_one(struct tty *T) {
	if (!T->n) return;
	do T->n--; while (T->n && (T->line[T->n] & 0xc0) == 0x80);  // whole UTF-8 sequence
	uint8_t c = (uint8_t)T->line[T->n];
	int two = T->t.lflag & ECHOCTL && (c < 32 || c == 0x7f) && c != '\t';  // shown as ^X. shortcut: a tab counts as one column
	if ((T->t.lflag & ECHO) && (T->t.lflag & ECHOE)) echo(T, "\b \b\b \b", two ? 6 : 3);
}
static void erase_word(struct tty *T) {  // back over what is no letter, then over letters, digits and _
	for (int seen = 0; T->n;) {
		size_t at = T->n;
		do at--; while (at && (T->line[at] & 0xc0) == 0x80);
		uint8_t c = (uint8_t)T->line[at];
		int al = c == '_' || (c < 0x80 && isalnum(c));
		if (seen && !al) return;
		seen |= al;
		erase_one(T);
	}
}

static void tty_input(struct tty *T, const char *buf, size_t len) {
	pthread_mutex_lock(&tlock);
	size_t raw = 0;  // non-canonical bytes gathered for one write
	char rb[4096];
	for (size_t i = 0; i < len; i++) {
		uint8_t c = (uint8_t)buf[i];
		const uint32_t ifl = T->t.iflag, lfl = T->t.lflag;
		const uint8_t *cc = T->t.cc;
		if (ifl & ISTRIP) c &= 0x7f;
		if (!c && lfl & ICANON) { T->lnext = 0; continue; }  // shortcut: a NUL stands for ^D in what the slave reads
		if (T->lnext && lfl & ICANON) {
			T->lnext = 0;
			if (T->n < sizeof T->line - 1) T->line[T->n++] = (char)c;
			echo_char(T, c);
			continue;
		}
		if (ifl & IXON && c && (c == cc[VSTART] || c == cc[VSTOP])) { T->stopped = c != cc[VSTART]; continue; }
		if (c == '\r') { if (ifl & IGNCR) continue; if (ifl & ICRNL) c = '\n'; }
		else if (c == '\n' && (ifl & INLCR)) c = '\r';
		if (lfl & ISIG) {
			int sig = c == cc[VINTR] ? 2 : c == cc[VQUIT] ? 3 : c == cc[VSUSP] ? 20 : 0;
			if (sig && c) {
				push(T, rb, raw); raw = 0;
				if (!(lfl & NOFLSH)) T->n = 0;
				if (ifl & IXON) T->stopped = 0;
				echo_char(T, c);
				int pg = T->pgrp;
				pthread_mutex_unlock(&tlock);
				if (pg > 0) lk_tty_signal(pg, sig);  // the foreground group, in whichever processes it runs
				pthread_mutex_lock(&tlock);
				continue;
			}
		}
		if (ifl & IXON && ifl & IXANY) T->stopped = 0;
		if (!(lfl & ICANON)) {
			if (lfl & ECHO) { push(T, rb, raw); raw = 0; push(T, (const char *)&c, 1); echo_char(T, c); continue; }
			rb[raw++] = (char)c;  // no echo: one write for the whole run (an ssh session pastes, editors redraw)
			if (raw == sizeof rb) { push(T, rb, raw); raw = 0; }
			continue;
		}
		if (c == cc[VERASE] || c == 8) { erase_one(T); continue; }
		if (c && lfl & IEXTEN) {
			if (c == cc[VWERASE]) { erase_word(T); continue; }
			if (c == cc[VLNEXT]) {
				T->lnext = 1;
				if (lfl & ECHO && lfl & ECHOCTL) echo(T, "^\b", 2);
				continue;
			}
			if (c == cc[VREPRINT] && lfl & ECHO) {
				echo_char(T, c);
				echo(T, "\n", 1);
				for (size_t k = 0; k < T->n; k++) echo_char(T, (uint8_t)T->line[k]);
				continue;
			}
		}
		if (c == cc[VKILL]) { while (T->n) erase_one(T); continue; }
		if (c == cc[VEOF]) {  // the line so far, or the end: a NUL, as Linux keeps it, for whoever reads next (tty_get)
			push(T, T->n ? T->line : "", T->n ? T->n : 1);
			T->n = 0;
			continue;
		}
		if (T->n < sizeof T->line - 1) T->line[T->n++] = (char)c;
		if (c == '\n' || c == cc[VEOL]) {
			if ((lfl & ECHO) || (lfl & ECHONL)) echo(T, "\n", 1);
			push(T, T->line, T->n);
			T->n = 0;
		} else echo_char(T, c);
	}
	push(T, rb, raw);
	pthread_mutex_unlock(&tlock);
}

void lxk_tty_input(const char *buf, size_t len) { tty_input(con, buf, len); }

static size_t tty_output(struct tty *T, const char *in, size_t n, char *out, size_t cap) {
	int onlcr = (T->t.oflag & (OPOST | ONLCR)) == (OPOST | ONLCR);
	size_t o = 0;
	for (size_t i = 0; i < n && o + 2 <= cap; i++) {
		if (onlcr && in[i] == '\n') out[o++] = '\r';
		out[o++] = in[i];
	}
	return o;
}

size_t lxk_tty_output(const char *in, size_t n, char *out, size_t cap) { return tty_output(con, in, n, out, cap); }

void lxk_tty_resize(int rows, int cols) {
	con->rows = (uint16_t)rows;
	con->cols = (uint16_t)cols;
	if (con->pgrp > 0) lk_tty_signal(con->pgrp, 28);  // SIGWINCH
}

void lx_tty_set_pgrp(int pid) { con->pgrp = con->sid = pid; }

// ---- ptys (server side). Data path of pty `id`:
//   master writes -> master socket -> pump -> tty_input (line discipline) -> ui_fd -> slave reads guest_fd
//   slave writes guest_fd -> ui_fd -> pump -> tty_output (OPOST) -> master socket -> master reads
// Neither direction waits for the other: a master that does not read still gets its ^C through, a slave that does not
// read still has its output shown.
static void *pump(void *arg) {
	struct tty *T = arg;
	static char b[NTTY][4096], o[NTTY][8192];  // per pty: one pump each
	const int id = (int)(T - ttys);
	struct pollfd p[2] = {{.fd = T->master}, {.fd = T->ui_fd}};
	size_t on = 0, oo = 0;  // o: output on its way to the master
	for (int ended = 0;;) {
		pthread_mutex_lock(&tlock);
		input_flush(T);
		size_t waiting = T->iqn;
		int held = (T->stopped || T->tco) && !T->hup;  // the program's output waits; echo does not
		if (T->eqn && !on) on = tty_output(T, T->eq, T->eqn, o[id], sizeof o[id]), T->eqn = 0;
		pthread_mutex_unlock(&tlock);
		while (oo < on) {
			ssize_t d = send(T->master, o[id] + oo, on - oo, LX_SEND_NOW);
			if (d > 0) { oo += (size_t)d; continue; }
			if (d < 0 && errno == EINTR) continue;
			if (d < 0 && errno != EAGAIN) oo = on;  // the master is closed: its read below says so
			break;
		}
		if (oo == on) on = oo = 0;
		int listen = waiting < IQ_STOP;
		p[0].events = (short)((listen ? POLLIN : 0) | (on ? POLLOUT : 0));
		p[1].events = (short)((on || held ? 0 : POLLIN) | (waiting ? POLLOUT : 0));
		int n = poll(p, 2, held ? 20 : listen ? -1 : 250);  // held: another thread may let it go (tcflow)
		if (n < 0) { if (errno == EINTR) continue; break; }
		if (!listen && lx_sock_shut(T->master) & 1) break;  // closed while its input waits
		if (listen && p[0].revents) {
			ssize_t k = recv(T->master, b[id], sizeof b[id], MSG_DONTWAIT);
			if (!k || (k < 0 && errno != EAGAIN && errno != EINTR)) break;  // the master is closed: hang up
			if (k > 0) tty_input(T, b[id], (size_t)k);
		}
		if (!on && !held && !ended && p[1].revents & ~POLLOUT) {
			pthread_mutex_lock(&tlock);
			held = (T->stopped || T->tco) && !T->hup;  // tcflow, since we began to wait
			pthread_mutex_unlock(&tlock);
			if (held) continue;
			ssize_t k = recv(T->ui_fd, b[id], sizeof b[id], MSG_DONTWAIT);
			if (k > 0) {
				pthread_mutex_lock(&tlock);
				on = tty_output(T, b[id], (size_t)k, o[id], sizeof o[id]);
				pthread_mutex_unlock(&tlock);
			} else if (!k) {  // T->hup, and all output is read: the master gets it, then EIO (fs.c)
				ended = 1;
				p[1].fd = -1;
				shutdown(T->master, SHUT_WR);
			} else if (errno != EAGAIN && errno != EINTR) break;
		}
	}
	if (lxk_cfg->strace) LOG("[lxk] pty %d: hangup (sid %d pgrp %d)", id, T->sid, T->pgrp);
	// hangup: slave readers see EOF; SIGHUP and SIGCONT go to the session leader (a shell passes them on to its jobs in
	// the background) and the foreground group (shortcut: at once; on Linux when the leader ends)
	shutdown(T->ui_fd, SHUT_RDWR);
	pthread_mutex_lock(&tlock);
	int pg = T->pgrp, sid = T->sid;
	close(T->master); close(T->ui_fd); close(T->guest_fd);
	T->master = T->ui_fd = T->guest_fd = -1;
	T->pgrp = T->sid = 0;
	free(T->iq);
	T->iq = NULL, T->iqn = T->iqcap = T->eqn = 0;
	T->used = 0;
	pthread_mutex_unlock(&tlock);
	if (sid > 0 && sid != pg) { lk_tty_signal(-sid, 1); lk_tty_signal(-sid, 18); }  // (a leader's group is always its own)
	if (pg > 0) { lk_tty_signal(pg, 1); lk_tty_signal(pg, 18); }
	return NULL;
}

// ---- the last slave's end ----
// Linux tells the master when no slave is open any more. Slaves are copies of guest_fd in any number of processes;
// whether there is one but the server's own shows in that one's status (PROC_FP_SHARED: the open file has more than
// one reference, messages on their way included). The server looks shortly after a process closed a slave or ended,
// and some times more, as a guest's host process may take a while to go. The delay lets one be closed and opened again.
// shortcut: a pty that has been hung up so stays it: opening its slave again fails with EIO (Linux: goes on)
int proc_pidfdinfo(int pid, int fd, int flavor, void *buffer, int buffersize);
static int slaves(const struct tty *T) {
	uint32_t b[198];  // struct socket_fdinfo: fi_openflags, fi_status, ...
	return proc_pidfdinfo(getpid(), T->guest_fd, 3 /* PROC_PIDFDSOCKETINFO */, b, sizeof b) != (int)sizeof b || b[1] & 1;
}
static void look(void) {
	pthread_mutex_lock(&tlock);
	for (int i = 1; i < NTTY; i++) {
		struct tty *T = &ttys[i];
		if (!T->used || !T->opened || T->hup || T->guest_fd < 0 || slaves(T)) continue;
		T->hup = 1;
		shutdown(T->guest_fd, SHUT_WR);  // the pump reads on to that end
	}
	pthread_mutex_unlock(&tlock);
}
void lx_tty_slaves_check(void) {  // server: a process closed a slave, or ended
	pthread_mutex_lock(&tlock);
	int any = 0;
	for (int i = 1; i < NTTY; i++) any |= ttys[i].used && ttys[i].opened && !ttys[i].hup;
	pthread_mutex_unlock(&tlock);
	for (int64_t ms = 20; any && ms < 3000; ms *= 5)  // 20, 100, 500, 2500
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, ms * 1000000), dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ look(); });
}

// A session leader exited (server side). Linux (disassociate_ctty): for a pty only SIGHUP + SIGCONT to its
// foreground group;
// no vhangup, the pty stays usable (a new session can take it). Master EIO comes from the last slave close.
void lx_tty_session_exit(int sid) {
	int pg[NTTY], n = 0;
	pthread_mutex_lock(&tlock);
	for (int i = 1; i < NTTY; i++)
		if (ttys[i].used && ttys[i].master >= 0 && ttys[i].sid == sid) {
			if (lxk_cfg->strace) LOG("[lxk] pty %d: session %d ended", i, sid);
			if (ttys[i].pgrp > 0) pg[n++] = ttys[i].pgrp;
			ttys[i].sid = ttys[i].pgrp = 0;
		}
	pthread_mutex_unlock(&tlock);
	for (int i = 0; i < n; i++) { lk_tty_signal(pg[i], 1); lk_tty_signal(pg[i], 18); }
}

void lx_tty_mode(int id, uint8_t mode[3]) {  // server: ICANON, VMIN, VTIME
	const struct tty *T = &ttys[okid(id) ? id : 0];
	mode[0] = T->t.lflag & ICANON, mode[1] = T->t.cc[VMIN], mode[2] = T->t.cc[VTIME];
}

// Server side of lk_ttycheck
long lx_tty_check_local(int id, int caller, int op, int shielded) {
	if (!okid(id)) return 0;
	pthread_mutex_lock(&tlock);
	int sid = ttys[id].used ? ttys[id].sid : 0, fg = ttys[id].pgrp, tostop = ttys[id].t.lflag & TOSTOP;
	pthread_mutex_unlock(&tlock);
	if (!sid || (op == 1 && !tostop)) return 0;
	return lx_kproc_tty_check(caller, sid, fg, op ? 22 : 21, shielded);
}

// lx_file.tty of a terminal received over a socket (sshd's privileged process and tmux's client hand theirs over), or 0
int lx_tty_kind(int host) {
	struct timeval tv = {0};
	socklen_t n = sizeof tv;
	if (getsockopt(host, SOL_SOCKET, SO_SNDTIMEO, &tv, &n) || tv.tv_usec || tv.tv_sec < LX_PTY_TAG || tv.tv_sec >= LX_PTY_TAG + 2 * NTTY) return 0;
	int id = (int)(tv.tv_sec - LX_PTY_TAG) / 2;
	return tv.tv_sec & 1 ? -(id + 1) : id + 1;
}

// K_PTY (server). op 0: new pty -> its id, *fd_out = the master end. op 1: open pty `id`'s slave -> *fd_out.
long lx_pty_local(int op, int id, int *fd_out) {
	*fd_out = -1;
	if (op == 1) {
		pthread_mutex_lock(&tlock);
		int ok = id > 0 && okid(id) && ttys[id].used;
		int hup = ok && ttys[id].hup, fd = ok && !hup ? fcntl(ttys[id].guest_fd, F_DUPFD_CLOEXEC, 3) : -1;
		if (fd >= 0) ttys[id].opened = 1;
		pthread_mutex_unlock(&tlock);
		if (!ok || hup) return hup ? -5 : -6;  // EIO, ENXIO
		*fd_out = fd;
		return fd < 0 ? lx_err(errno) : 0;
	}
	int sv[2], mv[2];
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) return lx_err(errno);
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, mv)) { close(sv[0]); close(sv[1]); return lx_err(errno); }
	for (int i = 0; i < 2; i++) { fcntl(sv[i], F_SETFD, FD_CLOEXEC); fcntl(mv[i], F_SETFD, FD_CLOEXEC); }
	pthread_mutex_lock(&tlock);
	int got = 0;
	for (int i = 1; i < NTTY && !got; i++) if (!ttys[i].used) got = i;
	if (!got) {
		pthread_mutex_unlock(&tlock);
		close(sv[0]); close(sv[1]); close(mv[0]); close(mv[1]);
		return -28;  // ENOSPC (Linux: pty limit)
	}
	tag(sv[0], got, 0), tag(mv[0], got, 1);
	struct tty *T = &ttys[got];
	defaults(T);
	T->used = 1;
	T->opened = T->hup = 0;
	T->guest_fd = sv[0]; T->ui_fd = sv[1]; T->master = mv[1];
	T->pgrp = T->sid = 0;
	pthread_mutex_unlock(&tlock);
	pthread_t th;
	pthread_attr_t at;
	pthread_attr_init(&at);
	pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
	pthread_create(&th, &at, pump, T);
	pthread_attr_destroy(&at);
	*fd_out = mv[0];
	return got;
}

void lx_tty_recycle(void) {
	for (int i = 0; i < NTTY; i++) atomic_store(&packet[i], 0);
}

long lx_tty_master_read(int id, int fd, void *buf, size_t n) {
	int pkt = okid(id) && atomic_load(&packet[id]) && n;
	ssize_t k = read(fd, (char *)buf + pkt, n - (size_t)pkt);
	if (k < 0) return lx_err(errno);
	if (!k && n > (size_t)pkt) return -5;                 // no slave is open any more
	if (pkt && (k > 0 || n == 1)) *(char *)buf = 0, k++;  // TIOCPKT_DATA
	return k;
}
void lx_tty_master_new(int id) { if (okid(id)) atomic_store(&packet[id], 0); }  // the id may have been another pty's

// Job control (process side): may the caller read (op 0), write (1) or change (2) tty id from where it is?
static long job_check(int id, int op) { return lk_ttycheck(id, op, lx_signal_shielded(22), NULL); }
long lx_tty_write_check(int id) { return job_check(okid(id) ? id : 0, 1); }

// What a read of a slave gets. mode (lk_ttycheck): canonical, VMIN, VTIME
static long tty_get(int fd, char *b, size_t n, const uint8_t mode[3]) {
	while (mode[0]) {  // a line, or up to a ^D; what was typed ahead stays for the next read, which may be another program's
		char end;
		ssize_t k = recv(fd, b, n, MSG_PEEK);
		if (k <= 0) return k < 0 ? lx_err(errno) : 0;
		const char *eof = memchr(b, 0, (size_t)k), *nl = memchr(b, '\n', eof ? (size_t)(eof - b) : (size_t)k);
		size_t want = nl ? (size_t)(nl - b) + 1 : eof ? (size_t)(eof - b) : (size_t)k;
		k = recv(fd, want ? b : &end, want ? want : 1, MSG_DONTWAIT);
		if (k >= 0 || (errno != EAGAIN && errno != EINTR)) return k < 0 ? lx_err(errno) : want ? k : 0;  // else another reader was faster
	}
	size_t got = 0, need = mode[1] < n ? mode[1] : n;
	struct pollfd p = {.fd = fd, .events = POLLIN};
	if (!need) {  // VMIN 0: what there is, or what comes within VTIME tenths of a second
		int r = poll(&p, 1, mode[2] * 100);
		if (r <= 0) return r < 0 ? lx_err(errno) : 0;
	}
	for (;;) {
		ssize_t k = read(fd, b + got, n - got);
		if (k <= 0) return got ? (long)got : k < 0 ? lx_err(errno) : 0;
		got += (size_t)k;
		if (got >= need || fcntl(fd, F_GETFL) & O_NONBLOCK) return (long)got;
		if (poll(&p, 1, mode[2] ? mode[2] * 100 : -1) <= 0) return (long)got;  // VTIME: the longest pause between two bytes
	}
}

long lx_tty_read(int id, int fd, void *buf, size_t n) {
	uint8_t mode[3] = {0, 1, 0};
	long j = lk_ttycheck(okid(id) ? id : 0, 0, lx_signal_shielded(21), mode);
	return j ? j : n ? tty_get(fd, buf, n, mode) : 0;
}

long lx_tty_readv(int id, int fd, const struct iovec *iov, int cnt) {
	char b[4096];  // more than a line has
	size_t room = 0, at = 0;
	for (int i = 0; i < cnt; i++) room += iov[i].iov_len;
	long k = lx_tty_read(id, fd, b, room < sizeof b ? room : sizeof b);
	for (int i = 0; k > 0 && at < (size_t)k; i++) {
		size_t c = iov[i].iov_len < (size_t)k - at ? iov[i].iov_len : (size_t)k - at;
		memcpy(iov[i].iov_base, b + at, c);
		at += c;
	}
	return k;
}

// tty ioctls on tty `id` (a slave, or with master set a pty master): FIONREAD is about this process's socket;
// the rest is the kernel server's tty state.
long lx_tty_ioctl(int id, int master, int fd, unsigned long req, void *arg) {
	// TCSETS*, TCFLSH, TCSBRK, TCXONC, TIOCSPGRP from the background: SIGTTOU
	if (!master && ((req >= 0x5402 && req <= 0x5404) || (req >= 0x402c542b && req <= 0x402c542d) || (req >= 0x5409 && req <= 0x540b) || req == 0x5410)) {
		long j = job_check(id, 2);
		if (j) return j == -5 && req == 0x5410 ? -25 : j;  // TIOCSPGRP says ENOTTY for that EIO
	}
	switch (req) {
	case 0x541b: { int v = 0; ioctl(fd, FIONREAD, &v); *(int32_t *)arg = v; return 0; }  // FIONREAD
	case 0x5421: {  // FIONBIO
		int fl = fcntl(fd, F_GETFL);
		return fcntl(fd, F_SETFL, *(int *)arg ? fl | O_NONBLOCK : fl & ~O_NONBLOCK) ? lx_err(errno) : 0;
	}
	case 0x5420: if (!master || !okid(id)) break; atomic_store(&packet[id], *(int32_t *)arg != 0); return 0;  // TIOCPKT
	case 0x80045430: if (!master) break; *(int32_t *)arg = id - 1; return 0;  // TIOCGPTN
	case 0x40045431: { int32_t v; if (!master) break; return lx_copy(&v, arg, sizeof v); }  // TIOCSPTLCK: never locked
	case 0x5441: {  // TIOCGPTPEER: the slave, without its name
		if (!master) break;
		int h = -1, fl = (int)(intptr_t)arg;
		long e = lk_pty(1, id, &h);
		if (e) return e;
		if (fl & 04000) fcntl(h, F_SETFL, fcntl(h, F_GETFL) | O_NONBLOCK);
		return lx_fd_install(h, 0, -1, (fl & 02000000) != 0, id + 1);
	}
	case 0x5411: *(int32_t *)arg = 0; return 0;  // TIOCOUTQ: nothing is on a wire
	case 0x540c: case 0x540d: return 0;          // TIOCEXCL, TIOCNXCL. shortcut: not enforced
	case 0x40045436: { int32_t v = (int32_t)(intptr_t)arg; return !master ? -25 : v == 2 || v == 3 || v == 20 ? lk_tty(id, req, &v, 4) : -22; }  // TIOCSIG
	// TCGETS2 and the sets: struct termios2, with the speeds behind
	case 0x5401: return lk_tty(id, req, arg, sizeof(struct ltermios));
	case 0x802c542a: {
		long e = lk_tty(id, 0x5401, arg, sizeof(struct ltermios));
		if (!e) ((uint32_t *)arg)[9] = ((uint32_t *)arg)[10] = 38400;
		return e;
	}
	case 0x5402: case 0x5403: case 0x5404: case 0x402c542b: case 0x402c542c: case 0x402c542d: {
		struct ltermios c = *(const struct ltermios *)arg;  // a copy: lk_tty writes back, and the guest's may be read-only
		return lk_tty(id, req < 0x10000 ? req : req - 0x402c542b + 0x5402, &c, sizeof c);
	}
	case 0x5413: return lk_tty(id, req, arg, 8);
	case 0x5414: { uint16_t w[4]; memcpy(w, arg, sizeof w); return lk_tty(id, req, w, sizeof w); }
	case 0x540f: case 0x5429: return lk_tty(id, req, arg, 4);
	case 0x5410: { int32_t g = *(const int32_t *)arg; return lk_tty(id, req, &g, 4); }
	case 0x540a: { int32_t v = (int32_t)(intptr_t)arg; return v < 0 || v > 3 ? -22 : lk_tty(id, req, &v, 4); }
	case 0x540b: { int32_t v = (int32_t)(intptr_t)arg; return v < 0 || v > 2 ? -22 : lk_tty(id, req, &v, 4); }
	case 0x5409: case 0x540e: case 0x5422: { int32_t v = 0; return lk_tty(id, req, &v, 0); }
	}
	return -25;  // ENOTTY
}

long lx_tty_ioctl_local(int id, unsigned long req, void *arg, int caller) {
	if (!okid(id) || (id > 0 && !ttys[id].used)) return -5;  // EIO: hung up
	struct tty *T = &ttys[id];
	switch (req) {
	case 0x5401: pthread_mutex_lock(&tlock); memcpy(arg, &T->t, sizeof T->t); pthread_mutex_unlock(&tlock); return 0;  // TCGETS
	case 0x5402: case 0x5403: case 0x5404:                       // TCSETS, TCSETSW, TCSETSF
		pthread_mutex_lock(&tlock);
		memcpy(&T->t, arg, sizeof T->t);
		if (!(T->t.iflag & IXON)) T->stopped = 0;
		if (!(T->t.lflag & ICANON)) {  // the line begun so far is input now (typed ahead of a shell's prompt)
			push(T, T->line, T->n);
			T->n = T->lnext = 0;
		}
		if (req == 0x5404) input_drop(T);
		pthread_mutex_unlock(&tlock);
		return 0;
	case 0x5413: {  // TIOCGWINSZ
		uint16_t w[4] = {T->rows, T->cols, 0, 0};
		memcpy(arg, w, sizeof w);
		return 0;
	}
	case 0x5414: {  // TIOCSWINSZ
		uint16_t w[4];
		memcpy(w, arg, sizeof w);
		int changed = T->rows != w[0] || T->cols != w[1];
		T->rows = w[0]; T->cols = w[1];
		if (changed && T->pgrp > 0) lk_tty_signal(T->pgrp, 28);
		return 0;
	}
	case 0x540f: *(int32_t *)arg = T->pgrp; return 0;  // TIOCGPGRP
	case 0x5429: *(int32_t *)arg = T->sid; return 0;   // TIOCGSID
	case 0x5410: {  // TIOCSPGRP
		long e = lx_kproc_tty_setpgrp(caller, T->sid, *(int32_t *)arg);
		if (!e) T->pgrp = *(int32_t *)arg;
		return e;
	}
	case 0x540e:  // TIOCSCTTY: a pty becomes the caller's controlling tty (it just called setsid: pgrp = sid = it)
		if (lxk_cfg->strace) LOG("[lxk] pty %d: TIOCSCTTY by %d", id, caller);
		if (id > 0 && caller > 0) T->pgrp = T->sid = caller;
		return 0;
	case 0x5422: return 0;  // TIOCNOTTY
	case 0x540b:  // TCFLSH: TCIFLUSH, TCOFLUSH, TCIOFLUSH. shortcut: output is not dropped
		pthread_mutex_lock(&tlock);
		if (*(int32_t *)arg != 1) input_drop(T);
		pthread_mutex_unlock(&tlock);
		return 0;
	case 0x5409: return 0;  // TCSBRK: a break, or draining: there is no wire
	case 0x540a: if (*(int32_t *)arg < 2) T->tco = *(int32_t *)arg == 0; return 0;  // TCXONC: TCOOFF, TCOON
	case 0x40045436: if (T->pgrp > 0) lk_tty_signal(T->pgrp, *(int32_t *)arg); return 0;
	}
	return -25;
}

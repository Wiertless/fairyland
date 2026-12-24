// seccomp: a thread's own limits on its syscalls, for real: every guest syscall comes through lxk_syscall, which asks
// the thread's filters first. sshd refuses to work without it; browsers, chrony and GNOME's indexer use it when it is
// there. A filter is a classic BPF program over {nr, arch, pc, args}; threads, forks and execs inherit the filters, and
// no call takes one away. Semantics follow Linux kernel/seccomp.c and net/core/filter.c.
// shortcut: no user notification (SECCOMP_FILTER_FLAG_NEW_LISTENER: EINVAL), no ptrace stops (SECCOMP_RET_TRACE acts
// as without a tracer: ENOSYS), and seccomp_data's instruction pointer is the svc stub's return address.
#include "lxk.h"
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct insn { uint16_t code; uint8_t jt, jf; uint32_t k; };             // struct sock_filter
struct fprog { uint16_t len; const struct insn *f; };                    // struct sock_fprog
struct data { int32_t nr; uint32_t arch; uint64_t ip, args[6]; };        // struct seccomp_data
_Static_assert(sizeof(struct insn) == 8 && sizeof(struct fprog) == 16 && sizeof(struct data) == 64, "abi");
struct lx_filter { struct lx_filter *prev; uint32_t len, total; struct insn f[]; };  // total: with all before it. Never freed:
                                                                                     // a process installs few, a thread may read them
#define ARCH_AARCH64 0xc00000b7u
#define MAXINSNS 4096
#define MAXTOTAL 32768

enum { RET_KILL_PROCESS = 0x80000000u, RET_KILL_THREAD = 0, RET_TRAP = 0x00030000, RET_ERRNO = 0x00050000,
       RET_USER_NOTIF = 0x7fc00000, RET_TRACE = 0x7ff00000, RET_LOG = 0x7ffc0000, RET_ALLOW = 0x7fff0000 };
#define ACTION(r) ((r) & 0xffff0000u)

// BPF_CLASS | BPF_SIZE | BPF_MODE and so on
enum { LD_ABS = 0x20, LD_LEN = 0x80, LDX_LEN = 0x81, LD_IMM = 0x00, LDX_IMM = 0x01, LD_MEM = 0x60, LDX_MEM = 0x61, ST = 0x02,
       STX = 0x03, RET_K = 0x06, RET_A = 0x16, TAX = 0x07, TXA = 0x87, NEG = 0x84, JA = 0x05, JEQ = 0x15, JGT = 0x25,
       JGE = 0x35, JSET = 0x45, ADD = 0x04, SUB = 0x14, MUL = 0x24, DIV = 0x34, OR = 0x44, AND = 0x54, LSH = 0x64,
       RSH = 0x74, XOR = 0xa4, X = 0x08 };

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;  // installing

// The kernel's bpf_check_classic, check_load_and_stores and seccomp_check_filter
static int valid(const struct insn *f, uint32_t n) {
	uint16_t *at = malloc(n * sizeof *at), have = 0;  // at: which scratch words every way to an insn has written
	if (!at) return 0;
	memset(at, 0xff, n * sizeof *at);
	int ok = f[n - 1].code == RET_K || f[n - 1].code == RET_A;
	for (uint32_t pc = 0; ok && pc < n; pc++) {
		const struct insn *i = &f[pc];
		uint32_t left = n - pc - 1;  // insns after this one
		have &= at[pc];
		switch (i->code) {
		case LD_ABS: ok = i->k < sizeof(struct data) && !(i->k & 3); break;
		case LD_LEN: case LDX_LEN: case LD_IMM: case LDX_IMM: case TAX: case TXA: case NEG: case RET_K: case RET_A:
		case ADD: case SUB: case MUL: case OR: case AND: case XOR:
		case ADD | X: case SUB | X: case MUL | X: case DIV | X: case OR | X: case AND | X: case XOR | X: case LSH | X: case RSH | X: break;
		case DIV: ok = i->k != 0; break;
		case LSH: case RSH: ok = i->k < 32; break;
		case ST: case STX: if ((ok = i->k < 16)) have |= (uint16_t)(1u << i->k); break;
		case LD_MEM: case LDX_MEM: ok = i->k < 16 && have >> i->k & 1; break;
		case JA:
			if ((ok = i->k < left)) at[pc + 1 + i->k] &= have, have = 0xffff;
			break;
		case JEQ: case JGT: case JGE: case JSET: case JEQ | X: case JGT | X: case JGE | X: case JSET | X:
			if ((ok = i->jt < left && i->jf < left)) at[pc + 1 + i->jt] &= have, at[pc + 1 + i->jf] &= have, have = 0xffff;
			break;
		default: ok = 0;
		}
	}
	free(at);
	return ok;
}

static uint32_t run(const struct insn *i, const struct data *d) {
	uint32_t a = 0, x = 0, m[16];
	for (;; i++) {
		const uint32_t k = i->k;
		switch (i->code) {
		case LD_ABS: memcpy(&a, (const uint8_t *)d + k, 4); break;
		case JEQ: i += a == k ? i->jt : i->jf; break;
		case RET_K: return k;
		case RET_A: return a;
		case JA: i += k; break;
		case JGT: i += a > k ? i->jt : i->jf; break;
		case JGE: i += a >= k ? i->jt : i->jf; break;
		case JSET: i += a & k ? i->jt : i->jf; break;
		case JEQ | X: i += a == x ? i->jt : i->jf; break;
		case JGT | X: i += a > x ? i->jt : i->jf; break;
		case JGE | X: i += a >= x ? i->jt : i->jf; break;
		case JSET | X: i += a & x ? i->jt : i->jf; break;
		case LD_LEN: a = sizeof *d; break;
		case LDX_LEN: x = sizeof *d; break;
		case LD_IMM: a = k; break;
		case LDX_IMM: x = k; break;
		case LD_MEM: a = m[k]; break;
		case LDX_MEM: x = m[k]; break;
		case ST: m[k] = a; break;
		case STX: m[k] = x; break;
		case TAX: x = a; break;
		case TXA: a = x; break;
		case NEG: a = -a; break;
		case ADD: a += k; break;
		case SUB: a -= k; break;
		case MUL: a *= k; break;
		case DIV: a /= k; break;
		case OR: a |= k; break;
		case AND: a &= k; break;
		case XOR: a ^= k; break;
		case LSH: a <<= k; break;
		case RSH: a >>= k; break;
		case ADD | X: a += x; break;
		case SUB | X: a -= x; break;
		case MUL | X: a *= x; break;
		case DIV | X: if (!x) return RET_KILL_THREAD; a /= x; break;
		case OR | X: a |= x; break;
		case AND | X: a &= x; break;
		case XOR | X: a ^= x; break;
		case LSH | X: a <<= x & 31; break;  // as the kernel's eBPF
		case RSH | X: a >>= x & 31; break;
		}
	}
}

// Before syscall r is made. 1: it is not, *v is its result (or the process is gone)
int lx_seccomp_check(struct lx_thread *t, struct lx_regs *r, long *v) {
	int nr = (int)r->x[8];
	if (t->seccomp == 1) {  // strict: read, write, exit, rt_sigreturn
		if (nr == 63 || nr == 64 || nr == 93 || nr == 139) return 0;
		lx_exit_group(-1000 - 9);
	}
	struct data d = {nr, ARCH_AARCH64, r->pad, {r->x[0], r->x[1], r->x[2], r->x[3], r->x[4], r->x[5]}};
	uint32_t ret = RET_ALLOW;
	for (const struct lx_filter *f = atomic_load(&t->filter); f; f = f->prev) {  // the newest first; the strictest answer wins
		uint32_t one = run(f->f, &d);
		if ((int32_t)ACTION(one) < (int32_t)ACTION(ret)) ret = one;
	}
	uint32_t dat = ret & 0xffff;
	switch (ACTION(ret)) {
	case RET_ALLOW: case RET_LOG: return 0;
	case RET_ERRNO: *v = -(long)(dat > 4095 ? 4095 : dat); return 1;
	case RET_TRACE: case RET_USER_NOTIF: *v = -38; return 1;
	case RET_TRAP: {  // SIGSYS, forced: the handler finds the call's registers, x0 not yet a result
		struct lk_sinfo si = {.code = 1 /* SYS_SECCOMP */, .a = r->pad, .b = (uint32_t)nr | (uint64_t)ARCH_AARCH64 << 32, .err = (int32_t)dat};
		*v = (long)r->x[0];
		lx_signal_force(t, 31, &si);
		return 1;
	}
	case RET_KILL_THREAD:
		if (lx_thread_others()) { r->x[8] = 93, r->x[0] = 31; return 0; }  // this thread only: as if it called exit
		break;
	}
	lx_exit_group(-1000 - 31);
	return 1;
}

static int ancestor(const struct lx_filter *a, const struct lx_filter *f) {  // f NULL or a, or a was installed on top of it
	while (f && a && a != f) a = a->prev;
	return !f || a == f;
}

static long set_filter(uint32_t flags, const struct fprog *p) {
	if (flags & ~(1u | 2 | 4 | 16)) return -22;  // TSYNC, LOG, SPEC_ALLOW, TSYNC_ESRCH
	if (!p) return -14;
	struct lx_thread *t = lx_self();
	if (!p->len || p->len > MAXINSNS) return -22;
	if (!lx_prctl_nnp(t) && !lx_capable(CAP_SYS_ADMIN)) return -13;  // EACCES: neither PR_SET_NO_NEW_PRIVS nor root
	if (!p->f) return -14;
	if (t->seccomp == 1) return -22;
	struct lx_filter *n = malloc(sizeof *n + p->len * sizeof *n->f);
	if (!n) return -12;
	n->len = p->len;
	if (lx_copy(n->f, p->f, n->len * sizeof *n->f)) { free(n); return -14; }
	if (!valid(n->f, n->len)) { free(n); return -22; }
	pthread_mutex_lock(&lock);
	struct lx_filter *old = atomic_load(&t->filter);
	n->prev = old;
	n->total = (old ? old->total + 4 : 0) + n->len;
	long e = n->total > MAXTOTAL ? -12 : 0;
	if (!e && flags & 1) {
		int tid = lx_threads_filter(t, old, NULL, ancestor);  // one that went its own way
		if (tid) e = flags & 16 ? -3 : tid;
	}
	if (!e) {
		t->seccomp = 2;
		atomic_store(&t->filter, n);
		if (flags & 1) lx_threads_filter(t, old, n, ancestor);
	}
	pthread_mutex_unlock(&lock);
	if (e) free(n);
	return e;
}

long lx_seccomp(uint32_t op, uint32_t flags, const void *arg) {
	struct lx_thread *t = lx_self();
	switch (op) {
	case 0:  // SECCOMP_SET_MODE_STRICT
		if (flags || arg || t->seccomp == 2) return -22;
		t->seccomp = 1;
		return 0;
	case 1: return set_filter(flags, arg);
	case 2: {  // SECCOMP_GET_ACTION_AVAIL
		if (flags) return -22;
		if (!arg) return -14;
		uint32_t a = *(const uint32_t *)arg;
		return a == RET_KILL_PROCESS || a == RET_KILL_THREAD || a == RET_TRAP || a == RET_ERRNO || a == RET_TRACE ||
		       a == RET_LOG || a == RET_ALLOW ? 0 : -95;
	}
	}
	return -22;
}

int lx_seccomp_filters(const struct lx_thread *t) {
	int n = 0;
	for (const struct lx_filter *f = atomic_load(&t->filter); f; f = f->prev) n++;
	return n;
}

// ---- fork and exec images: the filters, the newest first, each {length, insns} ----
void *lx_seccomp_save(const struct lx_thread *t, size_t *len) {
	size_t n = 0;
	for (const struct lx_filter *f = atomic_load(&t->filter); f; f = f->prev) n += sizeof(uint32_t) + f->len * sizeof *f->f;
	uint8_t *b = n ? malloc(n) : NULL, *p = b;
	*len = n;
	for (const struct lx_filter *f = b ? atomic_load(&t->filter) : NULL; f; f = f->prev) {
		memcpy(p, &f->len, sizeof f->len);
		memcpy(p + sizeof f->len, f->f, f->len * sizeof *f->f);
		p += sizeof f->len + f->len * sizeof *f->f;
	}
	return b;
}

int lx_seccomp_load(struct lx_thread *t, const void *b, size_t len) {  // -1: the process must not run without them
	struct lx_filter *head = NULL, **at = &head;
	uint32_t total = 0;
	for (const uint8_t *p = b, *end = p + len; p < end;) {
		uint32_t n;
		if ((size_t)(end - p) < sizeof n) return -1;
		memcpy(&n, p, sizeof n);
		p += sizeof n;
		if (!n || n > MAXINSNS || (size_t)(end - p) < n * sizeof(struct insn)) return -1;
		struct lx_filter *f = malloc(sizeof *f + n * sizeof *f->f);
		if (!f) return -1;
		f->prev = NULL, f->len = n;
		memcpy(f->f, p, n * sizeof *f->f);
		p += n * sizeof *f->f;
		total += n + (head ? 4 : 0);
		*at = f, at = &f->prev;
	}
	for (struct lx_filter *f = head; f; f = f->prev) f->total = total, total -= f->len + 4;
	atomic_store(&t->filter, head);
	return 0;
}

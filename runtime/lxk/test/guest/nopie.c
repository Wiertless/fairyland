// Non-PIE (ET_EXEC) guest, built dynamic (nopie) and static (nopie-static): lxconv rebases it to an ET_DYN at 0
// and lists its absolute pointers for the loader (PT_LX_RELR). Each kind of pointer an ET_EXEC holds without a
// relocation must follow the image. Prints the same lines unconverted (tools/lxconv/test/run.sh compares).
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int add(int a, int b) { return a + b; }
static int sub(int a, int b) { return a - b; }
static int mul(int a, int b) { return a * b; }
typedef int op(int, int);
static op *const ops_ro[] = {add, sub, mul};                  // .rodata: function pointers
static op *ops_rw[] = {mul, sub, add};                        // .data
static const char *const names[] = {"add", "sub", "mul"};     // .rodata: string pointers
static const struct { const char *k; op *f; } table[] = {{"plus", add}, {"minus", sub}};
struct node { struct node *next; int v; };
static struct node n3 = {0, 3}, n2 = {&n3, 2}, n1 = {&n2, 1};  // pointers into .data
static char buf[64];
static char *bufp = buf + 5;                                  // into .bss
static int arr[4];
static int *arr_end = arr + 4;                                // one past an object
static const char *const *namep = &names[1];                  // pointer to a pointer table
extern void missing_fn(void) __attribute__((weak));
static void (*weakp)(void) = missing_fn;                      // 0: must stay 0
static __thread const char *tls_name = "tls-init";            // pointer in the TLS image
static __thread int tls_n = 7;
static int ctor_ran;
__attribute__((constructor)) static void ctor(void) { ctor_ran = 42; }  // .init_array
static volatile int idx = 1;
// Integer fields that read as addresses in the image: GCC's cl_options packs two uint16 (flags, a field offset)
// into one word; cc1 -O3 crashed when lxconv took the ones in range for pointers. 256 offsets cover the first
// 16 MiB: some land in this image's data. Read through a volatile pointer (else folded at compile time).
struct opt { const char *name; unsigned short flags, off; unsigned n; };
#define O4(i) {"o", 0x200, (i)}, {"p", 0x200, (i) + 1}, {"o", 0x200, (i) + 2}, {"p", 0x200, (i) + 3}
#define O16(i) O4(i), O4((i) + 4), O4((i) + 8), O4((i) + 12)
#define O64(i) O16(i), O16((i) + 16), O16((i) + 32), O16((i) + 48)
static const struct opt opts[] = {O64(0), O64(64), O64(128), O64(192)};
static const struct opt *volatile optp = opts;
// The same where most of the integers hit the image: g++'s ovl_op_info packs tree_code, ovl_op_code and flags
// (uint16, uint8, uint8) after two string pointers; in cc1plus 35 of them read as .rodata addresses and 33 as large
// non-addresses, and the rebased ones broke init_operators. Linked at 0x200000 (lld's default), 48 here land in
// big[] (0x260200..0x31c200) and 32 lie above the image; big[] ends below the short strings ("INF\0" = 0x464e49).
struct ovl { const char *name, *mangled; unsigned short code; unsigned char op, flags; unsigned pad; };
#define V4(o) {"o", "m", 0x200, (o), 0}, {"o", "m", 0x4200, (o), 0}, {"o", "m", 0x8200, (o), 0}, {"o", "m", 0xc200, (o), 0}
#define W4(o) {"o", "m", 0x200, (o), 0x41}, {"o", "m", 0x200, (o) + 1, 0x41}, {"o", "m", 0x200, (o) + 2, 0x41}, {"o", "m", 0x200, (o) + 3, 0x41}
static const struct ovl ovls[] = {V4(0x26), V4(0x27), V4(0x28), V4(0x29), V4(0x2a), V4(0x2b), V4(0x2c), V4(0x2d),
                                  V4(0x2e), V4(0x2f), V4(0x30), V4(0x31), W4(0), W4(4), W4(8), W4(12), W4(16), W4(20),
                                  W4(24), W4(28)};
static const struct ovl *volatile ovlp = ovls;
static char big[1 << 20];  // .bss
static char *volatile bigp = big;

static int cmp(const void *a, const void *b) { return *(const int *)a - *(const int *)b; }

static void *thr(void *arg) {
	(void)arg;
	long ok = strcmp(tls_name, "tls-init") == 0 && tls_n == 7;
	tls_name = "thread"; tls_n = 8;  // written: keeps the TLS image (clang folds never-written TLS to constants)
	return (void *)ok;
}

int main(void) {
	int fail = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fail = 1; } } while (0)
	CHECK(ops_ro[idx] == sub && ops_rw[idx + 1] == add);
	for (int i = 0; i < 3; i++) printf("%s(6,3)=%d %d\n", names[i], ops_ro[i](6, 3), ops_rw[i](6, 3));
	for (int i = 0; i < 2; i++) printf("%s %d\n", table[i].k, table[i].f(10, 4));
	int sum = 0;
	for (struct node *n = &n1; n; n = n->next) sum += n->v;
	CHECK(sum == 6);
	CHECK(bufp == buf + 5 && arr_end == &arr[4] && *namep == names[1] && !weakp);
	CHECK(ctor_ran == 42);
	for (int i = 0; i < 256; i++)
		if (optp[i].flags != 0x200 || optp[i].off != i || optp[i].n || optp[i].name[0] != "op"[i & 1]) { CHECK(!"opts intact"); break; }
	for (int i = 0; i < 80; i++)
		if (ovlp[i].code != (i < 48 ? 0x200 + 0x4000 * (i & 3) : 0x200) || ovlp[i].op != (i < 48 ? 0x26 + i / 4 : i - 48) ||
		    ovlp[i].flags != (i < 48 ? 0 : 0x41) ||
		    strcmp(ovlp[i].name, "o") || strcmp(ovlp[i].mangled, "m")) { CHECK(!"ovls intact"); break; }
	bigp[sizeof big - 1] = 1;
	strcpy(bufp, "bss");
	CHECK(!strcmp(buf + 5, "bss"));
	CHECK(!strcmp(tls_name, "tls-init") && tls_n == 7);
	pthread_t t;
	void *r = 0;
	CHECK(!pthread_create(&t, 0, thr, 0) && !pthread_join(t, &r) && r);
	CHECK(!strcmp(tls_name, "tls-init") && tls_n == 7);
	errno = 0;
	CHECK(!fopen("/nonexistent/x", "r") && errno == ENOENT);
	int v[] = {5, 2, 9, 1};
	qsort(v, 4, sizeof *v, cmp);
	printf("sorted %d %d %d %d\n", v[0], v[1], v[2], v[3]);
	fprintf(stdout, "%s\n", fail ? "nopie FAIL" : "nopie ok");  // stdout: a copy relocation when dynamic
	return fail;
}

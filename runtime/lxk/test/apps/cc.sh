# gcc: compile on the device and run (every new binary is converted on its first exec): C, pthreads, fork, static,
# no-pie, shared library + dlopen, make -j4
. "$(dirname "$0")/lib.sh"
cat > h.c <<'M'
#include <stdio.h>
int main(int c, char **v) { printf("hello %d %s\n", c, c > 1 ? v[1] : "-"); return 0; }
M
cat > p.c <<'M'
#include <pthread.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/wait.h>
#include <errno.h>
static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
static __thread int tls;
static long n;
static void *f(void *a) { for (int i = 0; i < 20000; i++) { pthread_mutex_lock(&m); n++; tls++; errno = i; pthread_mutex_unlock(&m); } return (void *)(long)tls; }
int main(void) {
	pthread_t t[8]; long sum = 0; void *r;
	for (int i = 0; i < 8; i++) pthread_create(&t[i], 0, f, 0);
	for (int i = 0; i < 8; i++) { pthread_join(t[i], &r); sum += (long)r; }
	int st; pid_t p = fork(); if (!p) _exit(n == 160000 ? 5 : 1);
	waitpid(p, &st, 0);
	printf("%ld %ld %d\n", n, sum, WEXITSTATUS(st));
	return 0;
}
M
is hello 'hello 2 x' sh -c 'gcc -O2 -o h h.c && ./h x'
is pthread '160000 160000 5' sh -c 'gcc -O2 -pthread -o p p.c && ./p'
is static 'hello 1 -' sh -c 'gcc -O2 -static -o hs h.c && ./hs'
is no-pie 'hello 1 -' sh -c 'gcc -O0 -no-pie -o hn h.c && ./hn'
is rebuild 'hello 3 a' sh -c 'gcc -O1 -o h h.c && ./h a b'
echo 'int triple(int x) { return 3 * x; }' > l.c
cat > d.c <<'M'
#include <dlfcn.h>
#include <stdio.h>
int main(void) { void *h = dlopen("./libl.so", RTLD_NOW); if (!h) { puts(dlerror()); return 1; }
	int (*f)(int) = (int (*)(int))dlsym(h, "triple"); printf("%d\n", f(14)); return 0; }
M
is dlopen 42 sh -c 'gcc -O2 -shared -fPIC -o libl.so l.c && gcc -O2 -o d d.c && ./d'
mkdir proj; for i in 1 2 3 4 5 6; do echo "int f$i(void) { return $i; }" > proj/f$i.c; done
printf 'int f1(void),f2(void),f3(void),f4(void),f5(void),f6(void);\n#include <stdio.h>\nint main(void){printf("%%d\\n",f1()+f2()+f3()+f4()+f5()+f6());return 0;}\n' > proj/main.c
printf 'O = main.o f1.o f2.o f3.o f4.o f5.o f6.o\napp: $(O)\n\tar rcs lib.a $(filter-out main.o,$(O))\n\t$(CC) -o $@ main.o lib.a\n' > proj/Makefile
is make-j4 21 sh -c 'make -s -C proj -j4 && proj/app'
is asm-cxx 'ok' sh -c 'printf "int main(void){long x; __asm__(\"mov x18, #7; mov %%0, x18\" : \"=r\"(x) :: \"x18\"); return x != 7;}" > a.c; [ $(uname -m) != aarch64 ] || { gcc -o a a.c && ./a; } && echo ok'
finish

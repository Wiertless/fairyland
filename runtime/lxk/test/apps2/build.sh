# cmake + ninja with ctest, meson, ccache, gdb --version
. "$(dirname "$0")/lib2.sh"
mkdir c; cd c
echo 'int twice(int x) { return 2 * x; }' > lib.c
printf '#include <stdio.h>\nint twice(int);\nint main(void) { printf("%%d\\n", twice(21)); return 0; }\n' > main.c
cat > CMakeLists.txt <<'M'
cmake_minimum_required(VERSION 3.20)
project(p C)
find_package(Threads REQUIRED)
add_library(twice SHARED lib.c)
add_executable(app main.c)
target_link_libraries(app twice Threads::Threads)
enable_testing()
add_test(NAME runs COMMAND app)
set_tests_properties(runs PROPERTIES PASS_REGULAR_EXPRESSION 42)
M
is cmake ok sh -c 'timeout 200 cmake -G Ninja -S . -B b >cm.log 2>&1 && echo ok || tail -30 cm.log'
is ninja ok sh -c 'timeout 200 cmake --build b >n.log 2>&1 && echo ok || tail -30 n.log'
is app 42 b/app
is ctest ok sh -c 'timeout 100 ctest --test-dir b >ct.log 2>&1 && grep -q "100% tests passed" ct.log && echo ok || cat ct.log'
is rebuild '1' sh -c 'sleep 1; touch lib.c; cmake --build b 2>&1 | grep -c "Building C object"'
is noop '0' sh -c 'cmake --build b 2>&1 | grep -c "Building C object"; true'
printf "project('m', 'c')\ne = executable('app', 'main.c', 'lib.c')\ntest('runs', e)\n" > meson.build
is meson ok sh -c 'timeout 200 meson setup mb >ms.log 2>&1 && timeout 200 meson compile -C mb >>ms.log 2>&1 && timeout 100 meson test -C mb >>ms.log 2>&1 && grep -q "Ok: *1" ms.log && echo ok || tail -30 ms.log'
export CCACHE_DIR=$D/cc
is ccache '1 1 42' sh -c 'ccache gcc -c lib.c -o a.o && ccache gcc -c lib.c -o b.o && ccache --print-stats | awk "/^cache_miss/ {m=\$2} /^direct_cache_hit/ {h=\$2} END {printf \"%d %d \", h, m}" && gcc main.c b.o -o cc && ./cc'
is gdb 'GNU gdb' sh -c 'gdb --version | grep -o "^GNU gdb"'
finish

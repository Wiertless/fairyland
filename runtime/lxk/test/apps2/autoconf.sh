# a real autotools package (libyaml from Alpine's distfiles): configure, libtool shared library, make check, install
. "$(dirname "$0")/lib2.sh"
f=yaml-0.2.5.tar.gz
chk fetch sh -c "wget -q -T 60 https://distfiles.alpinelinux.org/distfiles/v3.25/$f && echo 'c642ae9b75fee120b2d96c712538bd2cf283228d2337df2cf2988e3c02678ef4  $f' | sha256sum -c"
[ $fails = 0 ] || finish
tar -xzf $f; cd yaml-0.2.5
is configure ok sh -c 'timeout 600 ./configure --prefix=/usr >../configure.log 2>&1 && grep -q "config.status: creating Makefile" ../configure.log && echo ok || tail -30 ../configure.log'
is make ok sh -c 'timeout 300 make -j4 >../make.log 2>&1 && echo ok || tail -30 ../make.log'
is check ok sh -c 'timeout 300 make -j4 check >../check.log 2>&1 && grep -q "^# FAIL: *0" ../check.log && grep -q "^# PASS:" ../check.log && echo ok || tail -40 ../check.log'
is install ok sh -c 'make install DESTDIR=$PWD/../dest >../install.log 2>&1 && [ -L ../dest/usr/lib/libyaml.so ] && echo ok || tail -30 ../install.log'
cd ..
cat > use.c <<'M'
#include <stdio.h>
#include <yaml.h>
int main(void) { puts(yaml_get_version_string()); return 0; }
M
is link '0.2.5' sh -c 'gcc use.c -Idest/usr/include -Ldest/usr/lib -lyaml -o use && LD_LIBRARY_PATH=dest/usr/lib ./use'
finish

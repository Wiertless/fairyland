# an Alpine package built by abuild (fakeroot, signing, index), then installed from that repository into a new root
. "$(dirname "$0")/lib2.sh"
mkdir -p pkg/hello; cd pkg/hello
cat > hello.c <<'M'
#include <stdio.h>
int main(void) { puts("packaged"); return 0; }
M
cat > APKBUILD <<'M'
pkgname=hello-lx
pkgver=1.0
pkgrel=0
pkgdesc="test"
url="http://localhost"
arch="all"
license="MIT"
source="hello.c"
options="!check"
build() { mkdir -p "$builddir"; cc $CFLAGS -o "$builddir"/hello "$srcdir"/hello.c; }
package() { install -Dm755 "$builddir"/hello "$pkgdir"/usr/bin/hello-lx; }
M
printf 'sha512sums="\n%s\n"\n' "$(sha512sum hello.c)" >> APKBUILD
is keygen ok sh -c 'abuild-keygen -a -n >$D/k.log 2>&1 && echo ok || cat $D/k.log'
pub=$(find "$D" -name '*.rsa.pub' | head -1)
[ -n "$pub" ] || { bad "key file"; finish; }
cleanups='rm -f "/etc/apk/keys/${pub##*/}"'
cp "$pub" /etc/apk/keys/
export REPODEST=$D/repo SRCDEST=$D/dist
is abuild ok sh -c 'timeout 200 abuild -F -d >$D/a.log 2>&1 && echo ok || tail -30 $D/a.log'
a=$(ls "$D"/repo/*/*/hello-lx-1.0-r0.apk 2>/dev/null)
is owner 'root/root' sh -c "tar -tvzf $a 2>/dev/null | awk '/usr\/bin\/hello-lx/ {print \$2}'"
is install 'packaged' sh -c "apk --root $D/r --initdb --keys-dir /etc/apk/keys --repositories-file /etc/apk/repositories -X $D/repo/pkg add hello-lx >$D/i.log 2>&1 && $D/r/usr/bin/hello-lx || cat $D/i.log"
finish

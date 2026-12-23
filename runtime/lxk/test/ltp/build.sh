#!/bin/sh
# Builds the Linux Test Project (GPL-2.0, fetched at a pinned release, never vendored) into DEST/opt/ltp, for the
# machine this runs on: as root in an Alpine container of the guest's release (it installs packages).
# Usage: sh build.sh DEST [WORK]. What comes out: testcases/bin, ltprun, list (name command...), groups (name directory).
# The Open POSIX tests that come with it (a program each, only the exit code counts) follow LTP's own in both.
set -eu
VER=20260930
SHA=b9837481134fa6eabce91c2fba57d96695f81360468f83e11e6982584ad4d29d
here=$(cd "$(dirname "$0")" && pwd); dest=$1; work=${2:-/tmp/ltp-build}; j=${JOBS:-4}
apk add -q --no-progress build-base linux-headers pkgconf xz curl
mkdir -p "$work" "$dest/opt/ltp"; cd "$work"
tgz=ltp-full-$VER.tar.xz
[ -f $tgz ] || curl -fsSL -o $tgz "https://github.com/linux-test-project/ltp/releases/download/$VER/$tgz"
echo "$SHA  $tgz" | sha256sum -c - >/dev/null
rm -rf "ltp-full-$VER"; tar -xJf $tgz; cd "ltp-full-$VER"
rm testcases/kernel/syscalls/fmtmsg/fmtmsg01.c testcases/kernel/syscalls/timer_create/timer_create0[13].c  # as LTP's ci/alpine.sh: not with musl
# Tests that want a filesystem of their own run on tmpfs (LTP_SINGLE_FS_TYPE), which needs no block device: do not ask
# for one then. The same library runs in the reference.
sed -i -e 's/tdev.dev = tst_acquire_device_(NULL, tst_test->dev_min_size);/tdev.dev = getenv("LTP_SINGLE_FS_TYPE") ? "none" : tst_acquire_device_(NULL, tst_test->dev_min_size);/' \
  -e 's/tdev.size = tst_get_device_size(tdev.dev);/tdev.size = getenv("LTP_SINGLE_FS_TYPE") ? 300 : tst_get_device_size(tdev.dev);/' \
  -e 's/if (tst_test->needs_device && tdev.dev)$/if (tst_test->needs_device \&\& tdev.dev \&\& !getenv("LTP_SINGLE_FS_TYPE"))/' lib/tst_test.c
[ "$(grep -c 'getenv("LTP_SINGLE_FS_TYPE")' lib/tst_test.c)" = 3 ] || { echo "ltp: the library changed, see build.sh" >&2; exit 1; }
CFLAGS="-O2 -g0 -w -ffunction-sections -fdata-sections" LDFLAGS=-Wl,--gc-sections ./configure --prefix=/opt/ltp --disable-metadata >/dev/null
make -s -j"$j" include-all lib-all libs-all
make -s -j"$j" -C testcases/lib
sys=testcases/kernel/syscalls
skip="$(grep -v '^#' "$here/nobuild" | tr '\n' ' ')"
for d in $sys/*/; do  # one test that does not build does not take the others along
  n=$(basename "$d")
  case " $skip " in *" $n "*) continue;; esac
  [ -f "$d/Makefile" ] && echo "$n"
done > dirs
xargs -P "$j" -I{} sh -c "make -s -k -C $sys/{} >{}.log 2>&1 || { echo 'ltp: not everything in {} builds:'; grep -m3 'error:' {}.log; }" < dirs
make -s -j"$j" -C testcases/kernel/ipc/pipeio
for d in testcases/lib testcases/kernel/ipc/pipeio $(sed "s,^,$sys/," dirs); do make -s -k -C "$d" install DESTDIR="$dest" >/dev/null 2>&1 || true; done
cc -O2 -Wall -Wextra -Wno-format-truncation -o "$dest/opt/ltp/ltprun" "$here/ltprun.c"
cd "$dest/opt/ltp"
find . -type f -perm -100 -exec strip --strip-debug {} + 2>/dev/null || true  # the scripts among them: no matter
rm -f testcases/bin/*_64 testcases/bin/*_16  # on 64-bit the same test again, or none
# runtest/syscalls without what is not there; the group of a test is the directory of its program
for d in $(cat "$work/ltp-full-$VER/dirs"); do
  find "$work/ltp-full-$VER/$sys/$d" -type f -perm -100 | sed "s,.*/,,; s/\$/ $d/"
done | while read -r bin d; do [ ! -e "testcases/bin/$bin" ] || echo "$bin $d"; done > dirs
echo "pipeio pipe" >> dirs
grep -v '^#' "$work/ltp-full-$VER/runtest/syscalls" |
  awk 'FNR == NR { d[$1] = $2; next } NF > 1 && ($2 in d) { print > "list"; print $1, d[$2] > "groups" }' dirs -
rm dirs
n=$(wc -l < list)
cd "$work/ltp-full-$VER/testcases/open_posix_testsuite"
F="-O2 -g0 -w -std=gnu99 -D_GNU_SOURCE -D_POSIX_C_SOURCE=200809L -D_XOPEN_SOURCE=700 -Iinclude"
cc $F -c -o common.o lib/common.c
mkdir -p "$dest/opt/ltp/posix"
find conformance/interfaces -name '*.c' ! -name '*-buildonly.c' ! -path '*/testfrmw/*' | sort -V > all
xargs -P "$j" -I{} sh -c "n=\$(echo {} | sed 's,conformance/interfaces/,,; s,/,_,g; s,\.c\$,,'); \
  cc $F -s -o $dest/opt/ltp/posix/\$n {} common.o 2>/dev/null || echo ltp: posix \$n does not build" < all
sed 's,conformance/interfaces/,,; s,/[^/]*$,,; s,/.*,,' all > dir
sed 's,conformance/interfaces/,,; s,/,_,g; s,\.c$,,' all | paste -d' ' - dir | while read -r name d; do
  [ ! -x "$dest/opt/ltp/posix/$name" ] || { echo "$name /opt/ltp/posix/$name" >> "$dest/opt/ltp/list"; echo "$name posix:$d" >> "$dest/opt/ltp/groups"; }
done
cd "$dest/opt/ltp"
echo "ltp $VER: $n tests, $(($(wc -l < list) - n)) POSIX tests, $(du -sm . | cut -f1) MiB"

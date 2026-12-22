#!/bin/sh
# Builds lxk guest test programs into ROOT/opt/lxtest (unconverted; mkroot.sh converts them with the rest).
# Usage: sh build.sh ROOT   (ROOT = extracted Alpine minirootfs; musl-dev is fetched into a separate sysroot)
set -eu
here=$(cd "$(dirname "$0")" && pwd); root=$1
work=$(sh "$here/../../../../rootfs/sysroot.sh" "$root")
mkdir -p "$root/opt/lxtest"
for c in "$here"/*.c; do
  n=$(basename "$c" .c)
  libs=
  f=$root/usr/lib/fairyland  # gfx/build.sh
  case $n in gles|wlegl) libs="$f/libEGL.so.1 $f/libGLESv2.so.2";; gbm) libs="$f/libgbm.so.1 $f/libEGL.so.1 $f/libGLESv2.so.2";; esac
  if [ "$n" = nopie ]; then  # ET_EXEC, dynamic and static: lxconv rebases them (PT_LX_RELR)
    clang --target=aarch64-linux-musl --sysroot="$work" -O2 -fno-pie -mno-outline-atomics -c -o "$work/$n.o" "$c"
    set -- "$work/usr/lib/crt1.o" "$work/usr/lib/crti.o" "$work/$n.o" -L"$work/usr/lib" -L"$work/lib" -lc "$work/usr/lib/crtn.o"
    ld.lld --dynamic-linker /lib/ld-musl-aarch64.so.1 -o "$root/opt/lxtest/$n" "$@"
    # no aarch64 libgcc for musl's long double helpers (unused here)
    ld.lld -static --unresolved-symbols=ignore-all -o "$root/opt/lxtest/$n-static" "$@"
    gzip -9 -n -c "$root/opt/lxtest/$n" > "$root/opt/lxtest/raw-$n.gz"  # for lxk's on-device conversion
    # 4 KiB-aligned, linked at 0x8000: lxconv cannot convert it, so lxk must refuse to run it (ENOEXEC), not run it raw
    ld.lld -z max-page-size=4096 --image-base=0x8000 --dynamic-linker /lib/ld-musl-aarch64.so.1 -o "$work/badconv" "$@"
    gzip -9 -n -c "$work/badconv" > "$root/opt/lxtest/raw-badconv.gz"
    continue
  fi
  clang --target=aarch64-linux-musl --sysroot="$work" -O2 -fPIE -mno-outline-atomics -c -o "$work/$n.o" "$c"
  ld.lld -pie --dynamic-linker /lib/ld-musl-aarch64.so.1 -z max-page-size=16384 -o "$root/opt/lxtest/$n" \
    "$work/usr/lib/Scrt1.o" "$work/usr/lib/crti.o" "$work/$n.o" $libs -L"$work/usr/lib" -L"$work/lib" -lc "$work/usr/lib/crtn.o"
  # raw-*: kept unconverted (mkroot converts every ELF), so lxk's on-device conversion gets tested
  case $n in raw-*) gzip -9 -n -f "$root/opt/lxtest/$n";; esac
done
echo "guest tests: $(ls "$root/opt/lxtest" | tr '\n' ' ')"

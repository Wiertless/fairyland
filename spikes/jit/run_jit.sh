#!/bin/sh
# lxk JIT mode on the iPad (docs/JIT.md §5 phase 2). Run inside the `dev` toolbox, iPad plugged in + unlocked, DDI
# mounted (`~/.local/opt/pmd3/bin/pymobiledevice3 mounter auto-mount` once per iPad boot):
#   sh spikes/jit/run_jit.sh [--no-install]
# Builds runtime/lxk/test/guest/jit.c (unconverted: lxk converts it on the device at exec), pushes it as
# Documents/lxtest/jit (the app copies it to /opt/lxtest/jit), runs spike JIT (lxk_run with a 64 MiB JIT window) and
# attaches spikes/jit/jitbroker.py to the lxk process when it logs "JIT WAITING who=lxk pid=N" (run_s11.sh does that).
# ROOT: an extracted Alpine aarch64 minirootfs for the musl sysroot (default: rootfs/mkroot.sh's work directory).
set -eu
here=$(cd "$(dirname "$0")" && pwd)
root=${ROOT:-$HOME/.cache/fairyland/mkroot/root}
sys=$(sh "$here/../../rootfs/sysroot.sh" "$root")
out=/tmp/fairyspikes-s11
mkdir -p "$out"
clang --target=aarch64-linux-musl --sysroot="$sys" -O2 -fPIE -mno-outline-atomics -c -o "$out/jit.o" "$here/../../runtime/lxk/test/guest/jit.c"
ld.lld -pie --dynamic-linker /lib/ld-musl-aarch64.so.1 -z max-page-size=16384 -o "$out/jit" "$sys/usr/lib/Scrt1.o" \
	"$sys/usr/lib/crti.o" "$out/jit.o" -L"$sys/usr/lib" -L"$sys/lib" -lc "$sys/usr/lib/crtn.o"
DEVLOOP_PUSH="$out/jit:Documents/lxtest/jit" RUN_ID=JIT RUN_WHO=lxk RUN_DONE='JIT done' exec sh "$here/run_s11.sh" "$@"

#!/bin/sh
# lxconv + harness tests (run in the dev toolbox). Needs clang/lld (aarch64 target) and qemu-aarch64-static.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
root=$here/../../..
out=${TMPDIR:-/tmp}/lxconv-test; mkdir -p "$out"
make -s -C "$here/.." lxconv
make -s -C "$root/runtime/harness" lxharness
lx=$here/../lxconv; h=$root/runtime/harness/lxharness
q=qemu-aarch64-static; [ "$(uname -m)" = aarch64 ] && q=  # native on arm64 hosts
fail=0
clang --target=aarch64-linux-gnu -march=armv8.1-a -nostdlib -static -fuse-ld=lld -o "$out/sites" "$here/sites.S"
"$lx" "$out/sites" "$out/sites.lx"
"$lx" -q "$out/sites" "$out/sites.lx2"; cmp "$out/sites.lx" "$out/sites.lx2" || { echo "FAIL: output not deterministic"; fail=1; }
# Golden: disassembly of the converted fixture for both stub targets (stubs are signed; any change is deliberate).
# Regenerate with UPDATE_GOLDEN=1 after an intended converter change.
# Input is the checked-in golden/sites.elf (assembled once; other clang/lld versions lay it out differently).
if [ "${UPDATE_GOLDEN:-}" = 1 ]; then
  clang --target=aarch64-linux-gnu -march=armv8.1-a -nostdlib -static -fuse-ld=lld -Wl,-z,max-page-size=16384 \
    -o "$here/golden/sites.elf" "$here/sites.S"
fi
for t in linux ios; do
  "$lx" -q -t $t "$here/golden/sites.elf" "$out/sites.$t"
  python3 "$here/stubdis.py" "$out/sites.$t" | sed 's/[[:space:]]*$//' > "$out/sites.$t.txt"
  if [ "${UPDATE_GOLDEN:-}" = 1 ]; then cp "$out/sites.$t.txt" "$here/golden/sites.$t.txt"; fi
  # Compare encodings only (addr: word); mnemonic text differs between LLVM versions.
  norm() { grep -oE '^[0-9a-f]+: [0-9a-f]{8}' "$1"; }
  if norm "$here/golden/sites.$t.txt" > "$out/g.want" && norm "$out/sites.$t.txt" > "$out/g.got" &&
     diff -u "$out/g.want" "$out/g.got" > "$out/golden.diff"; then echo "PASS golden $t"
  else echo "FAIL golden $t:"; head -40 "$out/golden.diff"; fail=1; fi
done
for args in "" "--stomp=50"; do
  if r=$($q "$h" $args "$out/sites.lx" 2>&1); then echo "PASS sites $args: $r"; else echo "FAIL sites $args (exit $?): $r"; fail=1; fi
done
# Negative control: the unconverted binary under stomp must break (proves the stomper works).
if $q "$h" --stomp=50 "$out/sites" >/dev/null 2>&1; then echo "WARN: stomp did not break the unconverted binary"; fi
# x18 renaming: per-function decision (lxconv -v) by symbol prefix, then run (spill paths included) with stomp
clang --target=aarch64-linux-gnu -nostdlib -static -fuse-ld=lld -o "$out/rename" "$here/rename.S"
"$lx" -v "$out/rename" "$out/rename.lx" 2> "$out/rename.log"
llvm-nm "$out/rename" | while read -r a t n; do
  l=$(grep "x18: 0x$(printf %x $((0x$a)))-" "$out/rename.log" || true)
  case $n in
    ren_*) echo "$l" | grep -qE ': ([0-9]+)/\1 webs renamed \(0 spilled\)$' ;;
    spill_*) echo "$l" | grep -qE ' \([1-9][0-9]* spilled\)' ;;
    stub_*|xedge_src) echo "$l" | grep -qE 'stubs' && ! echo "$l" | grep -qE ': [1-9][0-9]*/' ;;
    *) continue ;;
  esac && echo "PASS rename decision $n" || { echo "FAIL rename decision $n: $l"; echo 1 > "$out/rename.fail"; }
done
[ -e "$out/rename.fail" ] && { fail=1; rm -f "$out/rename.fail"; }
for args in "" "--stomp=50"; do
  if r=$($q "$h" $args "$out/rename.lx" 2>&1); then echo "PASS rename $args: $r" | head -1; else echo "FAIL rename $args (exit $?): $r"; fail=1; fi
done
# a constant table inside .text of a stripped binary (no $d): no word of it may be rewritten, real code still is
clang --target=aarch64-linux-gnu -nostdlib -static -fuse-ld=lld -o "$out/table" "$here/table.S"
llvm-strip -o "$out/table.stripped" "$out/table"
"$lx" -q "$out/table.stripped" "$out/table.lx"
if r=$($q "$h" --stomp=50 "$out/table.lx" 2>&1); then echo "PASS table: $r"; else echo "FAIL table (exit $?): $r"; fail=1; fi
# sp alignment: stubs at sites where sp % 16 is known non-zero realign sp around their pushes (Darwin faults
# sp-based accesses otherwise; qemu doesn't, so check the emitted words, then run for the results)
clang --target=aarch64-linux-gnu -nostdlib -static -fuse-ld=lld -o "$out/spalign" "$here/spalign.S"
"$lx" -v -t ios "$out/spalign" "$out/spalign.ios" 2> "$out/spalign.log"
"$lx" -q "$out/spalign" "$out/spalign.lx"
llvm-nm "$out/spalign" | grep -E ' (realign|keep)_' | while read -r a t n; do
  case $n in realign_*) k=${n#realign_}; k=${k%%_*}; grep -q "sp: 0x$(printf %x $((0x$a))): stub realigns sp by $k\$" "$out/spalign.log" || echo "FAIL spalign log $n";;
             *) ! grep -q "sp: 0x$(printf %x $((0x$a))):" "$out/spalign.log" || echo "FAIL spalign log $n";; esac
  for f in "$out/spalign.ios" "$out/spalign.lx"; do echo "$a $n $f"; done
done | python3 -c '
import struct, sys
fail = 0
for line in sys.stdin:
    if line.startswith("FAIL"): print(line.strip()); fail = 1; continue
    a, n, path = line.split(); a = int(a, 16)
    o = open(path.rsplit(".", 1)[0], "rb").read()  # lxconv rebases an ET_EXEC to 0: by its lowest page
    if o[16] == 2:
        ophoff, = struct.unpack_from("<Q", o, 32); ophnum, = struct.unpack_from("<H", o, 56)
        a -= min(v for t, _, _, v, *_ in (struct.unpack_from("<IIQQQQQQ", o, ophoff + 56 * i) for i in range(ophnum)) if t == 1) & ~0x3fff
    f = open(path, "rb").read()
    phoff, = struct.unpack_from("<Q", f, 32); phnum, = struct.unpack_from("<H", f, 56)
    ph = [struct.unpack_from("<IIQQQQQQ", f, phoff + 56 * i) for i in range(phnum)]
    def word(va):
        for p in ph:
            if p[0] == 1 and p[3] <= va < p[3] + p[5]: return struct.unpack_from("<I", f, p[2] + va - p[3])[0]
    def btgt(va, w): return va + (((w & 0x3ffffff) ^ 0x2000000) - 0x2000000) * 4
    w = word(a)
    ok = w >> 26 == 5
    if ok:
        s = btgt(a, w); first = word(s)
        k = int(n.split("_")[1]) if n.startswith("realign_") else 0
        if k:  # opens with sub sp, sp, #k; the word before the branch back to a+4 is add sp, sp, #k
            ok = first == 0xD10003FF | k << 10
            i = s
            while ok and not (word(i) >> 26 == 5 and btgt(i, word(i)) == a + 4): i += 4
            ok = ok and word(i - 4) == 0x910003FF | k << 10
        else:
            ok = first & 0xFFC003FF != 0xD10003FF
    print(("PASS" if ok else "FAIL") + f" spalign stub {n} ({path.rsplit(".", 1)[1]})")
    fail |= not ok
sys.exit(fail)' || fail=1
# keep_* sites leave sp unaligned for lxk's SIGBUS fallback (signal.c sp_align_fixup); the harness has none, and
# real arm64 hardware (unlike qemu) faults on them
if [ "$(uname -m)" = aarch64 ] && [ -z "$q" ]; then echo "SKIP spalign run (native arm64: needs lxk's sp fixup)"
elif r=$($q "$h" --stomp=50 "$out/spalign.lx" 2>&1); then echo "PASS spalign run: $r" | head -1; else echo "FAIL spalign run (exit $?): $r"; fail=1; fi
# Syscalls leave memory below the guest sp alone (stubs save at sp - LX_STUB_SP): markers + Go's clone pattern
clang --target=aarch64-linux-gnu -O2 -ffreestanding -fno-stack-protector -nostdlib -static -fuse-ld=lld -Wl,-e,main \
  -o "$out/redzone" "$root/runtime/lxk/test/guest/redzone.c"
"$lx" -q "$out/redzone" "$out/redzone.lx"
# No --stomp: the stomp signal's frame lands below the guest sp (as any Linux signal without sigaltstack would)
if r=$($q "$h" "$out/redzone.lx" 2>&1) && [ "$r" = "redzone ok" ]; then echo "PASS redzone"
else echo "FAIL redzone: $r"; fail=1; fi
# JIT mode's interpreter (runtime/lxk/jitemu.c) against the CPU: random instructions, jitemu vs native
clang --target=aarch64-linux-gnu -O2 -ffreestanding -fno-stack-protector -nostdlib -static -fuse-ld=lld -Wl,-e,main \
  -o "$out/jitemu" "$root/runtime/lxk/test/jitemu.c" "$root/runtime/lxk/jitemu.c"
if r=$($q "$out/jitemu" 2>&1) && printf '%s\n' "$r" | grep -q '^jitemu ok'; then echo "PASS $(printf '%s\n' "$r" | tail -1)"
else echo "FAIL jitemu:"; printf '%s\n' "$r" | head -20; fail=1; fi
# SVE (harness only)
clang --target=aarch64-linux-gnu -nostdlib -static -fuse-ld=lld -o "$out/sve" "$here/sve.S"
"$lx" -q "$out/sve" "$out/sve.lx"
if $q "$h" --stomp=50 "$out/sve.lx" >/dev/null 2>&1; then echo "PASS sve"; else echo "FAIL sve"; fail=1; fi
# $d in a non-code section (.tdata) must not hide code from the scan
clang --target=aarch64-linux-gnu -nostdlib -static -fuse-ld=lld -o "$out/tdata" "$here/tdata.S"
if "$lx" "$out/tdata" "$out/tdata.lx" 2>&1 | grep -q "svc 1,"; then echo "PASS tdata"; else echo "FAIL tdata: svc not found"; fail=1; fi
# Far sites (> 128 MiB from the stubs) via islands
clang --target=aarch64-linux-gnu -nostdlib -static -fuse-ld=lld -o "$out/far" "$here/far.S"
"$lx" "$out/far" "$out/far.lx" 2>&1 | sed 's/^/  /'
if $q "$h" --stomp=50 "$out/far.lx" >/dev/null 2>&1; then echo "PASS far (islands)"; else echo "FAIL far (islands)"; fail=1; fi
rm -f "$out/far" "$out/far.lx"
# Huge bss (libscudo): stubs go in the gap after the code, not after the bss (no islands there)
clang --target=aarch64-linux-gnu -nostdlib -static -fuse-ld=lld -o "$out/bigbss" "$here/bigbss.S"
if "$lx" -q "$out/bigbss" "$out/bigbss.lx" && [ $(wc -c < "$out/bigbss.lx") -lt 1048576 ] &&
   $q "$h" --stomp=50 "$out/bigbss.lx" >/dev/null 2>&1; then echo "PASS bigbss"; else echo "FAIL bigbss"; fail=1; fi
rm -f "$out/bigbss" "$out/bigbss.lx"
# Strategy A' wrapper: sign with a throwaway key, verify CMS + page hashes + Mach-O shape, run it
openssl req -x509 -newkey rsa:2048 -nodes -days 1 -keyout "$out/key.pem" -outform DER -out "$out/cert.der" \
	-subj "/CN=Apple Development: Test/OU=TEAMID1234/O=Test/C=US" 2>/dev/null
"$lx" wrap -K "$out/key.pem" -c "$out/cert.der" "$out/sites.lx" "$out/sites.w"
"$lx" wrap -K "$out/key.pem" -c "$out/cert.der" "$out/sites.lx" "$out/sites.w2"
cmp "$out/sites.w" "$out/sites.w2" || { echo "FAIL: wrap not deterministic"; fail=1; }
if python3 "$here/csverify.py" "$out/sites.w" "$out/sites.lx" "$out" && \
   openssl cms -verify -binary -inform DER -in "$out/cms.der" -content "$out/cd.bin" -noverify -out /dev/null 2>/dev/null && \
   llvm-objdump --macho --private-headers "$out/sites.w" | grep -q LC_CODE_SIGNATURE && \
   r=$($q "$h" --stomp=50 "$out/sites.w" 2>&1); then echo "PASS wrap: $r" | head -1; else echo "FAIL wrap"; fail=1; fi
# ET_EXEC rebasing: non-PIE programs (runtime/lxk/test/guest/nopie.c) become ET_DYN at 0 plus PT_LX_RELR; the
# harness loads them at its own base. Output must match the unconverted program. Needs a musl sysroot
# (runtime/lxk/test/guest/build.sh makes one; LXSYSROOT overrides).
sr=${LXSYSROOT:-$HOME/.cache/fairyland/mkroot/sysroot}
if [ -f "$sr/usr/lib/crt1.o" ] && [ -f "$sr/lib/ld-musl-aarch64.so.1" ]; then
  g=$root/runtime/lxk/test/guest/nopie.c
  clang --target=aarch64-linux-musl --sysroot="$sr" -O2 -fno-pie -mno-outline-atomics -c -o "$out/nopie.o" "$g"
  crt="$sr/usr/lib/crt1.o $sr/usr/lib/crti.o $out/nopie.o"; lib="-L$sr/usr/lib -lc $sr/usr/lib/crtn.o"
  ld.lld --dynamic-linker /lib/ld-musl-aarch64.so.1 -o "$out/nopie" $crt $lib
  # static: no aarch64 libgcc for musl's long double helpers (unused here)
  st="-static --unresolved-symbols=ignore-all"
  ld.lld $st -o "$out/nopie-static" $crt $lib
  ld.lld $st --emit-relocs -o "$out/nopie-er" $crt $lib
  ld.lld $st --no-rosegment -T "$here/split.ld" -o "$out/nopie-front" $crt $lib
  ld.lld $st --no-rosegment -T "$here/back.ld" -o "$out/nopie-back" $crt $lib
  mkdir -p "$out/nroot/lib"; "$lx" -q "$sr/lib/ld-musl-aarch64.so.1" "$out/nroot/lib/ld-musl-aarch64.so.1"
  for n in nopie nopie-static nopie-er nopie-front nopie-back; do
    "$lx" -v "$out/$n" "$out/$n.lx" 2> "$out/$n.log" || { echo "FAIL $n: convert: $(grep rebase "$out/$n.log" | tail -1)"; fail=1; continue; }
    python3 -c 'import struct, sys; f = open(sys.argv[1], "rb").read(); o, = struct.unpack_from("<Q", f, 32)
sys.exit(not (f[16] == 3 and any(struct.unpack_from("<I", f, o + 56 * i)[0] == 0x6c780001 for i in range(f[56]))))' "$out/$n.lx" ||
      { echo "FAIL $n: not ET_DYN with PT_LX_RELR"; fail=1; continue; }
    $q -L "$sr" "$out/$n" > "$out/$n.want" 2>&1 || true
    for args in "" "--stomp=50"; do
      $q -L "$out/nroot" "$h" $args "$out/$n.lx" > "$out/$n.got" 2> "$out/$n.err" || true  # stderr: stomp counts
      if grep -q '^nopie ok$' "$out/$n.want" && diff "$out/$n.want" "$out/$n.got" > /dev/null; then echo "PASS $n $args"
      else echo "FAIL $n $args:"; diff "$out/$n.want" "$out/$n.got" | head -10; head -3 "$out/$n.err"; fail=1; fi
    done
  done
  # with --emit-relocs the scan is checked against the linker's relocations
  if grep -q 'scan vs relocations: [0-9]* pointers, 0 false positives, 0 missed' "$out/nopie-er.log"; then echo "PASS nopie scan = relocations"
  else echo "FAIL nopie scan vs relocations: $(grep 'scan vs' "$out/nopie-er.log")"; fail=1; fi
  # .rodata sharing a page with code: refused (signed code pages can't be relocated)
  ld.lld $st --no-rosegment -o "$out/nopie-rx" $crt $lib
  if "$lx" -q "$out/nopie-rx" "$out/nopie-rx.lx" 2>/dev/null; then echo "FAIL nopie-rx: converted"; fail=1; else echo "PASS nopie-rx refused"; fi
else echo "WARN: no musl sysroot at $sr: ET_EXEC rebasing tests skipped"; fi
# non-PIE Go executable (no relocations): refused with a hint, never rebased by the scan
clang --target=aarch64-linux-gnu -nostdlib -static -fuse-ld=lld -o "$out/gonopie" "$here/gonopie.S"
if ! "$lx" "$out/gonopie" "$out/gonopie.lx" 2>&1 | grep -q "buildmode=pie"; then echo "FAIL gonopie: not refused"; fail=1
elif [ -e "$out/gonopie.lx" ]; then echo "FAIL gonopie: output written"; fail=1; else echo "PASS gonopie refused"; fi
for b in "$@"; do  # extra static binaries: run.sh /path/to/busybox.static ...
  n=$(basename "$b"); n=${n%.static}; "$lx" -q "$b" "$out/$n"
  for args in "" "--stomp"; do
    if r=$($q "$h" $args "$out/$n" $([ "$n" = busybox ] && echo "echo hello" || echo --version) 2>&1); then echo "PASS $(basename "$b") $args: $r"; else echo "FAIL $(basename "$b") $args: $r"; fail=1; fi
  done
done
exit $fail

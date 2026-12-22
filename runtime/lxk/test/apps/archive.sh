# tar + gzip/xz/zstd round trips: contents, modes, symlinks, hard links
. "$(dirname "$0")/lib.sh"
mkdir -p src/sub
seq 300000 > src/seq; dd if=/dev/urandom of=src/sub/rand bs=1M count=4 2>/dev/null
echo x > src/sub/x; chmod 751 src/sub/x; ln -s sub/x src/link; ln src/seq src/hard
long=src/$(printf 'n%.0s' $(seq 150)); echo long > "$long"
rt() {  # rt TAR_FLAG FILE
  tar $1 -cf "$2" src && mkdir "out$2" && tar -C "out$2" -xf "$2" && diff -r src "out$2/src" &&
  echo "$(stat -c '%a' "out$2/src/sub/x") $(readlink "out$2/src/link") $(stat -c %h "out$2/src/hard")"
}
for f in -z:a.tar.gz -J:a.tar.xz --zstd:a.tar.zst; do is "tar ${f%:*}" '751 sub/x 2' rt "${f%:*}" "${f#*:}"; done
pz() { $1 -c src/seq > c && $1 -dc c | cmp - src/seq && echo ok; }
is gzip ok pz gzip
is 'xz -T4' ok pz 'xz -T4 --block-size=256KiB'
is 'zstd -T4' ok pz 'zstd -q -T4'
is busybox-tar '751' sh -c 'mkdir bb && gzip -dc a.tar.gz | busybox tar -C bb -xf - && stat -c %a bb/src/sub/x'
finish

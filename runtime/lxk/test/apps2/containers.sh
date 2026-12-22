# flatpak and podman: no namespaces by design. What needs none works; running a container fails with a message,
# without hanging or crashing (the message is printed: that is what this records)
. "$(dirname "$0")/lib2.sh"
is podman-version ok sh -c 'timeout 60 podman --version | grep -q "^podman version" && echo ok'
is flatpak-version ok sh -c 'timeout 60 flatpak --version | grep -q "^Flatpak" && echo ok'
chk flatpak-list timeout 60 flatpak list
# fails NAME CMD...: recorded; a timeout or a crash is a failure
fails_cleanly() {
  n=$1; shift; echo "RUN  $n"
  timeout 90 "$@" >"$n.out" 2>&1; rc=$?
  echo "  $n: rc $rc"; tail -5 "$n.out" | sed 's/^/  says: /'
  if [ $rc != 124 ] && [ $rc -lt 128 ] && ! grep -qiE 'segmentation|panic:' "$n.out"; then ok "$n"; else bad "$n (rc $rc)"; fi
}
mkdir -p r/bin r/lib; cp /bin/busybox r/bin/; cp /lib/ld-musl-*.so.1 r/lib/
fails_cleanly podman-info podman --root "$D/store" --runroot "$D/run" info
fails_cleanly podman-run podman --root "$D/store" --runroot "$D/run" run --rm --rootfs "$D/r" /bin/busybox true
fails_cleanly flatpak-run flatpak run org.example.Missing
fails_cleanly bwrap bwrap --ro-bind / / true
fails_cleanly unshare unshare -m true
finish

#!/bin/sh
# Builds a converted Alpine aarch64 minirootfs for lxk: fetch (pinned, sha256-checked), extract, convert every
# aarch64 ET_EXEC/ET_DYN in place with `lxconv -t ios`, tar the result (symlinks preserved).
# Usage: sh rootfs/mkroot.sh OUT.tar   (needs tools/lxconv/lxconv built, clang, ld.lld, python3; work dir $FAIRY_WORK
# or ~/.cache/fairyland)
set -eu
VER=3.25.0
SHA=d5b86450b26f7c28fd3a9384615e5b7054d1fb16addcabd8444478598dfb7672
here=$(cd "$(dirname "$0")" && pwd); lx=$here/../tools/lxconv/lxconv
out=$(realpath -m "$1"); work=${FAIRY_WORK:-$HOME/.cache/fairyland}/mkroot
tgz=$work/alpine-minirootfs-$VER-aarch64.tar.gz
mkdir -p "$work"
[ -f "$tgz" ] || curl -fsSL -o "$tgz" "https://dl-cdn.alpinelinux.org/alpine/v${VER%.*}/releases/aarch64/alpine-minirootfs-$VER-aarch64.tar.gz"
echo "$SHA  $tgz" | sha256sum -c - >/dev/null
rm -rf "$work/root" && mkdir "$work/root"
tar -xzf "$tgz" -C "$work/root" --no-same-owner
sh "$here/../gfx/build.sh" "$work/root"  # GL/EGL thunks -> /usr/lib/fairyland (before the tests: gles links them)
[ "${FAIRY_TESTS:-}" = 1 ] && sh "$here/../runtime/lxk/test/guest/build.sh" "$work/root"
# FAIRY_PKGS="pkg ...": install aarch64 packages from the pinned release's repositories with an x86_64 Alpine apk
# (docker; package scripts are skipped: they would run aarch64 code). FAIRY_SCRIPTS=1: with an aarch64 Alpine instead,
# running the scripts (users, groups, applet links); needs an aarch64 host. Converted below like everything else.
if [ -n "${FAIRY_PKGS:-}" ]; then
  apk_opts="--arch aarch64 --no-scripts"; platform=; pre=
  # apk runs scripts in a mount namespace and without root's right to write other users' files
  [ "${FAIRY_SCRIPTS:-}" = 1 ] && { apk_opts=; platform="--platform linux/arm64 --privileged"; pre="chown -R 0:0 /mnt &&"; }
  docker run --rm $platform -v "$work/root:/mnt" "${ALPINE_IMAGE:-public.ecr.aws/docker/library/alpine}:${VER%.*}" sh -c "$pre apk --root /mnt $apk_opts \
    --keys-dir /mnt/etc/apk/keys --repositories-file /mnt/etc/apk/repositories --no-cache add $FAIRY_PKGS \
    && find /mnt/dev -type f -delete && chown -R $(id -u):$(id -g) /mnt"
fi
cp -R "$here/overlay/." "$work/root/"  # fairyland's own files (startdesktop, labwc autostart, ld-musl path)
n=0
find "$work/root" -type f -size +64c | while read -r f; do
  # aarch64 (183 = 0xb7) ET_EXEC/ET_DYN only
  h=$(od -An -tx1 -N20 "$f" | tr -d ' \n')
  case $h in 7f454c46*) ;; *) continue;; esac
  t=$(echo "$h" | cut -c33-34); m=$(echo "$h" | cut -c37-38)
  [ "$m" = b7 ] && { [ "$t" = 02 ] || [ "$t" = 03 ]; } || continue
  "$lx" -q -t ios "$f" "$f.lx" && mv "$f.lx" "$f" && chmod 755 "$f"
  n=$((n + 1)); echo "converted ${f#$work/root}"
done | tail -n 3
tar -cf "$out" -C "$work/root" .
echo "rootfs: $out"

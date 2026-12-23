#!/bin/sh
# Builds a converted Alpine aarch64 minirootfs for lxk: fetch (pinned, sha256-checked), extract, convert every
# aarch64 ET_EXEC/ET_DYN in place with `lxconv -t ios`, tar the result (symlinks preserved) with the guest's owners,
# modes, set-id and sticky bits (mktar.py). No root needed here; FAIRY_PKGS needs docker or podman ($FAIRY_ENGINE).
# Usage: sh rootfs/mkroot.sh OUT.tar   (needs tools/lxconv/lxconv built, clang, ld.lld, python3; work dir $FAIRY_WORK
# or ~/.cache/fairyland)
set -eu
umask 022  # what this script makes is readable by every guest user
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
# (in a container; package scripts are skipped: they would run aarch64 code, so users and groups that they make are
# missing and their files stay root's). FAIRY_SCRIPTS=1: with an aarch64 Alpine instead,
# running the scripts (users, groups, applet links); needs an aarch64 host. Converted below like everything else.
manifest=
if [ -n "${FAIRY_PKGS:-}" ]; then
  apk_opts="--arch aarch64 --no-scripts"; platform=
  # apk runs scripts in a mount namespace
  [ "${FAIRY_SCRIPTS:-}" = 1 ] && { apk_opts=; platform="--platform linux/arm64 --privileged"; }
  engine=${FAIRY_ENGINE:-$(command -v docker || command -v podman)} || { echo "FAIRY_PKGS needs docker or podman" >&2; exit 1; }
  manifest=$work/manifest
  # registries limit how much one address may pull, and CI's addresses are shared: ask several, more than once
  img=
  for try in 1 2 3 4; do
    for r in ${ALPINE_IMAGE:-public.ecr.aws/docker/library/alpine mirror.gcr.io/library/alpine docker.io/library/alpine}; do
      if $engine image inspect "$r:${VER%.*}" >/dev/null 2>&1 || $engine pull -q ${platform%--privileged} "$r:${VER%.*}" >/dev/null 2>&1; then
        img=$r:${VER%.*}; break 2
      fi
    done
    echo "no registry gave the image, attempt $try" >&2; sleep $((try * 20))
  done
  [ -n "$img" ] || exit 1
  # The container's root extracts the minirootfs again (owners as packaged) and installs; the owners and modes are
  # listed, then the tree goes back to whoever it was here (a rootless engine shows that user as 0), readable.
  $engine run --rm $platform --security-opt label=disable -v "$work/root:/mnt" -v "$tgz:/base.tar.gz:ro" -v "$work:/out" \
    "$img" sh -c "set -e
      owner=\$(stat -c %u:%g /mnt)
      trap 'chown -R '\$owner' /mnt' EXIT
      chown -R 0:0 /mnt
      tar -xzpf /base.tar.gz -C /mnt
      apk --root /mnt $apk_opts --keys-dir /mnt/etc/apk/keys --repositories-file /mnt/etc/apk/repositories \
        --no-cache add $FAIRY_PKGS
      find /mnt/dev -type f -delete
      cd /mnt && find . -exec stat -c '%u %g %a %n' {} + > /out/manifest
      find . ! -type l -exec chmod u+rw {} +
      find . -type d -exec chmod u+x {} +
      chown \$owner /out/manifest"
fi
# FAIRY_EXTRA=DIR: a tree of unconverted files to put in too (the LTP build: runtime/lxk/test/ltp/build.sh)
[ -n "${FAIRY_EXTRA:-}" ] && cp -R "$FAIRY_EXTRA/." "$work/root/"
cp -R "$here/overlay/." "$work/root/"  # fairyland's own files (startdesktop, labwc autostart, ld-musl path)
n=0
find "$work/root" -type f -size +64c | while read -r f; do
  # aarch64 (183 = 0xb7) ET_EXEC/ET_DYN only
  h=$(od -An -tx1 -N20 "$f" | tr -d ' \n')
  case $h in 7f454c46*) ;; *) continue;; esac
  t=$(echo "$h" | cut -c33-34); m=$(echo "$h" | cut -c37-38)
  [ "$m" = b7 ] && { [ "$t" = 02 ] || [ "$t" = 03 ]; } || continue
  "$lx" -q -t ios "$f" "$f.lx" && mv "$f.lx" "$f" && chmod 755 "$f"  # the tar's mode is mktar.py's
  n=$((n + 1)); echo "converted ${f#$work/root}"
done | tail -n 3
python3 -I "$here/mktar.py" "$work/root" "$out" "$tgz" $manifest
echo "rootfs: $out"

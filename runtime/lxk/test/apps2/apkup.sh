# apk on a second root (a copy to break): install, upgrade --available, fix a damaged package, chroot into it, del
. "$(dirname "$0")/lib2.sh"
a() { timeout 300 apk --root "$D/r" --keys-dir /etc/apk/keys --repositories-file /etc/apk/repositories --no-cache "$@"; }
chk create a --initdb add alpine-baselayout alpine-release busybox apk-tools jq
chk upgrade a upgrade --available
rm r/usr/bin/jq
chk fix a fix jq
is fixed ok sh -c '[ -x r/usr/bin/jq ] && echo ok'
is chroot 'in-root 3.25' sh -c 'echo in-root > r/mark; chroot r /bin/sh -c "cat /mark; cut -d. -f1,2 /etc/alpine-release" | tr "\n" " " | sed "s/ $//"'
is del ok sh -c 'apk --root r --repositories-file /dev/null del jq >del.log 2>&1; [ ! -e r/usr/bin/jq ] && echo ok || cat del.log'
finish

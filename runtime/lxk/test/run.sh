#!/bin/sh
# lxk smoke test on a Mac (arm64): runs converted Alpine busybox through lxk. Usage: sh test/run.sh ROOT.tar
set -u
here=$(cd "$(dirname "$0")" && pwd); run=$here/lxkrun
tar=${1:?usage: run.sh ROOT.tar}
w=$(mktemp -d); mkdir "$w/root"; tar -xf "$tar" -C "$w/root"
fail=0
t() {  # t WANT CMD...  (WANT: grep -E pattern on stdout)
  want=$1; shift
  got=$("$run" "$w/root" "$w/cache" "$@" 2>"$w/err"); rc=$?
  if [ $rc = 0 ] && printf '%s\n' "$got" | grep -qE "$want"; then echo "PASS $*"
  else echo "FAIL $* (rc $rc)"; printf '%s\n' "$got" | head -5; tail -20 "$w/err"; fail=1; fi
}
t '^hello lxk$'            /bin/busybox echo hello lxk
t '^Linux fairyland .*aarch64' /bin/uname -a
t '^3\.25'                 /bin/cat /etc/alpine-release
t 'alpine-release'         /bin/ls /etc
t 'root.*passwd'           /bin/ls -l /etc/passwd
t '^42$'                   /bin/sh -c 'echo $((6*7))'
t '^[0-9]+ /etc/passwd$'   /bin/wc -l /etc/passwd
t '^/etc$'                 /bin/sh -c 'cd /etc && pwd'
t 'NAME="Alpine Linux"'    /bin/grep NAME /etc/os-release
t '^3$'                    /bin/sh -c 'mkdir -p /tmp/x && echo a > /tmp/x/f && echo b >> /tmp/x/f && echo c >> /tmp/x/f && wc -l < /tmp/x/f'
[ $fail = 0 ] && echo "lxk: all passed"
rm -rf "$w"
exit $fail

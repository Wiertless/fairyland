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
t 'root +root.*passwd'           /bin/ls -l /etc/passwd
t '^42$'                   /bin/sh -c 'echo $((6*7))'
t '^[0-9]+ /etc/passwd$'   /usr/bin/wc -l /etc/passwd
t '^/etc$'                 /bin/sh -c 'cd /etc && pwd'
t 'NAME="Alpine Linux"'    /bin/grep NAME /etc/os-release
t '^$'                     /bin/mkdir -p /tmp/x
t '^a b c$'                /bin/sh -c 'echo a > /tmp/x/f; echo b >> /tmp/x/f; echo c >> /tmp/x/f; set --; while read l; do set -- "$@" $l; done < /tmp/x/f; echo "$@"'
t '^f$'                    /bin/ls /tmp/x
# no fork/exec yet (later M2 step): pipelines and external commands from sh are not tested
t '^threads ok 160000 rounds 1000 timedwait ETIMEDOUT$' /opt/lxtest/threads
t '^signals ok$'           /opt/lxtest/signals
t 'CPU implementer.: 0x61' /bin/cat /proc/cpuinfo
t '^Mem:'                  /usr/bin/free -m
t '^execd$'                /bin/sh -c 'exec /bin/echo execd'
[ $fail = 0 ] && echo "lxk: all passed"
rm -rf "$w"
exit $fail

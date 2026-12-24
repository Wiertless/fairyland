#!/bin/sh
# lxk smoke test on a Mac (arm64): runs converted Alpine busybox through lxk. Usage: sh test/run.sh ROOT.tar
set -u
here=$(cd "$(dirname "$0")" && pwd); run=$here/lxkrun
tar=${1:?usage: run.sh ROOT.tar}
w=$(mktemp -d); mkdir "$w/root"; "$run" --untar "$tar" "$w/root" || exit 1  # the app's importer: owners, set-id
fail=0
# limited CMD...: CMD with stdout in $got, stderr in $w/err; after 60 s its whole process group is killed (macOS has
# no timeout(1)) and rc is 124. Output goes to a file: with $(...) a leftover guest process would hold the pipe open.
limited() {
  perl -e '$p = fork; if (!$p) { setpgrp(0, 0); exec @ARGV; exit 127 }
    $SIG{ALRM} = sub { kill "KILL", -$p; waitpid($p, 0); exit 124 };
    alarm 60; waitpid($p, 0); exit($? & 127 ? 128 + ($? & 127) : $? >> 8)' "$@" >"$w/out" 2>"$w/err"; rc=$?
  [ $rc = 124 ] && { echo "TIMEOUT: $*" | cut -c1-200; pkill -9 -f lxkrun 2>/dev/null; }
  got=$(cat "$w/out")
}
t() {  # t WANT CMD...  (WANT: grep -E pattern on stdout)
  want=$1; shift
  limited "$run" "$w/root" "$w/cache" "$@"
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
t '^pifutex ok$'           /opt/lxtest/pifutex
t '^signals ok$'           /opt/lxtest/signals
t '^mem ok$'             /opt/lxtest/mem
t '^signals2 ok$'          /opt/lxtest/signals2
t '^sigrace ok$'           /opt/lxtest/sigrace
t '^extra ok$'           /opt/lxtest/extra
t '^extra2 ok$'          /opt/lxtest/extra2
t '^darwin ok$'          /opt/lxtest/darwin
t '^net ok$'               /opt/lxtest/net
t '^seqpacket ok$'         /opt/lxtest/seqpacket
t '^dontwait ok$'          /opt/lxtest/dontwait
t '^scmsock ok$'           /opt/lxtest/scmsock
t '^backlog ok$'           /opt/lxtest/backlog
t '^netopts ok$'           /opt/lxtest/netopts
t '^pty ok$'               /opt/lxtest/pty
t '^ptyhup ok$'            /opt/lxtest/ptyhup
t '^ttymodes ok$'          /opt/lxtest/ttymodes
t '^suspend ok$'           /opt/lxtest/suspend
t '^drm ok '               /opt/lxtest/drm
t '^input ok$'             /opt/lxtest/input
t '^snd ok$'               /opt/lxtest/snd
t '^events ok$'            /opt/lxtest/events
t '^epoll2 ok$'            /opt/lxtest/epoll2
t '^inotify ok$'           /opt/lxtest/inotify
t '^inotify2 ok$'          /opt/lxtest/inotify2
t '^spalign ok$'           /opt/lxtest/spalign
t '^faults ok$'            /opt/lxtest/faults
t '^redzone ok$'           /opt/lxtest/redzone
t '^oldstub ok$'           /opt/lxtest/oldstub
t '^vdso ok$'              /opt/lxtest/vdso
# JIT mode (docs/JIT.md): off by default (anonymous PROT_EXEC -> EACCES); LXK_JIT=MiB gives the process a JIT window
t '^jit off$'              /opt/lxtest/jit
export LXK_JIT=16; t '^jit ok$' /opt/lxtest/jit; unset LXK_JIT
printf '%s\n' "$got" | grep '^jit bench'  # emit/memcpy cost and lxk's faults/stores (informational)
# LuaJIT with its JIT (CI's FAIRY_PKGS): mcode mmap'd RW near libluajit, mprotect RX per trace; traces must compile
# and give the interpreter's result. LxkJit: lxk's store emulation counters (informational)
if [ -x "$w/root/usr/bin/luajit" ]; then
  lj='local s = 0 for i = 1, 1e7 do s = s + i % 7 end
local n = 0 while require("jit.util").traceinfo(n + 1) do n = n + 1 end
print("luajit", s, jit.status() and "on" or "off", "traces", n)
local f = io.open("/proc/self/status") for l in f:lines() do if l:match("^LxkJit") then print(l) end end'
  t '^luajit[[:space:]]+29999997[[:space:]]+off[[:space:]]+traces[[:space:]]+0$' /usr/bin/luajit -joff -e "$lj"
  export LXK_JIT=32; t '^luajit[[:space:]]+29999997[[:space:]]+on[[:space:]]+traces[[:space:]]+[1-9]' /usr/bin/luajit -e "$lj"; unset LXK_JIT
  printf '%s\n' "$got" | grep '^LxkJit'
else echo "SKIP luajit (not in rootfs)"; fi
# GL/EGL thunks -> host ANGLE (macOS build in $LXK_ANGLE, see lxkrun.c); skipped without it
if [ -n "${LXK_ANGLE:-}" ]; then t '^gles ok' /opt/lxtest/gles; printf '%s\n' "$got" | head -1
  t '^gbm ok' /opt/lxtest/gbm; printf '%s\n' "$got" | head -1  # GPU <-> dma-buf zero-copy (gbm + EGL dma-buf import)
else echo "SKIP gles, gbm (no LXK_ANGLE)"; fi
t '^nopie ok$'             /opt/lxtest/nopie
t '^nopie ok$'             /opt/lxtest/nopie-static
t '^nopie ok$'             /bin/sh -c 'gunzip -c /opt/lxtest/raw-nopie.gz > /tmp/raw-nopie && chmod +x /tmp/raw-nopie && /tmp/raw-nopie'
t '^script /tmp/s.sh arg$' /bin/sh -c 'printf "#!/bin/sh -e\necho script \$0 \$1\n" > /tmp/s.sh; chmod +x /tmp/s.sh; env /tmp/s.sh arg'
t '^x18 42 svc ok$'      /bin/sh -c 'gunzip -c /opt/lxtest/raw-conv.gz > /tmp/raw-conv && chmod +x /tmp/raw-conv && /tmp/raw-conv'
# unconvertible ELF: exec fails with ENOEXEC (twice: the second time from the cached "failed" mark), and ld.so
# refuses it too (its PROT_EXEC mmap fails) instead of running unconverted code
bc='gunzip -c /opt/lxtest/raw-badconv.gz > /tmp/badconv && chmod +x /tmp/badconv'
t '^126 126 Exec format error$' /bin/sh -c "$bc; env /tmp/badconv 2>/tmp/e1; a=\$?; env /tmp/badconv 2>/dev/null; echo \$a \$? \$(grep -o 'Exec format error' /tmp/e1)"
t '^ldso rc=1$'           /bin/sh -c "$bc; /lib/ld-musl-aarch64.so.1 /tmp/badconv 2>/dev/null; echo ldso rc=\$?"
t '^apk-tools '           /sbin/apk --version
t '^Example Domain$'      /bin/sh -c 'wget -q -O - http://example.com/ | grep -o "Example Domain" | head -1'
t 'CPU implementer.: 0x61' /bin/cat /proc/cpuinfo
t '^Mem:'                  /usr/bin/free -m
t '^execd$'                /bin/sh -c 'exec /bin/echo execd'
# processes: fork (a new host process), exec in the child, wait4 status, pipes between processes
t 'forked'           /bin/sh -c '/bin/echo forked'
t '^rc=3$'           /bin/sh -c '/bin/sh -c "exit 3"; echo rc=$?'
t '^sub=hi$'         /bin/sh -c 'x=$(/bin/echo hi); echo sub=$x'
t '^[0-9]+$'         /bin/sh -c 'ls /etc | wc -l'
t '^b$'              /bin/sh -c 'printf "a\nb\n" | grep b | cat'
t '^ok 1 2$'         /bin/sh -c '(echo ok; echo 1) | (read a; read b; echo $a $b 2)'
t '^killed=143$'     /bin/sh -c 'sleep 30 & kill $!; wait $!; echo killed=$?'
t '^forkmem ok$'     /opt/lxtest/forkmem
t '^timers ok$'      /opt/lxtest/timers
t '^restart ok$'     /opt/lxtest/restart
t '^cputime ok$'     /opt/lxtest/cputime
t '^cputimers ok$'   /opt/lxtest/cputimers
t '^madvise ok$'     /opt/lxtest/madvise
t '^sigweb ok$'      /opt/lxtest/sigweb
t '^epollfork ok$'   /opt/lxtest/epollfork
t '^creds ok$'       /opt/lxtest/creds
t '^prctl ok$'       /opt/lxtest/prctl
t '^seccomp ok$'     /opt/lxtest/seccomp
t '^ptrace ok$'      /opt/lxtest/ptrace
t '^mqueue ok$'      /opt/lxtest/mqueue
t '^perms ok$'       /opt/lxtest/perms
# owners and set-id bits of the image survive the import
t '^0 42 640 0 0 1777$' /bin/sh -c 'echo $(stat -c "%u %g %a" /etc/shadow /tmp)'
t '^chroot ok$'      /opt/lxtest/chroot
t '^fasync ok$'      /opt/lxtest/fasync
t '^keepcaps ok$'    /opt/lxtest/keepcaps
t '^cgroup ok$'      /opt/lxtest/cgroup
t '^cghybrid ok$'  /opt/lxtest/cghybrid
t '^waitpg ok$'      /opt/lxtest/waitpg
t '^proctree ok$'    /opt/lxtest/proctree
t '^jobctl ok$'      /opt/lxtest/jobctl
t '^waitsel ok$'     /opt/lxtest/waitsel
t '^passcred ok$'    /opt/lxtest/passcred
t '^exitgroup ok$'   /opt/lxtest/exitgroup
t '^vforkmt ok$'     /opt/lxtest/vforkmt
t '^shmsem ok$'      /opt/lxtest/shmsem
t '^shmfork ok$'     /opt/lxtest/shmfork
t '^locks ok$'       /opt/lxtest/locks
t '^pathcache ok$'   /opt/lxtest/pathcache
t '^sysvipc ok$'     /opt/lxtest/sysvipc
t '^eventfork ok$'   /opt/lxtest/eventfork
t '^mmsg ok$'        /opt/lxtest/mmsg
t '^rlimits ok$'     /opt/lxtest/rlimits
t '^clone3 ok$'      /opt/lxtest/clone3
t '^sigqueue ok$'    /opt/lxtest/sigqueue
t '^sigio ok$'       /opt/lxtest/sigio
t '^xattr ok$'       /opt/lxtest/xattr
t '^seals ok$'       /opt/lxtest/seals
t '^syscalls ok$'    /opt/lxtest/syscalls
t '^efault ok$'      /opt/lxtest/efault
t '^badptr ok$'      /opt/lxtest/badptr
t '^sigstorm ok$'    /opt/lxtest/sigstorm
t '^mqueue ok$'      /opt/lxtest/mqueue
t '^paths ok$'       /opt/lxtest/paths
t '^romount ok$'     /opt/lxtest/romount
# execve: #! scripts, threads (test/guest/execs.c, threadexec.c)
t '^execs ok$'        /opt/lxtest/execs
t '^threadexec ok$'   /opt/lxtest/threadexec
# shell and daemon patterns, busybox only
s() {  # s WANT SCRIPT  (WANT: grep -E pattern on stdout; a hang fails after 60 s)
  limited "$run" "$w/root" "$w/cache" /bin/sh -c "$2"
  if [ $rc = 0 ] && printf '%s\n' "$got" | grep -qE "$1"; then echo "PASS $2"
  else echo "FAIL $2 (rc $rc)"; printf '%s\n' "$got" | head -5; tail -20 "$w/err"; fail=1; fi
}
# --- shell patterns
# waits up to 10 s for file $1 to have content
wf='wf() { i=0; until [ -s $1 ] || [ $i = 100 ]; do sleep 0.1; i=$((i+1)); done; }'
s '^grandchild$' "$wf; rm -f /tmp/df; ( ( sleep 0.2; echo grandchild > /tmp/df ) & ); wf /tmp/df; cat /tmp/df"
s '^nohup up hup rc=0$' "$wf; rm -f /tmp/nh; nohup sh -c 'echo up; sleep 1; echo hup' > /tmp/nh 2>&1 & wf /tmp/nh; kill -HUP \$!; wait \$!; r=\$?; echo nohup \$(grep -xE 'up|hup' /tmp/nh) rc=\$r"
s '^leader$' 'setsid sh -c '\''set -- $(cat /proc/$$/stat); [ $6 = $$ ] && echo leader'\'' | cat'
s '^closed$' 'rm -f /tmp/bg; sh -c '\''[ -e /proc/$$/fd/0 ] || echo closed > /tmp/bg'\'' <&- >&- 2>&- & wait; cat /tmp/bg'
s '^a aZc$' 'printf abc > /tmp/rw; exec 3<>/tmp/rw; read -n 1 x <&3; printf Z >&3; exec 3>&-; echo $x $(cat /tmp/rw)'
s '^4 10001$' 'x=$(printf %010000d 0); a=$(wc -c <<E
abc
E
); b=$(wc -c <<E
$x
E
); echo $a $b'
s '^one one piped$' 'echo one > /tmp/df3; exec 3</tmp/df3; read a <&3; echo $a $(cat /dev/fd/3) $(echo piped | cat /dev/stdin)'
# two of them open at once
s '^p1 p2$' 'echo p1 > /tmp/a1; echo p2 > /tmp/a2; exec 4</tmp/a1 5</tmp/a2; paste -d" " /dev/fd/4 /dev/fd/5'
s '^access$' '[ -r /dev/stdin ] && [ -x /proc/self/exe ] && [ -e /dev/fd/2 ] && [ ! -e /dev/fd/77 ] && echo access'
s '^hi bye t 4 rc=4$' 'echo $(sh -c '\''trap "echo bye" EXIT; echo hi'\'') $(sh -c '\''trap "echo t \$?" EXIT; exit 4'\''; echo rc=$?)'
s '^held free$' 'echo $(flock /tmp/lk -c '\''flock -n /tmp/lk -c true || echo held'\''; flock -n /tmp/lk -c '\''echo free'\'')'
s '^env fallback$' 'printf '\''#!/usr/bin/env sh\necho env\n'\'' > /tmp/se; printf '\''echo fallback\n'\'' > /tmp/nf; chmod +x /tmp/se /tmp/nf; echo $(/tmp/se) $(/tmp/nf)'
# a script is found by its own name (comm), not its interpreter's (procps-ng's pidof wants -x for that)
s '^lxscript\.sh ok ok$' 'printf '\''#!/bin/sh\ntrap "kill \\$p; exit 0" TERM\nsleep 20 >/dev/null 2>&1 & p=$!\nwait\n'\'' > /tmp/lxscript.sh; chmod +x /tmp/lxscript.sh; /tmp/lxscript.sh & p=$!; i=0; until [ "$(cat /proc/$p/comm)" = lxscript.sh ] || [ $i = 100 ]; do sleep 0.1; i=$((i+1)); done; sleep 0.5; a=; b=; [ "$(busybox pidof lxscript.sh)" = $p ] && a=ok; [ "$(pgrep -x lxscript.sh)" = $p ] && b=ok; echo $(cat /proc/$p/comm) $a $b; kill $p; wait'
s '^rc=143$' 'timeout 1 sleep 10; echo rc=$?'
s '^123$' 'printf '\''1\n2\n3\n'\'' | timeout 30 xargs -P3 -n1 echo | sort | tr -d '\''\n'\''; echo'
s '^600$' 'rm -rf /tmp/fe; mkdir /tmp/fe; cd /tmp/fe; i=0; while [ $i -lt 600 ]; do : > a-rather-long-file-name-$i; i=$((i+1)); done; find . -type f -exec sh -c '\''echo $#'\'' sh {} +'
[ -x "$w/root/sbin/start-stop-daemon" ] && s '^running stopped$' 'start-stop-daemon -S -b -m -p /tmp/ss.pid -x /bin/sleep -- 30; sleep 1; kill -0 $(cat /tmp/ss.pid) && a=running; start-stop-daemon -K -p /tmp/ss.pid -x /bin/sleep >/dev/null && b=stopped; echo $a $b'
s '^65534 65534$' 'echo $(su -s /bin/sh nobody -c '\''id -u; id -G'\'')'
# --- end of shell patterns
# /proc for processes (kernel server records): ps/top/pgrep/pkill/pidof/killall from busybox (procps-ng may own ps)
t '^sysfs ok$'           /opt/lxtest/sysfs
# /run is emptied at start (files; directories stay)
t '^made$'               /bin/sh -c 'mkdir -p /run/stale && echo 1 > /run/stale/x.pid && ln -sf /etc/passwd /run/stale/l && echo made'
t '^clean$'              /bin/sh -c '[ -d /run/stale ] && [ ! -e /run/stale/x.pid ] && [ ! -L /run/stale/l ] && [ -s /etc/passwd ] && [ -e /run/udev/data/c226:0 ] && echo clean'
t '^netlink ok$'      /opt/lxtest/netlink
t '^netif ok$'        /opt/lxtest/netif
t '^uevent ok$'       /opt/lxtest/uevent
t '^sysenv ok$'       /opt/lxtest/sysenv
t '^devfd ok$'        /bin/sh -c 'echo devfd ok > /dev/stdout'
t '^procfs ok$'      /opt/lxtest/procfs
t '^blockdev ok$'   /opt/lxtest/blockdev
t '^ *[0-9]+ ps$'    /bin/sh -c 'ps -o pid,comm'
t '^ *[0-9]+ +[0-9]+ +ps +ps -o pid,ppid,comm,args$' /bin/sh -c 'ps -o pid,ppid,comm,args'
t '^top-ok$'         /bin/sh -c 'busybox top -b -n 1 > /tmp/top; grep -q "PID" /tmp/top && grep -qE "^ *[0-9]+ +[0-9]+ " /tmp/top && grep -q "^CPU:" /tmp/top && echo top-ok || cat /tmp/top'
# a just-forked child shows sh until its exec: wait for "sleep"
sl='sleep 30 & p=$!; i=0; until [ "$(pgrep -x sleep)" = "$p" ] || [ $i = 50 ]; do sleep 0.1; i=$((i+1)); done'
t '^pgrep ok$'       /bin/sh -c "$sl; [ \"\$(pgrep sleep)\" = \$p ] && echo pgrep ok; kill \$p"
t '^pidof ok$'       /bin/sh -c "$sl; [ \"\$(pidof sleep)\" = \$p ] && echo pidof ok; kill \$p"
t '^pkill rc=143$'   /bin/sh -c "$sl; pkill sleep; wait \$p; echo pkill rc=\$?"
t '^killall rc=143$' /bin/sh -c "$sl; killall sleep; wait \$p; echo killall rc=\$?"
# procps-ng (libproc2) when the rootfs has it (CI's FAIRY_PKGS): ps aux, top in batch mode
if ls "$w/root"/usr/lib/libproc2.so* >/dev/null 2>&1; then
  t '^root +[0-9]+ .*ps aux$' /bin/sh -c '/bin/ps aux'
  t '^procps-top-ok$' /bin/sh -c 'top -b -n 1 > /tmp/top; grep -qE "^ *PID +USER" /tmp/top && grep -qE "^ *[0-9]+ +root " /tmp/top && echo procps-top-ok || cat /tmp/top'
else echo "SKIP procps-ng (not in rootfs)"; fi
t '^-rwxr-sr-x 5 7$' /bin/sh -c 'cd /tmp && rm -f sg && touch sg && chmod 2755 sg && chown 5:7 sg; chmod 2755 sg; echo $(stat -c "%A %u %g" sg)'
t '^p fifo$'         /bin/sh -c 'cd /tmp && rm -f ff && mkfifo ff && [ -p ff ] && echo p fifo'
# relative to the starting value (CI runners may not start at 0); a forked child keeps it
t '^nice 5$'         /bin/sh -c 'b=$(nice); nice -n 5 sh -c "echo nice \$(( \$(nice) - $b ))"'
t '^/$'              /bin/sh -c 'df / | tail -1 | awk "{print \$NF}"'
t '^touch 2001$'     /bin/sh -c 'cd /tmp && rm -f tt && touch tt && touch -d "2001-02-03 04:05" tt && echo touch $(date -r tt +%Y)'
t '^got-term pg$'    /bin/sh -c 'trap "echo got-term pg" TERM; sh -c "kill -TERM 0"; true'
# vDSO: musl's clock_gettime (date's time()) never reaches lxk as a syscall, and tells the host's time
got=$("$run" -s "$w/root" "$w/cache" /bin/date +%s 2>"$w/err")
if [ -n "$got" ] && [ $((got - $(date +%s))) -le 2 ] && [ $(($(date +%s) - got)) -le 2 ] && ! grep -q 'clock_gettime(113)' "$w/err" &&
   grep -q '\] writev*(6[46])' "$w/err"; then echo "PASS vdso clock_gettime"  # strace on: output logged, clock_gettime not
else echo "FAIL vdso clock_gettime ($got)"; grep -E 'clock_gettime|vdso|write' "$w/err" | head -5; fail=1; fi
# syscall costs in the log (informational, never fails the run): "bench <name> <value> <unit>"
limited "$run" "$w/root" "$w/cache" /opt/lxtest/bench sys; printf '%s\n' "$got" | grep '^bench '
limited "$run" "$w/root" "$w/cache" /opt/lxtest/bench proc; printf '%s\n' "$got" | grep '^bench '

# interactive sh on the lxk tty: line editing, ^C interrupting a builtin read, ^D ending one, then exit
tt() {  # tt WANT SCRIPT CMD...
  want=$1; script=$2; shift 2
  t0=$(date +%s)
  limited "$run" -T "$script" "$w/root" "$w/cache" "$@"
  dt=$(( $(date +%s) - t0 ))
  if [ $dt -lt 20 ] && printf '%s' "$got" | tr -d '\r' | grep -qE "$want"; then echo "PASS tty: $script (${dt}s)"
  else echo "FAIL tty: $script (rc $rc, ${dt}s)"; printf '%s\n' "$got" | head -20; tail -20 "$w/err"; fail=1; fi
}
tt 'x=3'      'echo x=$((1+2))\r|exit\r' /bin/sh -i
tt 'ok'       'echo kk\x7f\x7fok\r|exit\r' /bin/sh -i
tt 'after'    'read v\r|\x03|echo after\r|exit\r' /bin/sh -i
tt 'eof 1'    'read v\r|\x04|echo eof $?\r|exit\r' /bin/sh -i
tt 'passwd'   'ls /etc\r|exit\r' /bin/sh -i
# M2 exit: ^C stops a command in a child process, termios set by one child seen by the next, ^D to a child, vi
tt 'after-int' 'sleep 30\r|\x03|echo after-int\r|exit\r' /bin/sh -i
tt 'stty-ok'   'stty -echo; stty -a | grep -q -- " -echo " && echo stty-ok; stty echo\r|exit\r' /bin/sh -i
tt 'killed=143' 'sleep 30 & kill $!; wait $!; echo killed=$?\r|exit\r' /bin/sh -i
tt 'got abc'   'cat > /tmp/c\r|abc\r|\x04|echo got $(cat /tmp/c)\r|exit\r' /bin/sh -i
# job control: ^Z stops the foreground job, jobs shows it, bg and fg resume it, ^C then kills it. A stopped job gets
# its SIGTERM only once continued; until then ash refuses to exit (as on Linux)
tt 'Stopped.*sleep 30' 'sleep 30\r|\x1a|jobs\r|kill %1; fg\r|exit\r' /bin/sh -i
tt '^fg-done 130$' 'sleep 30\r|\x1a|bg\r|fg\r|\x03|echo fg-done $?\r|exit\r' /bin/sh -i
tt '^hello vi$' 'vi /tmp/v\r|ihello vi\x1b|:wq\r|cat /tmp/v\r|exit\r' /bin/sh -i
# Desktop smoke (when the rootfs has labwc: CI's FAIRY_PKGS): labwc on lxk's DRM (legacy KMS), libseat noop,
# libudev-zero over lxk's /sys; a client starts inside it (foot, or with wlegl the Wayland EGL test client). Pass:
# frames reached present, the client ran. Renderers: pixman (dumb buffers), and gles2 with LXK_ANGLE (GBM bos
# rendered by ANGLE/Metal through dma-buf EGLImages, scanned out).
desktop() {  # desktop RENDERER [wlegl]
  c=${2:-foot}
  echo "desktop ($1, $c): starting labwc (60 s limit)"
  # the client's output goes to /tmp/client-out
  if [ "$c" = wlegl ]; then echo '/opt/lxtest/wlegl > /tmp/client-out 2>&1' > "$w/root/tmp/client.sh"
  else echo 'foot sh -c "echo foot-up > /tmp/client-out; sleep 8"' > "$w/root/tmp/client.sh"; fi
  # outer limit (host side, macOS has no timeout(1)): after 60 s kill lxkrun's whole process group (guest children too)
  # output to a file, not $(...): guests that setsid (foot) leave the group and would keep a pipe open forever
  perl -e '$p = fork; if (!$p) { setpgrp(0, 0); exec @ARGV } $SIG{ALRM} = sub { kill "KILL", -$p };
    alarm 60; waitpid($p, 0); exit($? >> 8)' "$run" "$w/root" "$w/cache" /bin/sh -c 'mkdir -p /tmp/xdg && chmod 700 /tmp/xdg && rm -f /tmp/client-out;
    export XDG_RUNTIME_DIR=/tmp/xdg LIBSEAT_BACKEND=noop WLR_RENDERER='"$1"' WLR_NO_HARDWARE_CURSORS=1 HOME=/root;
    timeout 20 labwc -d -s "sh /tmp/client.sh"; cat /tmp/client-out' >"$w/out" 2>"$w/err"
  # leftovers in other sessions; fork children run as "<resolved path>/lxkrun --fork-child", not always "$run"
  pkill -9 -f lxkrun 2>/dev/null
  got=$(cat "$w/out")
  [ -n "${GITHUB_WORKSPACE:-}" ] && cp "$w/err" "$GITHUB_WORKSPACE/desktop-$1-$c.log"  # full strace: CI artifact
  ok=1
  # gles2: wlroots must really render with GLES on the GBM display (no fallback), into GBM bos
  [ "$1" = gles2 ] && { grep -q 'Using EGL_PLATFORM_GBM_KHR' "$w/err" && grep -q 'Allocated .* GBM buffer' "$w/err" || ok=0; }
  # the GPU's frames reach present: the middle row (foot's window) appears in gles2 frames iff it did with pixman
  sums=$(grep -oE 'mid-row sum [0-9a-f]+' "$w/err" | grep -vc ' 00000000$')
  [ "$1" = pixman ] && pixman_drawn=$sums
  [ "$1" = gles2 ] && [ "$c" = foot ] && [ "${pixman_drawn:-0}" -gt 0 ] && [ "$sums" = 0 ] && { echo "gles2: only empty frames presented"; ok=0; }
  # zero-copy scanout: every presented buffer wraps as a texture that reads the file's bytes, and a swapchain's
  # buffers are wrapped once (a few textures, not one per frame)
  zc=$(grep -oE 'centre [0-9a-f]+ upper [0-9a-f]+ tex [^ ]+ [0-9a-f]* ?buffers [0-9]+' "$w/err" |
    awk '$6 == "none" || $2 != $6 { bad++ } { n = $NF } END { print (bad ? "bad" : "ok"), n + 0 }')
  case $zc in "ok "[1-8]) ;; *) echo "zero-copy scanout: $zc (want ok, 1-8 buffers)"; ok=0 ;; esac
  want=foot-up
  # wlegl: its maximized window covers the screen; a quarter of the height from the top it shows GL's top half
  # (0x3366cc) iff it arrived upright (0xcc6633 if flipped)
  if [ "$c" = wlegl ]; then want='^wlegl ok'
    grep -qE 'upper ..3366cc ' "$w/err" || { echo "wlegl: no presented frame with 3366cc in the upper half"; ok=0; }
  fi
  if [ $ok = 1 ] && grep -q '\[lxkrun\] present' "$w/err" && printf '%s\n' "$got" | grep -qE "$want"; then
    echo "PASS desktop ($1, $c): $(grep -c '\[lxkrun\] present' "$w/err") present log lines ($sums with content, zero-copy $zc): $(printf '%s\n' "$got" | grep -E "$want")"
    grep -E 'Using EGL_PLATFORM|EGL vendor|GL renderer|Allocated .* GBM buffer|\[lxkrun\] present' "$w/err" | head -6
  else
    echo "FAIL desktop ($1, $c)"; printf '%s\n' "$got" | tail -5
    grep -vE '^\[lxk\] (lxconv|arena)|^\[lxk [0-9]' "$w/err" | tail -40
    # strace (-s): where each guest process/thread stopped
    for id in $(grep -oE '^\[lxk [0-9]+/[0-9]+\]' "$w/err" | sort -u | tr -d '[]' | cut -d' ' -f2); do
      echo "-- $id"; grep -F "[lxk $id]" "$w/err" | grep -vE 'clock_gettime|rt_sigprocmask' | tail -6 | cut -c1-200
    done
    fail=1
  fi
}
if [ -x "$w/root/usr/bin/labwc" ]; then
  desktop pixman
  if [ -n "${LXK_ANGLE:-}" ]; then desktop gles2; desktop gles2 wlegl; else echo "SKIP desktop (gles2) (no LXK_ANGLE)"; fi
fi
[ $fail = 0 ] && echo "lxk: all passed"
rm -rf "$w"
exit $fail

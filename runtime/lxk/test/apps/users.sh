# users and set-id programs, stock: su, sudo, doas, passwd, login, newgrp/sg, setpriv, start-stop-daemon, crond,
# a setgid program, dbus's activation helper. The owners and set-id bits of the packages' files come from the rootfs
. "$(dirname "$0")/lib.sh"
is owners 'root:root 4755 /bin/su
root:root 4755 /usr/bin/sudo
root:root 4755 /usr/bin/doas
root:root 4755 /usr/bin/passwd
root:root 4111 /usr/bin/crontab
root:shadow 2755 /usr/sbin/unix_chkpwd
root:shadow 640 /etc/shadow
root:messagebus 4750 /usr/libexec/dbus-daemon-launch-helper
root:root 1777 /tmp' stat -L -c '%U:%G %a %n' /bin/su /usr/bin/sudo /usr/bin/doas /usr/bin/passwd /usr/bin/crontab /usr/sbin/unix_chkpwd /etc/shadow /usr/libexec/dbus-daemon-launch-helper /tmp

cleanup() {
  kill $(cat crond.pid ssd.pid /run/dbus/dbus.pid 2>/dev/null) 2>/dev/null
  pkill -f 'dbus-test-tool echo' 2>/dev/null
  for u in alice bob; do crontab -u $u -r 2>/dev/null; deluser --remove-home $u >/dev/null 2>&1; done
  rm -f /etc/sudoers.d/lxtest /etc/doas.d/lxtest.conf /usr/share/dbus-1/system-services/com.example.Bob.service \
    /usr/share/dbus-1/system.d/com.example.Bob.conf
}
trap cleanup EXIT
cleanup
chmod 777 "$D"  # the users write their logs here
is adduser 'ok' sh -c 'adduser -D alice >a.log 2>&1 && adduser -D bob >>a.log 2>&1 && adduser alice wheel >>a.log 2>&1 && echo ok || cat a.log'
is chpasswd 'ok' sh -c 'printf "alice:first-Pw.1\nbob:other-Pw.2\n" | chpasswd >c.log 2>&1 && echo ok || cat c.log'
ua=$(id -u alice); ub=$(id -u bob)
as() { u=$1; shift; su "$u" -c "$*"; }

is su "$ua alice wheel" sh -c "su alice -c 'echo \$(id -u) \$(id -Gn)'"
is su-login "/home/alice /home/alice alice" su - alice -c 'echo $HOME $PWD $USER'
# ask ANSWER... -- CMD...: CMD on a pty, one answer per password prompt (shadow's su wants a terminal)
cat > ask.py <<'M'
import os, pty, sys
n = sys.argv.index("--")
answers, cmd = sys.argv[1:n], sys.argv[n + 1:]
pid, fd = pty.fork()
if not pid:
    os.execvp(cmd[0], cmd)
out, seen = b"", 0
while True:
    try:
        b = os.read(fd, 1024)
    except OSError:
        break
    if not b:
        break
    out += b
    if answers and b"assword" in out[seen:] and out.rstrip().endswith(b":"):
        os.write(fd, answers.pop(0).encode() + b"\r")
        seen = len(out)
status = os.waitpid(pid, 0)[1]
print(out.decode(errors="replace").replace("\r", ""))
sys.exit(os.waitstatus_to_exitcode(status))
M
ask="python3 $D/ask.py"
# as a user: the password goes through PAM's helper (setgid shadow)
is su-password 'bob' su alice -c "$ask other-Pw.2 -- su bob -c 'id -un' | grep -x bob"
is su-wrong 'refused' su alice -c "$ask nope -- su bob -c 'id -un' >/dev/null || echo refused"
is no-shadow 'refused' su alice -c 'cat /etc/shadow >/dev/null 2>&1 || echo refused'

echo '%wheel ALL=(ALL:ALL) NOPASSWD: ALL' > /etc/sudoers.d/lxtest; chmod 440 /etc/sudoers.d/lxtest
is sudo '0 root' su alice -c 'echo $(sudo id -u) $(sudo id -un)'
is sudo-user "bob $ua alice" su alice -c 'echo $(sudo -u bob id -un) $(sudo printenv SUDO_UID SUDO_USER)'
is sudo-refused 'refused' su bob -c 'sudo -n id >/dev/null 2>&1 || echo refused'

mkdir -p /etc/doas.d; echo 'permit nopass :wheel' > /etc/doas.d/lxtest.conf
is doas "0 bob" su alice -c 'echo $(doas id -u) $(doas -u bob id -un)'
is doas-refused 'refused' su bob -c 'doas -n id >/dev/null 2>&1 || echo refused'

is passwd 'ok' su alice -c "$ask first-Pw.1 Second-pw.77x Second-pw.77x -- passwd >p.log 2>&1 && echo ok || cat p.log"
is passwd-new 'alice' su bob -c "$ask Second-pw.77x -- su alice -c 'id -un' | grep -x alice"
is shadow-kept 'root:shadow 640' stat -c '%U:%G %a' /etc/shadow

is login-f "alice /home/alice $ua" python3 -c '
import os, pty, sys
pid, fd = pty.fork()
if not pid:
    os.execv("/bin/login", ["login", "-f", "alice"])
os.write(fd, b"echo R $(id -un) $HOME $(stat -c %u $(tty)) E; exit\n")
out = b""
while True:
    try:
        b = os.read(fd, 1024)
    except OSError:
        break
    if not b:
        break
    out += b
os.waitpid(pid, 0)
for l in out.decode(errors="replace").replace("\r", "").split("\n"):
    if l.startswith("R ") and l.endswith(" E"):
        print(l[2:-2])
'

is sg 'wheel' su alice -c 'sg wheel -c "id -gn"'
is newgrp 'wheel' su alice -c 'echo "id -gn" | newgrp wheel'
is sg-refused 'refused' su bob -c 'echo x | sg wheel -c "id -gn" >/dev/null 2>&1 || echo refused'

is setpriv "$ua alice" setpriv --reuid=alice --regid=alice --init-groups sh -c 'echo $(id -u) $(id -gn)'
is setpriv-drop 'refused' setpriv --reuid=$ub --regid=$ub --clear-groups sh -c 'cat /etc/shadow >/dev/null 2>&1 || echo refused'

ssd() {
  start-stop-daemon --start --background --make-pidfile --pidfile "$D/ssd.pid" --user bob --exec /bin/sleep -- 60 || return
  wait_for 10 sh -c 'grep -q "^Name:.sleep" /proc/$(cat ssd.pid)/status' || return
  awk '/^Uid:|^Gid:/ { print $2, $3 }' /proc/$(cat ssd.pid)/status
}
is start-stop-daemon "$ub $ub
$(id -g bob) $(id -g bob)" ssd

# a setgid program writes where its caller cannot (coreutils picks the applet by name)
mkdir spool; chgrp mail spool; chmod 2770 spool; cp "$(command -v coreutils)" tee; chgrp mail tee; chmod 2755 tee
is setgid-direct 'refused' su alice -c 'echo hi 2>/dev/null > spool/direct || echo refused'
is setgid-program 'hi' su alice -c 'umask 022; echo hi | ./tee spool/msg'
is setgid-file "alice:mail 644 hi" sh -c 'echo $(stat -c "%U:%G %a" spool/msg; cat spool/msg)'

# crontab (setuid, execute-only) writes the spool; crond runs the job as its user
is crontab 'ok' su alice -c "echo '* * * * * id -un > $D/cron.tmp; echo \$HOME >> $D/cron.tmp; mv $D/cron.tmp $D/cron.out' | crontab - && echo ok"
is crontab-list 'refused' su bob -c 'cat /etc/crontabs/alice >/dev/null 2>&1 || echo refused'
cron() {
  crond -f -L "$D/crond.log" >/dev/null 2>&1 & echo $! > crond.pid
  wait_for 75 test -s cron.out || { cat crond.log; return 1; }
  echo $(cat cron.out) $(stat -c %U cron.out)
}
is crond 'alice /home/alice alice' cron

# dbus-daemon (messagebus) has its setuid helper start a service as another user
cat > /usr/share/dbus-1/system-services/com.example.Bob.service <<M
[D-BUS Service]
Name=com.example.Bob
Exec=/usr/bin/dbus-test-tool echo --system --name=com.example.Bob
User=bob
M
cat > /usr/share/dbus-1/system.d/com.example.Bob.conf <<M
<!DOCTYPE busconfig PUBLIC "-//freedesktop//DTD D-BUS Bus Configuration 1.0//EN" "http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd">
<busconfig><policy user="bob"><allow own="com.example.Bob"/></policy><policy context="default"><allow send_destination="com.example.Bob"/></policy></busconfig>
M
mkdir -p /run/dbus; rm -f /run/dbus/dbus.pid; dbus-uuidgen --ensure
is dbus-start ok sh -c 'dbus-daemon --system --fork --nosyslog >d.log 2>&1 && echo ok || cat d.log'
activate() {
  su alice -c 'dbus-send --system --print-reply --reply-timeout=30000 --dest=com.example.Bob /a com.example.I.M string:x' |
    grep -c '^method return' || cat d.log
}
is dbus-activate 1 activate
is dbus-service-user "uint32 $ub" sh -c 'dbus-send --system --print-reply --dest=org.freedesktop.DBus /org/freedesktop/DBus org.freedesktop.DBus.GetConnectionUnixUser string:com.example.Bob | grep -o "uint32 .*"'
finish

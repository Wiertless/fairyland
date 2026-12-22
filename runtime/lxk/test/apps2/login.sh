# users logging in with a password on a terminal through login (shadow's, with PAM, and busybox's)
. "$(dirname "$0")/lib2.sh"
adduser -D -h /home/carol carol >/dev/null 2>&1; echo 'carol:pw-Carol.9' | chpasswd >/dev/null 2>&1
cleanups='deluser --remove-home carol >/dev/null 2>&1'
for l in /bin/login 'busybox login'; do
  n=shadow; [ "$l" = /bin/login ] || n=busybox
  session() {
    term $n "$l" && see $n 'ogin:' && key $n carol Enter && see $n 'assword' && key $n pw-Carol.9 Enter && sleep 1 &&
    key $n 'echo R $(id -un) $HOME $(stat -c %U $(tty)) $LOGNAME E' Enter && see $n '^R carol /home/carol carol carol E' &&
    key $n exit Enter && ended $n
  }
  chk $n-login session
  refused() {
    b=$n-bad
    term $b "$l" && see $b 'ogin:' && key $b carol Enter && see $b 'assword' && key $b wrong Enter && see $b 'ogin incorrect' 40
  }
  chk $n-refused refused
  tm kill-server 2>/dev/null
done
finish

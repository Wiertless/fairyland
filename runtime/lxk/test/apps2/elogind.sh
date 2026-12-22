# elogind: the daemon on the system bus, a session made by pam_elogind for a login, seen with loginctl
. "$(dirname "$0")/lib2.sh"
mkdir -p /run/dbus /sys/fs/cgroup; rm -f /run/dbus/dbus.pid; dbus-uuidgen --ensure
grep -q ' /sys/fs/cgroup cgroup2 rw' /proc/mounts || mount -t cgroup2 none /sys/fs/cgroup 2>/dev/null
adduser -D -h /home/erin erin >/dev/null 2>&1; echo 'erin:pw-Erin.9' | chpasswd >/dev/null 2>&1
cleanups='pkill -x elogind; kill $(cat /run/dbus/dbus.pid) 2>/dev/null; rm -f /run/dbus/dbus.pid /run/elogind.pid; deluser --remove-home erin >/dev/null 2>&1'
chk dbus dbus-daemon --system --fork --nosyslog
chk elogind /usr/libexec/elogind/elogind --daemon
chk answers wait_for 30 loginctl list-sessions
# Alpine's base-session already has pam_elogind
session() {
  term e /bin/login && see e 'ogin:' && key e erin Enter && see e 'assword' && key e pw-Erin.9 Enter && sleep 3 &&
  key e 'echo R $XDG_SESSION_ID:$XDG_RUNTIME_DIR E' Enter && see e "^R [0-9c]*:/run/user/$(id -u erin) E" &&
  { loginctl list-sessions --no-legend | grep -q erin || { loginctl list-sessions; false; }; } && key e exit Enter && ended e
}
chk session session
finish

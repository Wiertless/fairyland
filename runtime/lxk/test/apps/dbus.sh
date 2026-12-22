# dbus system bus with an activatable service: the daemon drops to messagebus, the setuid launch helper starts it.
# dbus is installed here, by the guest's apk (owners and set-id bits come from the guest, not from the rootfs tar)
. "$(dirname "$0")/lib.sh"
is install ok sh -c 'apk add -q dbus dbus-daemon-launch-helper >apk.log 2>&1 && echo ok || cat apk.log'
[ $fails = 0 ] || finish
cat > /usr/share/dbus-1/system-services/com.example.Echo.service <<M
[D-BUS Service]
Name=com.example.Echo
Exec=/usr/bin/dbus-test-tool echo --system --name=com.example.Echo
User=root
M
cat > /usr/share/dbus-1/system.d/com.example.Echo.conf <<M
<!DOCTYPE busconfig PUBLIC "-//freedesktop//DTD D-BUS Bus Configuration 1.0//EN" "http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd">
<busconfig><policy user="root"><allow own="com.example.Echo"/><allow send_destination="com.example.Echo"/></policy></busconfig>
M
mkdir -p /run/dbus; rm -f /run/dbus/dbus.pid; dbus-uuidgen --ensure
trap 'pkill -f "dbus-test-tool echo" 2>/dev/null; kill $(cat /run/dbus/dbus.pid 2>/dev/null) 2>/dev/null' EXIT
send() { dbus-send --system --print-reply --reply-timeout=30000 "$@" 2>&1; }
is start ok sh -c 'dbus-daemon --system --fork --nosyslog >d.log 2>&1 && echo ok || cat d.log'
list() { send --dest=org.freedesktop.DBus /org/freedesktop/DBus org.freedesktop.DBus.$1 | grep -c '"com.example.Echo"'; }
is activatable 1 list ListActivatableNames
activate() { send --dest=com.example.Echo /a com.example.Iface.Method string:x | grep -c '^method return' || { send --dest=com.example.Echo /a com.example.Iface.Method; cat d.log; }; }
is activate 1 activate
is running 1 list ListNames
is sender-uid 'uint32 0' sh -c 'dbus-send --system --print-reply --dest=org.freedesktop.DBus /org/freedesktop/DBus org.freedesktop.DBus.GetConnectionUnixUser string:com.example.Echo | grep -o "uint32 .*"'
finish

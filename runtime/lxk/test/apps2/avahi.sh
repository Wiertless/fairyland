# avahi-daemon on the system bus: publish a service, browse and resolve it
. "$(dirname "$0")/lib2.sh"
mkdir -p /run/dbus; rm -f /run/dbus/dbus.pid; dbus-uuidgen --ensure
cleanups='avahi-daemon -k 2>/dev/null; kill $(cat /run/dbus/dbus.pid) 2>/dev/null; rm -f /run/dbus/dbus.pid'
chk dbus dbus-daemon --system --fork --nosyslog
printf '[server]\nhost-name=lxtest\nuse-ipv6=no\nratelimit-burst=1000\n[publish]\npublish-workstation=no\n' > a.conf
bg avahi avahi-daemon -f "$D/a.conf" --no-chroot --no-drop-root --debug
chk up wait_for 30 grep -q 'Server startup complete' avahi.log
bg publish avahi-publish -s lx-svc _lxtest._tcp 1234 k=v
chk published wait_for 30 grep -q Established publish.log
is browse 'lx-svc 1234 "k=v"' sh -c 'timeout 30 avahi-browse -t -r -p _lxtest._tcp | awk -F\; "\$1==\"=\" {print \$4, \$9, \$10}" | sort -u'
finish

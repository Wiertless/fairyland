# polkit: actions and a rule, pkcheck as a user, and a D-Bus service that asks polkit about its callers
. "$(dirname "$0")/lib2.sh"
mkdir -p /run/dbus /usr/share/polkit-1/actions /etc/polkit-1/rules.d /usr/share/dbus-1/system.d
rm -f /run/dbus/dbus.pid; dbus-uuidgen --ensure
adduser -D dave >/dev/null 2>&1
cleanups='kill $(cat /run/dbus/dbus.pid) 2>/dev/null; rm -f /run/dbus/dbus.pid /usr/share/polkit-1/actions/com.example.lx.policy /etc/polkit-1/rules.d/49-lx.rules /usr/share/dbus-1/system.d/com.example.Lx.conf; deluser dave >/dev/null 2>&1'
{ echo '<?xml version="1.0"?><policyconfig>'
  for a in yes no rule; do d=$a; [ $a = rule ] && d=no
    echo "<action id=\"com.example.lx.$a\"><description>$a</description><message>$a</message><defaults><allow_any>$d</allow_any></defaults></action>"; done
  echo '</policyconfig>'; } > /usr/share/polkit-1/actions/com.example.lx.policy
echo 'polkit.addRule(function(a, s) { if (a.id == "com.example.lx.rule" && s.user == "dave") return polkit.Result.YES; });' > /etc/polkit-1/rules.d/49-lx.rules
cat > /usr/share/dbus-1/system.d/com.example.Lx.conf <<'M'
<!DOCTYPE busconfig PUBLIC "-//freedesktop//DTD D-BUS Bus Configuration 1.0//EN" "http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd">
<busconfig><policy user="root"><allow own="com.example.Lx"/></policy>
<policy context="default"><allow send_destination="com.example.Lx" send_interface="com.example.Lx" send_member="Ask"/></policy></busconfig>
M
chk dbus dbus-daemon --system --fork --nosyslog
bg polkitd /usr/lib/polkit-1/polkitd --no-debug
chk polkitd wait_for 30 pkaction --action-id com.example.lx.yes
pk() { su dave -c "sleep 30 & p=\$!; pkcheck --action-id com.example.lx.$1 --process \$p >/dev/null 2>&1; echo \$?; kill \$p"; }
is allowed 0 pk yes
is denied 1 pk no
is rule 0 pk rule
cat > svc.py <<'M'
import dbus, dbus.service, dbus.mainloop.glib
from gi.repository import GLib
dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
bus = dbus.SystemBus()
class S(dbus.service.Object):
    @dbus.service.method("com.example.Lx", in_signature="s", out_signature="s", sender_keyword="sender")
    def Ask(self, action, sender):
        a = dbus.Interface(bus.get_object("org.freedesktop.PolicyKit1", "/org/freedesktop/PolicyKit1/Authority"),
                           "org.freedesktop.PolicyKit1.Authority")
        ok = a.CheckAuthorization(("system-bus-name", {"name": sender}), action, {}, 0, "")[0]
        uid = bus.get_unix_user(sender)
        return "%s for %d" % ("yes" if ok else "no", uid)
    @dbus.service.method("com.example.Lx")
    def Secret(self):
        pass
name = dbus.service.BusName("com.example.Lx", bus)
S(bus, "/x")
print("ready", flush=True)
GLib.MainLoop().run()
M
bg svc python3 svc.py
chk service wait_for 30 grep -q ready svc.log
ask() { su dave -c "dbus-send --system --print-reply=literal --dest=com.example.Lx /x com.example.Lx.Ask string:com.example.lx.$1" | sed 's/^ *//'; }
is service-yes "yes for $(id -u dave)" ask rule
is service-no "no for $(id -u dave)" ask no
is bus-policy ok sh -c 'su dave -c "dbus-send --system --print-reply --dest=com.example.Lx /x com.example.Lx.Secret" 2>&1 | grep -q AccessDenied && echo ok'
finish

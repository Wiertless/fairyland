# a login without the desktop: greetd, PAM, elogind; the session is a shell that says who it is. Prints what elogind
# and syslog (PAM) say if that fails. As root.
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
id user >/dev/null 2>&1 || adduser -D -s /bin/ash user
rm -f /tmp/messages /tmp/login.out /tmp/login.elogind /tmp/login.greetd; syslogd -O /tmp/messages
mkdir -p /run/dbus; dbus-uuidgen --ensure=/etc/machine-id; dbus-daemon --system --fork 2>/dev/null
SYSTEMD_LOG_LEVEL=debug SYSTEMD_LOG_TARGET=console $TRACE /usr/libexec/elogind/elogind > /tmp/login.elogind 2>&1 &
i=0; until loginctl >/dev/null 2>&1 || [ $i = 20 ]; do sleep 0.5; i=$((i+1)); done
cat > /tmp/login.sh <<'S'
id; env | grep -E '^(XDG|HOME|USER)' | sort; cat /proc/self/cgroup; ls -ld $XDG_RUNTIME_DIR; touch $XDG_RUNTIME_DIR/x && echo writable
loginctl --no-legend; loginctl show-session "$XDG_SESSION_ID" | grep -E '^(Name|Class|State|Seat|Service|Active)='
S
cat > /tmp/login.toml <<'S'
[terminal]
vt = "none"
[default_session]
command = "sh /tmp/login.sh > /tmp/login.out 2>&1; sleep 1"
user = "user"
S
touch /tmp/login.out; chown user /tmp/login.out
$TRACE greetd --config /tmp/login.toml > /tmp/login.greetd 2>&1 &
i=0; until grep -q '^Service=' /tmp/login.out || [ $i = 40 ]; do sleep 0.5; i=$((i+1)); done
cat /tmp/login.out

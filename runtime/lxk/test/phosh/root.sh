# First process of the stock session (as root): a normal user as somebody would have made one, the two agents of
# phosh.sh, then startphosh. PIN: the password.
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
if [ ! -f /home/user/.config/autostart/agent.desktop ]; then
	id user >/dev/null 2>&1 || adduser -D -s /bin/ash user  # login.sh makes one too
	echo user:147147 | chpasswd
	for g in wheel video audio input netdev plugdev feedbackd; do addgroup user $g 2>/dev/null; done
	mkdir -p /home/user/.config/autostart
	printf '[Desktop Entry]\nType=Application\nName=agent\nExec=sh /opt/phosh/agent.sh /tmp/agent\n' > /home/user/.config/autostart/agent.desktop
	chown -R user:user /home/user
fi
cp /opt/phosh/phoshdebug /home/user/.phoshdebug 2>/dev/null
rm -rf /tmp/agent /tmp/ragent; mkdir -p /tmp/agent /tmp/ragent; mkfifo /tmp/agent/fifo /tmp/ragent/fifo; chown -R user /tmp/agent
sh /opt/phosh/agent.sh /tmp/ragent &
rm -f /tmp/messages; syslogd -O /tmp/messages  # what PAM, elogind and others say
exec startphosh user

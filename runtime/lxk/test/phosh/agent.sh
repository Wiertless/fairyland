# Runs inside the Phosh session (PHOSH_AUTOSTART): executes the commands phosh.sh drops into /tmp/agent/N.sh.
i=1
while :; do
	until [ -f /tmp/agent/$i.sh ]; do sleep 0.3; done
	timeout "$(cat /tmp/agent/$i.lim)" sh /tmp/agent/$i.sh > /tmp/agent/$i.out 2>&1
	echo $? > /tmp/agent/$i.tmp && mv /tmp/agent/$i.tmp /tmp/agent/$i.rc
	i=$((i+1))
done

# agent.sh DIR: executes the commands phosh.sh drops into DIR/N.sh; it hears of them through a FIFO, so that waiting
# costs nothing. As root from root.sh, as the session's user from its autostart.
cd "$1" || exit 1
exec 3<>fifo
while read -r i lim <&3; do
	timeout "$lim" sh $i.sh > $i.out 2>&1
	echo $? > $i.tmp && mv $i.tmp $i.rc
done

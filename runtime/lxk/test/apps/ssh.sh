# openssh: keys, sshd on localhost, key login running commands (pipes, pty, exit status), scp, sftp, forwarding, rsync
. "$(dirname "$0")/lib.sh"
PORT=22022
mkdir -p /var/empty
trap '[ -f "$D/pid" ] && kill $(cat "$D/pid") 2>/dev/null; kill $(cat fwd.pid 2>/dev/null) 2>/dev/null' EXIT
is keygen 'ED25519 3072' sh -c 'ssh-keygen -q -t ed25519 -N "" -f hostkey && ssh-keygen -q -t rsa -b 3072 -N "" -f key && ssh-keygen -q -t ed25519 -N secret -f locked && ssh-keygen -y -P secret -f locked >/dev/null && echo $(ssh-keygen -lf hostkey | grep -o "ED25519") $(ssh-keygen -lf key | cut -d" " -f1)'
cp key.pub auth
cat > sshd_config <<M
Port $PORT
ListenAddress 127.0.0.1
HostKey $D/hostkey
PidFile $D/pid
AuthorizedKeysFile $D/auth
StrictModes no
PasswordAuthentication no
Subsystem sftp internal-sftp
LogLevel DEBUG2
M
# full paths: sshd changes to / and starts sshd-session with these arguments
is sshd-start ok sh -c '/usr/sbin/sshd -f $PWD/sshd_config -E $PWD/sshd.log || { cat sshd.log; exit 1; }; i=0; until [ -s pid ]; do i=$((i+1)); [ $i -lt 100 ] || { cat sshd.log; exit 1; }; sleep 0.1; done; echo ok'
O="-i $D/key -o StrictHostKeyChecking=no -o UserKnownHostsFile=$D/known -o ConnectTimeout=20 -o BatchMode=yes -o LogLevel=ERROR"
s() { ssh $O -p $PORT root@127.0.0.1 "$@"; }
is exec '42 root' s 'echo $((6*7)) $(id -un)'
[ $fails = 0 ] || { echo "-- sshd.log"; tail -80 sshd.log; }
is stdin '5050' sh -c "seq 100 | ssh $O -p $PORT root@127.0.0.1 'awk \"{s+=\\\$1} END {print s}\"'"
is status 'rc=7 err' sh -c "ssh $O -p $PORT root@127.0.0.1 'echo err >&2; exit 7' 2>e; echo rc=\$? \$(cat e)"
is pty 'pts xterm' sh -c "TERM=xterm ssh -tt $O -p $PORT root@127.0.0.1 'tty | grep -o pts; echo \$TERM' </dev/null | tr -d '\r' | paste -sd' '"
dd if=/dev/urandom of=blob bs=1M count=8 2>/dev/null
is scp ok sh -c "scp -q $O -P $PORT blob root@127.0.0.1:$D/up && scp -q $O -P $PORT root@127.0.0.1:$D/up down && cmp blob down && echo ok"
is sftp ok sh -c "printf 'put $D/blob $D/sf\nget $D/sf $D/sfdown\n' | sftp -q -b - $O -P $PORT root@127.0.0.1 >/dev/null && cmp blob sfdown && echo ok"
is forward 'SSH-2.0' sh -c "ssh $O -p $PORT -f -o ExitOnForwardFailure=yes -L 22023:127.0.0.1:$PORT root@127.0.0.1 'echo \$\$ > $D/fwd.pid; exec sleep 30' >/dev/null 2>&1 && sleep 1 && echo | nc -w 5 127.0.0.1 22023 | head -1 | grep -o 'SSH-2.0'"
is rsync-ssh ok sh -c "mkdir -p tree/a && cp blob tree/a/ && rsync -a -e 'ssh $O -p $PORT' tree/ root@127.0.0.1:$D/synced/ && cmp blob synced/a/blob && echo ok"
[ $fails = 0 ] || { echo "-- sshd.log"; tail -80 sshd.log; }
finish

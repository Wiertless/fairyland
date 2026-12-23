# run by apps.sh after a failure, with every syscall logged to stderr: the shortest form of what failed
. "$(dirname "$0")/lib.sh"
case $1 in
bash) LXK_STRACE=1 bash -c 'diff <(printf "a\nb\n") <(printf "a\nc\n") | grep "^[<>]"' ;;
ssh)
  mkdir -p /var/empty; ssh-keygen -q -t ed25519 -N "" -f hostkey; ssh-keygen -q -t ed25519 -N "" -f key; cp key.pub auth
  printf 'Port 22024\nListenAddress 127.0.0.1\nHostKey %s\nPidFile none\nAuthorizedKeysFile %s\nStrictModes no\nLogLevel DEBUG3\n' "$D/hostkey" "$D/auth" > c
  LXK_STRACE=1 /usr/sbin/sshd -D -e -f "$D/c" & p=$!
  sleep 3
  timeout 10 ssh -v -i key -o StrictHostKeyChecking=no -o UserKnownHostsFile="$D/k" -o BatchMode=yes -p 22024 root@127.0.0.1 'echo hi'
  sleep 1; kill $p ;;
nginx) sh /opt/apps/nginx.sh; tail -40 /tmp/apps/nginx/error.log ;;
svc)
  mkdir -p scan/one; printf '#!/bin/sh\nexec sleep 300\n' > scan/one/run; chmod +x scan/one/run
  LXK_STRACE=1 timeout 5 s6-svscan scan & sleep 3; LXK_STRACE=1 s6-svstat scan/one ;;
users)
  adduser -D alice 2>/dev/null; adduser -D bob 2>/dev/null; printf 'alice:first-Pw.1\nbob:other-Pw.2\n' | chpasswd
  sed -n '/^cat > ask.py/,/^M$/p' /opt/apps/users.sh | sed '1d;$d' > ask.py; chmod 644 ask.py
  LXK_STRACE=1 timeout 20 su alice -c "python3 $D/ask.py other-Pw.2 -- su bob -c 'id -un'" ;;
redis) timeout 8 redis-server --port 16380 --save "" ;;
esac

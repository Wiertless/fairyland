# Samba: smbd on a high port with its own state, smbclient on localhost
. "$(dirname "$0")/lib2.sh"
mkdir share priv lock state cache run ncalrpc; echo shared > share/f
cat > smb.conf <<M
[global]
  smb ports = 14445
  interfaces = 127.0.0.1/8
  bind interfaces only = yes
  private dir = $D/priv
  lock directory = $D/lock
  state directory = $D/state
  cache directory = $D/cache
  pid directory = $D/run
  ncalrpc dir = $D/ncalrpc
  log file = $D/smbd.log
  log level = 1
  map to guest = never
  load printers = no
  disable spoolss = yes
[s]
  path = $D/share
  read only = no
  force user = root
M
is passwd ok sh -c "printf 'pw-Smb.1\npw-Smb.1\n' | timeout 60 smbpasswd -c $D/smb.conf -s -a root >p.log 2>&1 && echo ok || cat p.log"
cleanups='kill $(cat $D/run/smbd*.pid) 2>/dev/null'
bg smbd-out smbd -F --no-process-group -s "$D/smb.conf"
chk up up 14445 60
c() { timeout 60 smbclient -s "$D/smb.conf" //127.0.0.1/s -p 14445 -U 'root%pw-Smb.1' "$@"; }
is list ok sh -c "timeout 60 smbclient -s $D/smb.conf //127.0.0.1/s -p 14445 -U root%pw-Smb.1 -c ls >ls.log 2>&1 && grep -q '^  f ' ls.log && echo ok || cat ls.log"
dd if=/dev/urandom of=big bs=1M count=8 2>/dev/null
chk put c -c "mkdir d; put big d/big; get d/big back; put big gone; del gone"
is data ok sh -c 'cmp big back && cmp big share/d/big && [ ! -e share/gone ] && echo ok'
is refused 'ok' sh -c "timeout 60 smbclient -s $D/smb.conf //127.0.0.1/s -p 14445 -U root%wrong -c ls 2>&1 | grep -q LOGON_FAILURE && echo ok"
finish

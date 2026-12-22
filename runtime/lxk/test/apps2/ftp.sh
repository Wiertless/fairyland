# vsftpd: anonymous download, a local user's upload, passive and active mode
. "$(dirname "$0")/lib2.sh"
mkdir pub home; echo anon-file > pub/f; chmod 755 pub
adduser -D -h "$D/home" ftpu 2>/dev/null; echo 'ftpu:pw-Ftp.1' | chpasswd >/dev/null 2>&1; chown ftpu "$D/home"
cleanups='deluser ftpu >/dev/null 2>&1'
# seccomp_sandbox: a check run on x86 dies with it; lxk has no seccomp
cat > v.conf <<M
listen=YES
listen_address=127.0.0.1
listen_port=12121
background=NO
seccomp_sandbox=NO
anonymous_enable=YES
anon_root=$D/pub
local_enable=YES
write_enable=YES
local_umask=022
pasv_min_port=12200
pasv_max_port=12250
xferlog_enable=YES
xferlog_file=$D/xfer
M
bg vsftpd vsftpd "$D/v.conf"
chk up up 12121
is anon 'anon-file' curl -sS -m 30 ftp://127.0.0.1:12121/f
is upload 'ftpu 1048576' sh -c 'dd if=/dev/urandom of=up bs=1M count=1 2>/dev/null; curl -sS -m 60 -u ftpu:pw-Ftp.1 -T up ftp://127.0.0.1:12121/up && cmp up home/up && stat -c "%U %s" home/up'
is download ok sh -c 'curl -sS -m 60 -u ftpu:pw-Ftp.1 -o down ftp://127.0.0.1:12121/up && cmp up down && echo ok'
is active 'anon-file' curl -sS -m 30 -P 127.0.0.1 ftp://127.0.0.1:12121/f
is wrong-password '67' sh -c 'curl -sS -m 30 -u ftpu:no ftp://127.0.0.1:12121/ >/dev/null 2>&1; echo $?'
finish

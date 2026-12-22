# CUPS: a private cupsd on a unix socket: a raw job through the socket backend, one through the filters (text to
# PostScript) to a file: printer
. "$(dirname "$0")/lib2.sh"
mkdir etc spool state cache logs tmp; chmod 755 .
cat > etc/cups-files.conf <<M
FileDevice Yes
ServerRoot $D/etc
RequestRoot $D/spool
StateDir $D/state
CacheDir $D/cache
TempDir $D/tmp
ErrorLog $D/logs/error
AccessLog $D/logs/access
PageLog $D/logs/page
SystemGroup root
User lp
Group lp
M
cat > etc/cupsd.conf <<M
Listen $D/cups.sock
LogLevel debug
Browsing Off
DefaultAuthType Basic
<Location />
  Order allow,deny
  Allow all
</Location>
<Policy default>
  <Limit All>
    Order allow,deny
    Allow all
  </Limit>
</Policy>
M
export CUPS_SERVER=$D/cups.sock
bg cupsd cupsd -f -c "$D/etc/cupsd.conf" -s "$D/etc/cups-files.conf"
chk up wait_for 30 lpstat -r
chown root:lp tmp; chmod 1770 tmp; cp /dev/null pdf.out; chmod 666 pdf.out
bg printer python3 -c '
import socket
s = socket.create_server(("127.0.0.1", 19100))
while True:
    c, _ = s.accept()
    with c, open("raw.out", "ab") as f:
        while d := c.recv(4096):
            f.write(d)
'
chk add-raw timeout 30 lpadmin -p raw -E -v socket://127.0.0.1:19100 -m raw
printf 'printed line\n' > doc.txt
chk print timeout 30 lp -d raw doc.txt
chk raw-done wait_for 60 grep -q 'printed line' raw.out
chk add-pdf timeout 60 lpadmin -p pdf -E -v "file://$D/pdf.out" -m drv:///sample.drv/generic.ppd
chk print-filtered timeout 30 lp -d pdf doc.txt
chk filtered-done wait_for 90 grep -q '^%!PS' pdf.out
is queue '' sh -c 'i=0; while [ -n "$(lpstat -o)" ] && [ $i -lt 300 ]; do sleep 0.1; i=$((i+1)); done; lpstat -o'
[ $fails = 0 ] || { echo "-- cupsd"; grep -v '^d ' logs/error | tail -30; }
finish

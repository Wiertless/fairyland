# NATS (spoken directly) and mosquitto with its clients: QoS 1, a retained message, TCP and a unix socket
. "$(dirname "$0")/lib2.sh"
bg nats nats-server -a 127.0.0.1 -p 14222 -js -sd "$D/js"
chk nats-up up 14222
cat > n.py <<'M'
import socket
def conn():
    s = socket.create_connection(("127.0.0.1", 14222)); s.settimeout(20); f = s.makefile("rwb")
    assert f.readline().startswith(b"INFO")
    f.write(b'CONNECT {"verbose":false}\r\n'); f.flush()
    return f
def send(f, x): f.write(x); f.flush()
sub, pub = conn(), conn()
send(sub, b"SUB greet 1\r\nPING\r\n"); assert sub.readline() == b"PONG\r\n"
for i in range(1000): pub.write(b"PUB greet 3\r\n%03d\r\n" % i)
pub.flush()
got = [(sub.readline(), sub.readline().strip())[1] for i in range(1000)]
print(len(got), got[0].decode(), got[-1].decode())
M
is nats '1000 000 999' timeout 60 python3 n.py
printf 'listener 11883 127.0.0.1\nlistener 0 %s/msock\nallow_anonymous true\nuser root\n' "$D" > m.conf
bg mosquitto mosquitto -c "$D/m.conf" -v
chk mqtt-up up 11883
is retained 'kept' sh -c 'mosquitto_pub -p 11883 -t r -m kept -r -q 1 && timeout 20 mosquitto_sub -p 11883 -t r -C 1'
bg sub mosquitto_sub -p 11883 -t 'a/#' -q 1 -C 50 -v -i s1
wait_for 20 grep -q 'Sending SUBACK to s1' mosquitto.log
is publish ok sh -c 'for i in $(seq 50); do echo $i; done | mosquitto_pub --unix '"$D"'/msock -t a/b -q 1 -l && echo ok'
is received '50 a/b 1 a/b 50' sh -c 'i=0; until [ $(wc -l < sub.log) -ge 50 ]; do i=$((i+1)); [ $i -lt 200 ] || break; sleep 0.1; done; echo $(wc -l < sub.log) $(head -1 sub.log) $(tail -1 sub.log)'
finish

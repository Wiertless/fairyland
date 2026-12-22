# htop, mc (with its subshell), less, ncdu, screen, expect
. "$(dirname "$0")/lib2.sh"
htop_tty() {
  sleep 4242 & s=$!
  term h "htop -d 10" && see h 'Load average' && key h F4 && key h 'sleep 4242' && see h 'sleep 4242' && key h Enter &&
  key h q && ended h; r=$?; kill $s; return $r
}
chk htop htop_tty
is top ok sh -c 'top -bn1 | grep -q "PID .*COMMAND" && echo ok'

mkdir -p mcd; echo 'mc view content' > mcd/afile.txt
mc_tty() {
  term m "SHELL=/bin/sh mc -b mcd mcd" && see m 'afile.txt' && key m Down && key m F3 && see m 'mc view content' && key m F10 &&
  see m 'afile.txt' && key m 'echo MC-$((1+1))' Enter && sleep 1 && key m C-o && see m '^MC-2' && key m C-o && see m 'afile.txt' &&
  key m F10 && sleep 1 && { key m Enter 2>/dev/null || true; } && ended m
}
chk mc mc_tty

seq 1 5000 > nums
less_tty() {
  term l "less nums" && see l '^1$' && key l '/4321' Enter && see l '^4321' && key l G && see l '(END)' &&
  key l '!echo less-$((5+5))' Enter && see l '^less-10' && key l Enter && key l q && ended l
}
chk less less_tty

mkdir -p du/a du/b; dd if=/dev/zero of=du/a/big bs=1k count=300 2>/dev/null; dd if=/dev/zero of=du/b/small bs=1k count=20 2>/dev/null
is ncdu-export '20480 307200' sh -c 'ncdu -0 -o out.json du && python3 -c "
import json
def walk(n):
    if isinstance(n, list):
        for c in n[1:]: yield from walk(c)
        yield from walk(n[0])
    elif n.get(\"name\") in (\"big\", \"small\"): yield n[\"asize\"]
print(*sorted(walk(json.load(open(\"out.json\"))[3])))"'
ncdu_tty() { term n "ncdu du" && see n 'Total disk usage' && see n '/a' && key n q && ended n; }
chk ncdu ncdu_tty

export SCREENDIR=$D/sc; mkdir -m 700 sc
cleanups="screen -S t -X quit >/dev/null 2>&1"
is screen-detached 's-7' sh -c 'screen -dmS t sh && sleep 1 && screen -S t -X stuff "echo s-\$((3+4)) > sout\n" && i=0; while [ ! -s sout ]; do i=$((i+1)); [ $i -lt 100 ] || break; sleep 0.1; done; cat sout'
screen_attach() {
  term s "screen -r t" && sleep 1 && key s 'echo at-$((4+4))' Enter && see s '^at-8' && key s C-a d && ended s &&
  screen -ls | grep -q Detached && screen -S t -X hardcopy "$D/hard" && sleep 1 && grep -q '^at-8' hard &&
  screen -S t -X quit && sleep 1 && ! screen -ls | grep -q '\.t\b'
}
chk screen-attach screen_attach

cat > e.exp <<'M'
set timeout 30
log_user 0
spawn sh
send "echo ex-\$((6*7))\r"
expect -re {\nex-42} {} timeout {puts timeout1; exit 1}
spawn python3 -c {import getpass; print("got", getpass.getpass())}
expect "Password:" {send "sesame\r"} timeout {puts timeout2; exit 1}
expect -re {got (\w+)} {puts "expect $expect_out(1,string)"} timeout {puts timeout3; exit 1}
expect eof
puts "status [lindex [wait] 3]"
M
is expect 'expect sesame
status 0' expect -f e.exp
finish

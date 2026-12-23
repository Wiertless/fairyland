# sourced by every check of set 2: lib.sh plus servers in the background, a terminal (tmux) and a home per check
. "$(dirname "$0")/lib.sh"
export HOME=$D
# chk NAME CMD...: CMD must exit 0 (its output is shown when not)
chk() {
  n=$1; shift; echo "RUN  $n"
  if got=$("$@" 2>&1); then ok "$n"; else bad "$n (rc $?)"; printf '%s\n' "$got" | tail -25 | sed 's/^/  got:  /'; fi
}
# bg NAME CMD...: a server, its output in $D/NAME.log, killed at the end (a file: checks run in subshells)
bg() { n=$1; shift; "$@" >"$D/$n.log" 2>&1 </dev/null & echo $! >> "$D/pids"; }
stop_bg() { [ ! -s "$D/pids" ] || kill $(cat "$D/pids") 2>/dev/null; rm -f "$D/pids"; }
# up PORT [SECONDS]: until something accepts connections on localhost
up() { wait_for ${2:-30} python3 -c "import socket; socket.create_connection(('127.0.0.1', $1), 2)"; }
tm() { tmux -S "$D/tm" -f /dev/null "$@"; }
# term NAME CMD: CMD (for sh -c) on a 100x30 terminal
term() { n=$1; shift; tm new-session -d -s "$n" -x 100 -y 30 "$@"; }
screen_of() { tm capture-pane -p -t "$1" 2>&1; }
# see NAME REGEX [SECONDS]: until the screen shows it
see() {
  i=0
  until screen_of "$1" | grep -q -- "$2"; do
    i=$((i + 1))
    [ $i -lt $((${3:-30} * 10)) ] || { echo "screen of $1, waiting for '$2':"; screen_of "$1" | grep . ; return 1; }
    sleep 0.1
  done
}
key() { n=$1; shift; tm send-keys -t "$n" "$@"; sleep 0.2; }
# ended NAME [SECONDS]: the program on the terminal has exited
ended() {
  i=0
  while tm has-session -t "$1" 2>/dev/null; do
    i=$((i + 1)); [ $i -lt $((${2:-30} * 10)) ] || { echo "$1 still runs:"; screen_of "$1" | grep .; return 1; }
    sleep 0.1
  done
}
cleanups=
cleanup_all() { eval "$cleanups"; stop_bg; [ ! -S "$D/tm" ] || tm kill-server 2>/dev/null; }
trap cleanup_all EXIT
finish() {
  [ $fails = 0 ] || for f in "$D"/*.log; do [ -s "$f" ] && { echo "-- ${f#$D/}"; tail -20 "$f"; }; done
  exit $fails
}

# tmux: detached session, send-keys, capture-pane, panes, ^C
. "$(dirname "$0")/lib.sh"
t() { tmux -S "$D/sock" "$@"; }
trap 't kill-server 2>/dev/null' EXIT
has() { t capture-pane -p -t s:0.0 | grep -q "$1"; }
is new '' t new-session -d -s s -x 80 -y 24 sh
is send-capture '42-ok' sh -c "tmux -S $D/sock send-keys -t s 'echo \$((6*7))-ok' Enter; i=0; until tmux -S $D/sock capture-pane -p -t s | grep -x 42-ok; do i=\$((i+1)); [ \$i -lt 100 ] || { tmux -S $D/sock capture-pane -p -t s; exit 1; }; sleep 0.1; done"
ctrlc() { t send-keys -t s:0.0 'sleep 30' Enter; sleep 1; t send-keys -t s:0.0 C-c; sleep 0.5; t send-keys -t s:0.0 'echo after-$((1+1))' Enter; wait_for 10 has '^after-2' && echo ok || t capture-pane -p -t s:0.0; }
is ctrl-c ok ctrlc
is pane-cmd 'sh' t display-message -p -t s:0.0 '#{pane_current_command}'
is split '2' sh -c "tmux -S $D/sock split-window -d -t s 'sleep 30' && tmux -S $D/sock list-panes -t s | wc -l"
size() { t resize-window -t s -x 100 -y 30 && sleep 1 && t send-keys -t s:0.0 'clear; stty size' Enter; wait_for 10 has ' 100$' && echo ok || t capture-pane -p -t s:0.0; }
is resize ok size
is kill 'gone' sh -c "tmux -S $D/sock kill-server; sleep 0.5; tmux -S $D/sock has-session -t s 2>/dev/null || echo gone"
finish

# file watchers: inotifywait (recursive monitor), entr, tail -F across a rotation, busybox inotifyd
. "$(dirname "$0")/lib2.sh"
mkdir w
bg mon inotifywait -m -r -e create,close_write,moved_to,delete --format '%e %f' w
chk watching wait_for 20 grep -q 'Watches established' mon.log
mkdir w/sub; sleep 0.5; echo x > w/sub/a; mv w/sub/a w/sub/b; rm w/sub/b
is inotifywait 'CREATE,ISDIR sub CREATE a CLOSE_WRITE,CLOSE a MOVED_TO b DELETE b' sh -c 'sleep 1; echo $(grep -E "^(CREATE|CLOSE|MOVED|DELETE)" mon.log)'
echo 1 > src
bg entr sh -c 'echo src | entr -n sh -c "cat src >> seen"'
chk entr-first wait_for 20 grep -q 1 seen
sleep 1; echo 2 > src
chk entr-change wait_for 20 grep -q 2 seen
echo one > log
bg tail tail -F log
wait_for 10 grep -q one tail.log; mv log log.1; echo two > log
chk tail-rotate wait_for 20 grep -q two tail.log
printf '#!/bin/sh\necho "$1 $3" >> %s/ev\n' "$D" > h; chmod +x h
mkdir i; bg inotifyd inotifyd "$D/h" i:n; sleep 1; touch i/new
chk inotifyd wait_for 20 grep -q 'n new' ev
finish

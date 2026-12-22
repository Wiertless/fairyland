# nodejs, --jitless only (guest JITs are off by design): child_process, fs.watch, http, worker_threads (app.js)
. "$(dirname "$0")/lib.sh"
is start 'v 2' node --jitless -e 'console.log("v", 1 + 1)'
[ $fails = 0 ] || finish
for s in child watch http worker; do
  echo "RUN  node $s"; timeout 90 node --jitless "$A/app.js" $s 2>&1; r=$?; [ $r = 0 ] || bad "node $s (rc $r)"
done
finish

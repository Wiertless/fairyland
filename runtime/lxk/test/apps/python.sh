# python3: subprocess, multiprocessing (fork, spawn, forkserver), threads, asyncio, sockets, sqlite3 (py/*.py)
. "$(dirname "$0")/lib.sh"
for s in ${1:-subprocess threads asyncio sockets sqlite}; do
  echo "RUN  python $s"; python3 "$A/check.py" $s 2>&1; r=$?; [ $r = 0 ] || bad "python $s (rc $r)"
done
finish

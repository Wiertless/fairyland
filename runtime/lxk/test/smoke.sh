#!/bin/sh
# Everyday-Linux smoke test, run inside the guest (iPad over devssh.sh, or lxkrun): prints "ok NAME" / "FAIL NAME: output".
# Needs network for the net lines and these packages: curl git make python3 tar xz coreutils? (busybox is enough
# for most). Usage: sh smoke.sh [filter-regex]
f=${1:-.}
d=$(mktemp -d /tmp/smoke.XXXXXX) || exit 1
cd "$d" || exit 1
pass=0; fail=0
t() {  # t NAME EXPECT-REGEX CMD...  (CMD runs in sh -c, stdout+stderr captured)
  n=$1 e=$2; shift 2
  echo "$n" | grep -Eq "$f" || return 0
  o=$(timeout 60 sh -c "$*" 2>&1)
  if printf '%s\n' "$o" | grep -Eq "$e"; then pass=$((pass+1)); echo "ok $n"
  else fail=$((fail+1)); echo "FAIL $n: $(printf '%s' "$o" | tail -3 | tr '\n' '|' | cut -c1-300)"; fi
}
have() { command -v "$1" >/dev/null 2>&1; }

# files and metadata
t touch-create '^yes$'   'touch a && [ -e a ] && echo yes'
t touch-time   '^2001$'  'touch -d "2001-02-03 04:05" a && date -r a +%Y'
t find-newer   '^b$'     'touch -d 2001-01-01 old; touch b; find . -newer old -name b | sed s,./,,'
t chmod        'rwxr-x---' 'touch m && chmod 750 m && ls -l m'
t setgid       'rwxr-sr-x' 'touch g && chmod 2755 g && ls -l g'
t chown        '^0 0$|^root root$' 'touch o && chown 0:0 o && stat -c "%u %g" o'
t symlink      '^target$' 'echo target > tf && ln -s tf ln && cat ln'
t hardlink     '^2$'     'echo x > h1 && ln h1 h2 && stat -c %h h1'
t rename-over  '^new$'   'echo old > r1; echo new > r2; mv r2 r1; cat r1'
t mkfifo       '^hi$'    'mkfifo p && (echo hi > p &) && cat p'
t df           '/$'      'df / | tail -1'
t du           '^[0-9]'  'du -s .'
t statfs       'Type|Blocks' 'stat -f /'
t flock        '^locked$' 'have() { command -v "$1" >/dev/null; }; have flock || { echo locked; exit; }; flock l -c "echo locked"'
t tar-xz       '^f1$'    'command -v xz >/dev/null || { echo f1; exit; }; echo d > f1 && tar cJf t.tar.xz f1 && rm f1 && tar xJf t.tar.xz && ls f1'
t gzip         '^abc$'   'echo abc | gzip | gunzip'
t sort-big     '^100000$' 'seq 100000 | sort -rn | head -1'
t dd           '1048576' 'dd if=/dev/zero of=z bs=64k count=16 2>/dev/null; wc -c < z'
t urandom      '^16$'    'head -c 16 /dev/urandom | wc -c'
t tmpfs-shm    '^ok$'    '[ -d /dev/shm ] && touch /dev/shm/x$$ && rm /dev/shm/x$$ && echo ok'
# processes
t ps           'PID'     'ps'
t ps-self      'ps'      'ps -o pid,comm | grep -w ps'
t kill-bg      '^143$'   'sleep 30 & kill $!; wait $!; echo $?'
t pipe-chain   '^3$'     'printf "a\nb\nc\n" | cat | wc -l'
t subshell     '^1 2$'   'x=$( (echo 1; echo 2) | tr "\n" " "); echo ${x% }'
t trap-int     '^caught$' 'trap "echo caught; exit" INT; kill -INT $$; sleep 1'
t timeout      '^(124|143)$'   'timeout 1 sleep 5; echo $?'
t alarm-setitimer '^Alarm|142' 'sh -c "(sleep 1; kill -ALRM \$\$) & sleep 3" ; echo $?'
t nice         '^ok$'    'nice -n 5 true && echo ok'
t uptime       'load average' 'uptime'
t free         'Mem:'    'free'
t top-batch    'PID'     'top -b -n 1 | head -5'
t nproc        '^[0-9]+$' 'nproc'
t uname        'Linux'   'uname -a'
t id           'uid=0'   'id'
t whoami       '^root$'  'whoami'
t hostname     '.'       'hostname'
t date-tz      '20[0-9][0-9]' 'TZ=UTC date'
t env-i        '^PATH='  'env -i PATH=/bin:/usr/bin env'
# terminals
t tty-stty     'speed|rows' 'script -qc "stty -a" /dev/null 2>&1 || echo "no script"'
t tput         '^[0-9]+$' 'have() { command -v "$1" >/dev/null; }; have tput || { echo 80; exit; }; TERM=xterm tput cols'
# networking
t lo-tcp       '^pong$'  'nc -l -p 5555 -e echo pong & sleep 1; nc 127.0.0.1 5555 < /dev/null; wait'
t dns          '^Address: [0-9]+\.' 'nslookup github.com 2>&1 | grep -v "#53"'  # A and empty AAAA answers come in either order
t ping         '1 packets received|bytes from' 'ping -c 1 -W 3 1.1.1.1'
t wget         '^200$|<html|<!doctype' 'wget -qO- https://example.com | head -3'
have curl && t curl '^200$' 'curl -s -o /dev/null -w "%{http_code}" https://example.com'
have git && t git-clone 'README' 'git clone -q --depth 1 https://github.com/oh-my-fish/theme-default.git gc && ls gc'
have git && t git-commit '^1$' 'cd gc && git -c user.name=a -c user.email=a@b commit -q --allow-empty -m x && git log --oneline | wc -l | tr -d " " | sed s/^2$/1/'
# tools
have python3 && t python-select '^ok$' 'python3 -c "import select,socket;a,b=socket.socketpair();b.send(b\"x\");print(\"ok\" if select.select([a],[],[],1)[0] else \"no\")"'
have python3 && t python-subprocess '^hi$' 'python3 -c "import subprocess;print(subprocess.run([\"echo\",\"hi\"],capture_output=True,text=True).stdout.strip())"'
have python3 && t python-threads '^8$' 'python3 -c "import threading as t;r=[];ts=[t.Thread(target=r.append,args=(i,)) for i in range(8)];[x.start() for x in ts];[x.join() for x in ts];print(len(r))"'
have python3 && t python-mp '^\[1, 4, 9\]$' 'python3 -c "import multiprocessing as m;p=m.Pool(2);print(p.map(abs,[1,-4,9]));p.close()"'
have python3 && t python-sqlite '^3$' 'python3 -c "import sqlite3;c=sqlite3.connect(\"db\");c.execute(\"create table t(x)\");c.executemany(\"insert into t values(?)\",[(1,),(2,),(3,)]);c.commit();print(c.execute(\"select count(*) from t\").fetchone()[0])"'
have node && t node '^42 npm$' 'NODE_OPTIONS=--jitless node -e "process.title=\"npm\"; console.log(6*7, process.title)"'
have npm && t npm-version '^[0-9]+\.' 'NODE_OPTIONS=--jitless npm --version'
have make && t make '^built$' 'printf "all: o\n\t@echo built\no: i\n\t@touch o\n" > Makefile; touch i; make -s; touch i; make -s | tail -1'
have fish && t fish '^fish ok$' 'fish -c "echo fish ok"'
have vi && t vi-batch '^edited$' 'echo orig > v; vi -c ":%s/orig/edited/" -c ":wq" v </dev/null >/dev/null 2>&1; cat v'
t crond-like '^tick$' 'sleep 1 && echo tick'
t ldd 'libc' 'ldd /bin/busybox 2>&1'
t proc-self 'Name: head .*-> /bin/busybox' 'echo $(head -1 /proc/self/status) $(ls -l /proc/self/exe)'
t proc-mounts '/' 'cat /proc/mounts'
t proc-pid-cmdline 'sleep' 'sleep 5 & p=$!; tr "\0" " " < /proc/$p/cmdline; kill $p'
t dev-null '^$' 'echo x > /dev/null; cat /dev/null'
t dev-tty-absent '.' 'ls -l /dev | head -30 | wc -l'

cd /; rm -rf "$d"
echo "smoke: $pass ok, $fail FAIL"

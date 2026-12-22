# rclone between local directories and its web server, restic and borg round trips, 7-Zip with a password
. "$(dirname "$0")/lib2.sh"
export XDG_CACHE_HOME=$D/cache XDG_CONFIG_HOME=$D/config
mkdir -p src/d; dd if=/dev/urandom of=src/d/rnd bs=1M count=16 2>/dev/null; seq 100000 > src/seq
ln -s seq src/link; chmod 600 src/seq
same='diff -r src OUT && [ -L OUT/link ] && [ "$(stat -c %a OUT/seq)" = 600 ] && echo ok'
is rclone ok sh -c 'timeout 100 rclone copy -q --links src rc && timeout 100 rclone check -q --links src rc && echo ok'
bg serve rclone serve http --addr 127.0.0.1:18095 rc
up 18095
is rclone-serve '100000' sh -c 'curl -sS -m 30 http://127.0.0.1:18095/seq | tail -1'
export RESTIC_PASSWORD=pw RESTIC_REPOSITORY=$D/restic
is restic ok sh -c 'timeout 200 restic init >r.log 2>&1 && timeout 200 restic backup src >>r.log 2>&1 && timeout 200 restic check --read-data >>r.log 2>&1 && timeout 200 restic restore latest --target rr >>r.log 2>&1 && '"$(echo "$same" | sed 's,OUT,rr/src,g')"' || tail -20 r.log'
export BORG_PASSPHRASE=pw BORG_BASE_DIR=$D/borgbase
is borg ok sh -c 'timeout 200 borg init -e repokey borg >b.log 2>&1 && timeout 200 borg create -C zstd borg::one src >>b.log 2>&1 && timeout 200 borg check --verify-data borg >>b.log 2>&1 && mkdir bx && (cd bx && timeout 200 borg extract --noxattrs ../borg::one) >>b.log 2>&1 && '"$(echo "$same" | sed 's,OUT,bx/src,g')"' || tail -20 b.log'
is 7zip ok sh -c 'timeout 200 7z a -ppw -mhe=on -snl a.7z ./src >7.log 2>&1 && timeout 200 7z x -ppw -snl -o7x a.7z >>7.log 2>&1 && diff -r src 7x/src && [ -L 7x/src/link ] && echo ok || tail -20 7.log'
finish

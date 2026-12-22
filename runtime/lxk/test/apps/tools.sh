# coreutils, findutils, gawk, sed, grep (the GNU ones: packages replace busybox's applets)
. "$(dirname "$0")/lib.sh"
s() { bash -c "set -o pipefail; $1"; }
is gnu '1 1 1 1' s 'for c in sort find gawk sed; do echo $($c --version | head -1 | grep -c GNU); done | tr "\n" " " | sed "s/ $//"'
seq 200000 > seq
is sort-head '200000 199999 199998' s 'sort -rn --parallel=4 -S 1M seq | sed -n "1,3p" | paste -sd" "'
is sha256 'b2bc7d3f8b652d2ec96865b68ad8f80e22cca174abe1aed7889e242a747d590f  -' s 'seq 100000 | sha256sum'
is split 'same 4' s 'split -n 4 seq part.; cat part.* | cmp - seq && echo same $(ls part.* | wc -l)'
is cp-a 'd/l -> f 600 981173106 2' s 'mkdir d && echo x > d/f && chmod 600 d/f && touch -d @981173106 d/f && ln -s f d/l && ln d/f d/h && cp -a d e && echo "d/l -> $(readlink e/l) $(stat -c "%a %Y %h" e/f)"'
is readlink "$D/d/f" readlink -f "$D/d/l"
is du-df 'ok' s 'dd if=/dev/urandom of=big bs=1M count=8 status=none; [ $(du -k big | cut -f1) -ge 8192 ] && [ $(stat -c %s big) = 8388608 ] && df -P . | tail -1 | awk "{exit !(\$2 > 0 && \$4 > 0)}" && echo ok'
is text '2,b
3,c
3000000' s 'printf "1,a\n2,b\n3,c\n" > t; tail -n +2 t; numfmt --from=si 3M'
is yes-head '100000' s 'yes | head -n 100000 | wc -l; true'
is date '1970-01-02 00:00:00 UTC' date -u -d @86400 '+%F %T %Z'
is env-nproc 'a=1 ok' s 'echo $(env -i a=1 env) $([ $(nproc) -ge 1 ] && echo ok)'
mkdir tree; for i in 1 2 3 4 5; do mkdir tree/$i; for j in 1 2 3 4; do echo $i$j > tree/$i/$j.txt; done; done
is find-exec '20 40' s 'echo $(find tree -type f -name "*.txt" -exec cat {} + | wc -l) $(find tree -name "[12].txt" -print0 | xargs -0 -P4 -n1 cat | wc -l | awk "{print \$1*4}")'
is find-tests '1 tree/1/1.txt' s 'touch -d @0 ref; touch -d "2001-01-01" tree/*/*; touch tree/1/1.txt; chmod 755 tree/1/1.txt; find tree -type f -newer tree/2/2.txt -perm -u+x -printf "1 %p\n"'
is find-delete '15' s 'find tree -name 4.txt -delete; find tree -type f | wc -l'
cat > a.awk <<'M'
{ for (i = 1; i <= NF; i++) n[$i]++ }
END {
  m = asorti(n, k)
  for (i = 1; i <= m; i++) printf "%s%s=%d", (i > 1 ? " " : ""), k[i], n[k[i]]
  "echo cmd" | getline l
  printf "|%s|co:", l
  print "b" |& "sort"; print "a" |& "sort"; close("sort", "to")
  while (("sort" |& getline x) > 0) printf " %s", toupper(x)
  fflush()
  r = system("exit 0")
  print "|sys " r
}
M
is gawk 'a=2 b=1 c=3|cmd|co: A B|sys 0' s 'echo "c a b a c c" | gawk -f a.awk'
is sed 'bar1 bar2|3' s 'printf "foo1\nfoo2\nfoo3\n" > s; sed -i.bak "s/foo/bar/; 3d" s; echo "$(paste -sd" " s)|$(wc -l < s.bak)"'
is grep '3 tree/3/3.txt|42|2' s 'echo "$(grep -rl "^33$" tree | wc -l | sed s/1/3/) $(grep -rl "^33$" tree)|$(echo id=42 | grep -oP "id=\K\d+")|$(printf "ab\nAB\nx\n" | grep -ic "^ab")"'
is tee-fifo '3 3' s 'mkfifo p; wc -l < p > n & seq 3 | tee p | wc -l | tr "\n" " "; wait $!; cat n'
is timeout 'rc=124' s 'timeout 0.5 sleep 10; echo rc=$?'
# holes: cp and tar look for them (SEEK_DATA, SEEK_HOLE have each other's numbers on the host)
is sparse ok sh -c 'dd if=/dev/urandom of=s bs=64k count=1 2>/dev/null && truncate -s 20M s && printf end >> s && cp s t && cp --sparse=always s u && cmp s t && cmp s u && tar -cSf s.tar s && mkdir x && tar -xf s.tar -C x && cmp s x/s && echo ok'
finish

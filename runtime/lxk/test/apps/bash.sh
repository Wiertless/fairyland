# bash: arrays, process substitution, coproc, job control in a script, traps, [[ =~ ]]
. "$(dirname "$0")/lib.sh"
b() { bash -c "$1"; }
is arrays '3 c b a k=v x=y 2:b c' b 'a=(a b c); declare -A m=([k]=v [x]=y); r=(); for ((i=${#a[@]}-1; i>=0; i--)); do r+=("${a[i]}"); done
keys=$(for k in "${!m[@]}"; do echo "$k=${m[$k]}"; done | sort | tr "\n" " "); s=("${a[@]:1}"); echo "${#a[@]} ${r[*]} ${keys}${#s[@]}:${s[*]}"'
is procsub '< b
> c' b 'diff <(printf "a\nb\n") <(printf "a\nc\n") | grep "^[<>]"'
is procsub-out 'HI THERE' b 'echo hi there > >(tr a-z A-Z > up); wait $!; cat up'
is coproc 'got one
got two
rc=0' b 'coproc UP { while read -r l; do echo "got $l"; done; }; pid=$UP_PID
for w in one two; do echo $w >&"${UP[1]}"; read -r -t 10 -u "${UP[0]}" x; echo "$x"; done
eval "exec ${UP[1]}>&-"; wait $pid; echo rc=$?'
is jobs '2
rc=143
stopped 1
running 1
rc=143' b 'set -m; sleep 30 & sleep 31 & jobs -p | wc -l; kill %1; wait %1 2>/dev/null; echo rc=$?
kill -STOP %2; for i in $(seq 50); do [ -n "$(jobs -s)" ] && break; sleep 0.1; done; echo stopped $(jobs -s | grep -c Stopped)
kill -CONT %2; for i in $(seq 50); do [ -n "$(jobs -r)" ] && break; sleep 0.1; done; echo running $(jobs -r | grep -c Running)
kill %2; wait %2 2>/dev/null; echo rc=$?'
is wait-n '7 3' b '(sleep 1; exit 3) & (sleep 0.2; exit 7) & wait -n; a=$?; wait -n; echo $a $?'
is traps 'err 1
usr1
int
bye 5
rc=5' b 'bash -c '\''trap "echo bye \$?" EXIT; trap "echo err \$?" ERR; trap "echo usr1" USR1; trap "echo int" INT; false; kill -USR1 $$; kill -INT $$; exit 5'\''; echo rc=$?'
is trap-wait 'term while waiting 143' b 'trap "echo -n term while waiting; " TERM; sleep 30 & p=$!; (sleep 0.3; kill -TERM $$) & wait $p; r=$?; kill $p; echo " $r"'
is regex '1-24 no' b '[[ v1.24.3 =~ ^v([0-9]+)\.([0-9]+) ]] && echo -n ${BASH_REMATCH[1]}-${BASH_REMATCH[2]}; [[ abc =~ ^[0-9]+$ ]] || echo " no"'
is pipefail '1 0 1 0' b 'set -o pipefail; false | true; r=$?; set +o pipefail; false | true; s=$?; false | true; echo $r $s ${PIPESTATUS[@]}'
is mapfile '3 line2 HERE 142' b 'mapfile -t l < <(printf "line1\nline2\nline3\n"); read -r h <<< HERE; read -t 0.3 x < <(sleep 2); echo ${#l[@]} ${l[1]} $h $?'
is subshell-pipe '5000050000' b 'seq 100000 | while read -r n; do ((s+=n)); ((n==100000)) && echo $s; done'
finish

# zsh and fish: scripts, and interactive use (completion, job control) on a terminal
. "$(dirname "$0")/lib2.sh"
cat > s.zsh <<'M'
a=(c a b); print ${(o)a}
typeset -A h; h[k]=v; print ${(k)h} ${h[k]}
diff <(print x) <(print x) && print same
cat =(print tmpfile)
touch q1 q2; print q<->
coproc tr a-z A-Z; print -p hello; read -p line; print $line; coproc exit; 
zmodload zsh/datetime zsh/system; (( EPOCHSECONDS > 1000000000 )) && print time
print $(( 2**10 )) $(print sub) | read -r x y; print $x-$y
TRAPUSR1() { print trapped }; kill -USR1 $$
M
is zsh-script 'a b c
k v
same
tmpfile
q1 q2
HELLO
time
1024-sub
trapped' zsh -f s.zsh
touch completeme_zz
zsh_tty() {
  term z "zsh -f" && see z '#' && key z 'PS1="Z> "' Enter && key z 'ls comple' Tab && see z 'ls completeme_zz' && key z Enter &&
  key z 'sleep 100' Enter && sleep 1 && key z C-z && see z 'suspended' && key z bg Enter && see z 'continued' &&
  key z 'kill %1; wait; echo done-$((1+1))' Enter && see z '^done-2' && key z exit Enter && ended z
}
chk zsh-tty zsh_tty

cat > s.fish <<'M'
set a c a b; printf '%s ' (printf '%s\n' $a | sort); echo
string upper abc
math "6 * 7"
echo (echo sub) | read x; echo $x
function f --argument n; echo f-$n; end; f 1
cat (echo psub | psub)
sleep 0.2 & wait; echo waited $status
for i in (seq 3); echo -n $i; end; echo
M
is fish-script 'a b c 
ABC
42
sub
f-1
psub
waited 0
123' fish --no-config s.fish
fish_tty() {
  term f "fish --no-config" && see f '#' 60 && key f 'echo f-(math 40+2)' Enter && see f '^f-42' && key f 'ls comple' Tab && sleep 1 &&
  see f 'ls completeme_zz' && key f Enter && key f 'sleep 100' Enter && sleep 1 && key f C-z && see f 'stopped' &&
  key f 'bg; kill %1; echo done-(math 1+1)' Enter && see f '^done-2' && key f exit Enter && sleep 1 && { key f exit Enter 2>/dev/null || true; } && ended f
}
chk fish-tty fish_tty
finish

# vim and neovim: scripted, on a terminal (:!, job control, :terminal), neovim's RPC server
. "$(dirname "$0")/lib2.sh"
printf 'alpha\nbeta\ngamma\n' > f
is vim-batch 'ALPHA beta-x gamma' sh -c "vim -N -u NONE -i NONE -es -c '1s/alpha/ALPHA/' -c '2s/\$/-x/' -c wq f </dev/null; echo \$(cat f)"
is vim-system 'from-system' sh -c "vim -N -u NONE -i NONE -es -c 'call writefile([trim(system(\"echo from-system\"))], \"s\")' -c q </dev/null; cat s"
vim_tty() {
  term v "vim -N -u NONE -i NONE t.txt" && see v 't.txt' && key v i && key v 'typed in vim' && key v Escape &&
  key v ':w' Enter && see v 'written' && key v ':!echo sh-$((40+2))' Enter && see v '^sh-42' && key v Enter &&
  key v ':q' Enter && ended v && cat t.txt
}
is vim-tty 'typed in vim' vim_tty
vim_jobs() {
  term j "PS1='J> ' sh" && see j 'J>' && key j 'vim -N -u NONE -i NONE j.txt' Enter && see j '^~' && key j C-z && see j 'Stopped' &&
  key j fg Enter && see j '^~' && key j ':q' Enter && see j 'J>' && key j 'echo rc-$?' Enter && see j '^rc-0'
}
chk vim-suspend vim_jobs
vim_term() {
  term t "vim -N -u NONE -i NONE" && see t '^~' && key t ':terminal' Enter && sleep 1 && key t 'echo vt-$((2+3))' Enter &&
  see t '^vt-5' && key t exit Enter && sleep 1 && key t ':qa!' Enter && ended t
}
chk vim-terminal vim_term

nv="nvim -u NONE -i NONE"
is nvim-headless '42' sh -c "$nv --headless -c 'lua io.write(6*7)' -c 'qa!' </dev/null"
cat > jobs.lua <<'M'
local a = vim.system({'sh', '-c', 'echo sys-$((1+1))'}):wait(20000)
local got = {}
local j = vim.fn.jobstart({'sh', '-c', 'read x; echo job-$x'}, {stdout_buffered = true,
  on_stdout = function(_, d) got = d end})
vim.fn.chansend(j, 'in\n')
local r = vim.fn.jobwait({j}, 20000)
local t = 0
vim.defer_fn(function() t = 1 end, 50)
vim.wait(5000, function() return t == 1 end)
io.write(vim.trim(a.stdout), ' ', got[1], ' ', r[1], ' timer', t)
M
is nvim-jobs 'sys-2 job-in 0 timer1' sh -c "$nv --headless -c 'luafile jobs.lua' -c 'qa!' </dev/null"
nvim_tty() {
  term n "$nv n.txt" && see n 'n.txt' && key n i && key n 'typed in nvim' && key n Escape && key n ':wq' Enter && ended n && cat n.txt
}
is nvim-tty 'typed in nvim' nvim_tty
nvim_term() {
  term m "$nv" && see m '^~' && key m ':terminal' Enter && sleep 1 && key m i && key m 'echo nt-$((3+4))' Enter && see m '^nt-7' &&
  key m exit Enter && sleep 1 && key m Enter && key m ':qa!' Enter && ended m
}
chk nvim-terminal nvim_term
nvim_rpc() {
  bg server $nv --headless --listen "$D/nv.sock"
  wait_for 30 test -S nv.sock && timeout 20 $nv --headless --server "$D/nv.sock" --remote-expr '6*7' 2>&1
}
is nvim-rpc '42' nvim_rpc
finish

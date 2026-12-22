# Ruby, Lua and PHP (cli). PHP's PCRE JIT is switched off (pcre.jit=0): no JITs by design
. "$(dirname "$0")/lib2.sh"
cat > t.rb <<'M'
require 'socket'
require 'digest'
q = Queue.new
ts = 16.times.map { |i| Thread.new { q << i } }
ts.each(&:join)
puts 16.times.sum { q.pop }
r, w = IO.pipe
pid = fork { r.close; w.write "forked"; exit 3 }
w.close
s = r.read
Process.wait pid
puts "#{s} #{$?.exitstatus}"
puts IO.popen(['tr', 'a-z', 'A-Z'], 'r+') { |io| io.write 'popen'; io.close_write; io.read }
srv = TCPServer.new('127.0.0.1', 0)
t = Thread.new { c = srv.accept; c.write "tcp"; c.close }
puts TCPSocket.new('127.0.0.1', srv.addr[1]).read
t.join
r, w = IO.pipe
Process.wait spawn('sh', '-c', 'echo spawned', out: w)
w.close
puts r.read
puts `echo back`.strip
got = false
trap(:USR1) { got = true }
Process.kill :USR1, Process.pid
sleep 0.2
puts got
puts Digest::SHA256.hexdigest('x')[0, 8]
M
is ruby '120
forked 3
POPEN
tcp
spawned
back
true
2d711642' ruby t.rb
cat > t.lua <<'M'
local co = coroutine.wrap(function() for i = 1, 3 do coroutine.yield(i) end end)
print(co() + co() + co())
local p = io.popen("echo popen"); print(p:read("l")); p:close()
print(select(3, os.execute("exit 4")))
local f = assert(io.open("o", "w")); f:write("file"); f:close()
for l in io.lines("o") do print(l) end
print(("a,b,c"):gsub(",", " "))
M
is lua '6
popen
4
file
a b c	2' lua5.4 t.lua
cat > t.php <<'M'
<?php
preg_match('/(\d+)-(\d+)/', 'x 12-34', $m); echo "$m[1] $m[2]\n";
$p = pcntl_fork();
if (!$p) exit(5);
pcntl_waitpid($p, $st); echo pcntl_wexitstatus($st), "\n";
$s = stream_socket_server('tcp://127.0.0.1:0');
$c = stream_socket_client('tcp://' . stream_socket_get_name($s, false));
$a = stream_socket_accept($s); fwrite($a, "tcp\n"); echo fgets($c);
$h = proc_open(['tr', 'a-z', 'A-Z'], [['pipe', 'r'], ['pipe', 'w']], $io);
fwrite($io[0], 'proc'); fclose($io[0]); echo stream_get_contents($io[1]), ' ', proc_close($h), "\n";
pcntl_async_signals(true);
pcntl_signal(SIGALRM, function () { echo "alarm\n"; });
pcntl_alarm(1); sleep(3);
echo shell_exec('echo shell');
M
is php '12 34
5
tcp
PROC 0
alarm
shell' php84 -d pcre.jit=0 t.php
finish

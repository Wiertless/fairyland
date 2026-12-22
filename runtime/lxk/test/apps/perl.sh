# perl: hashes/regex, fork + waitpid, pipes, sockets, signals, file locks
. "$(dirname "$0")/lib.sh"
cat > t.pl <<'M'
use strict; use warnings;
use IO::Socket::INET; use IPC::Open3; use Fcntl qw(:flock); use POSIX qw(:sys_wait_h SIGALRM);
my %h; $h{$_}++ for "to be or not to be" =~ /\w+/g;
print join(" ", map {"$_=$h{$_}"} sort keys %h), "\n";
my @k; for my $i (1..5) { my $p = fork // die; if (!$p) { exit $i } push @k, $p }
my $s = 0; for (@k) { waitpid $_, 0; $s += $? >> 8 } print "fork $s\n";
open my $r, '-|', 'seq', '3' or die; print "pipe ", join(",", map { chomp; $_ } <$r>), "\n"; close $r;
my $pid = open3(my $in, my $out, undef, 'tr', 'a-z', 'A-Z'); print $in "open3\n"; close $in; print scalar <$out>; waitpid $pid, 0;
my $l = IO::Socket::INET->new(LocalAddr => '127.0.0.1', LocalPort => 0, Listen => 1) or die "listen: $!";
if (!fork) { my $c = IO::Socket::INET->new(PeerAddr => '127.0.0.1', PeerPort => $l->sockport) or die; print $c "over tcp\n"; exit }
my $c = $l->accept; print scalar <$c>; wait;
local $SIG{ALRM} = sub { print "alarm\n" }; alarm 1; select(undef, undef, undef, 2);
open my $f, '>', 'lock' or die; flock $f, LOCK_EX or die;
if (!fork) { open my $g, '>', 'lock'; print flock($g, LOCK_EX|LOCK_NB) ? "got\n" : "held\n"; exit } wait;
print "backtick ", `echo shell-$$ | cut -d- -f1`;
M
is perl 'be=2 not=1 or=1 to=2
fork 15
pipe 1,2,3
OPEN3
over tcp
alarm
held
backtick shell' perl t.pl
finish

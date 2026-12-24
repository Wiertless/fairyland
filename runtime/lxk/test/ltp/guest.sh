# For ../quick.sh: the guest tests about bad addresses and lost signals, with the build that checks locks (LX_LOCKCHECK).
# "BUG" is lxk's own word for a call that ended with a lock held
for i in badptr efault faults syscalls mqueue sigstorm seqpacket xattr events inotify2 vforkmt; do
	tests "$i"
	! grep "BUG" "$w/err" | sort | uniq -c | head -5 | grep . || fail=1
done

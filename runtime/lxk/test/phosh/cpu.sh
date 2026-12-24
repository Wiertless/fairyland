# cpu.sh SECONDS: CPU time every process used meanwhile, in ms per second (10 = 1 % of a core), most first
snap() { cat /proc/[0-9]*/stat 2>/dev/null | awk '{ c = $0; sub(/^[0-9]+ \(/, "", c); sub(/\) .*/, "", c); r = $0; sub(/.*\) /, "", r); split(r, a, " "); print $1, (a[12] + a[13]) * 10, c }'; }
snap > /tmp/cpu1; sleep $1; snap > /tmp/cpu2
awk -v s=$1 'NR == FNR { t[$1] = $2; next } { d = $2 - ($1 in t ? t[$1] : 0); all += d; if (d > 0 && $3 != "cat" && $3 != "awk") printf "%7.1f %5d %s\n", d / s, $1, $3 }
	END { printf "%7.1f     - all\n", all / s }' /tmp/cpu1 /tmp/cpu2 | sort -rn

# sourced by every app check: prints RUN/PASS/FAIL per check (a hang shows as a RUN without a result), exit 1 if any
# failed. Runs unchanged on real Alpine (apps.sh --native): every expected result is what Linux gives.
A=$(cd "$(dirname "$0")" && pwd)
D=/tmp/apps/$(basename "$0" .sh); rm -rf "$D"; mkdir -p "$D"; chmod 755 /tmp/apps "$D"; cd "$D" || exit 1
fails=0
ok() { echo "PASS $1"; }
bad() { echo "FAIL $1"; fails=1; }
# is NAME WANT CMD...: CMD must exit 0 and print exactly WANT (stderr included)
is() {
  n=$1; want=$2; shift 2; echo "RUN  $n"
  got=$("$@" 2>&1); rc=$?
  if [ $rc = 0 ] && [ "$got" = "$want" ]; then ok "$n"
  else bad "$n (rc $rc)"; printf '%s\n' "$want" | head -8 | sed 's/^/  want: /'; printf '%s\n' "$got" | head -25 | sed 's/^/  got:  /'; fi
}
# wait_for SECONDS CMD...: until CMD succeeds
wait_for() { i=$(($1 * 10)); shift; until "$@" >/dev/null 2>&1; do i=$((i - 1)); [ $i -gt 0 ] || return 1; sleep 0.1; done; }
# alive PID: running (a zombie nobody has reaped yet is not)
alive() { [ -e /proc/$1/status ] && ! grep -qs '^State:.Z' /proc/$1/status && [ -e /proc/$1/status ]; }
finish() { exit $fails; }

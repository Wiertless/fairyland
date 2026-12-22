# dnsmasq on a high port: own records over UDP and TCP, a hosts file reread on SIGHUP
. "$(dirname "$0")/lib2.sh"
echo '10.9.8.7 one.lan' > hosts
bg dnsmasq dnsmasq -k --conf-file=/dev/null --port=15353 --listen-address=127.0.0.1 --bind-interfaces --no-resolv \
  --no-hosts --addn-hosts="$D/hosts" --address=/test.lan/10.1.2.3 --user=root --pid-file="$D/pid" --log-queries --log-facility=-
up 15353
q() { drill -p 15353 "$@" @127.0.0.1 | awk '!/^;/ && ($4 == "A" || $4 == "PTR") {print $5}'; }
is wildcard '10.1.2.3' q any.test.lan A
is hosts '10.9.8.7' q one.lan A
is reverse 'one.lan.' q -x 10.9.8.7
is tcp '10.9.8.7' q -t one.lan A
is reload '10.9.8.8' sh -c 'echo "10.9.8.8 two.lan" >> hosts; kill -HUP $(cat pid); sleep 1; drill -p 15353 two.lan @127.0.0.1 | awk "!/^;/ && \$4 == \"A\" {print \$5}"'
finish

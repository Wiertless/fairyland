# apk inside the guest: update, add packages with pre/post-install scripts and triggers, run them, del.
# Runs last: add upgrades busybox too. fzf: a stock Go binary, converted on its first exec
. "$(dirname "$0")/lib.sh"
P="dnsmasq shared-mime-info busybox-extras fzf"
is update ok sh -c 'apk update >log 2>&1 && echo ok || cat log'
is add ok sh -c "apk add $P >add.log 2>&1 && echo ok || cat add.log"
grep -E 'Executing|ERROR|WARNING' add.log | sed 's/^/  /'
is scripts-ran '2' sh -c 'grep -cE "Executing (dnsmasq-[^ ]*\.pre-install|busybox-extras-[^ ]*\.post-install)" add.log'
is triggers-ran ok sh -c 'grep -q "Executing busybox-.*\.trigger" add.log && grep -q "Executing shared-mime-info-.*\.trigger" add.log && echo ok'
is user 'dnsmasq dnsmasq' sh -c 'echo $(id -un dnsmasq) $(id -gn dnsmasq)'
is mime-db ok sh -c '[ -s /usr/share/mime/mime.cache ] && grep -q "text/x-csrc" /usr/share/mime/globs && echo ok'
is applet-links '/bin/busybox-extras' readlink -f /usr/sbin/telnetd
is run-extras '200' sh -c 'mkdir w && echo hi > w/index.html && httpd -p 127.0.0.1:18082 -h w && sleep 1 && wget -q -S -O /dev/null http://127.0.0.1:18082/ 2>&1 | grep -o "200" | head -1; kill $(pidof httpd)'
is run-dnsmasq 'Dnsmasq' sh -c 'dnsmasq --version | sed -n "1s/ .*//p"'
is run-go 'bb' sh -c 'printf "a\nbb\nc\n" | fzf -f bb'
is info 'fzf' sh -c 'apk info -L fzf | grep -q usr/bin/fzf && echo fzf'
is del ok sh -c "apk del $P >del.log 2>&1 && echo ok || cat del.log"
is gone 'gone 1' sh -c '[ ! -e /usr/bin/fzf ] && [ ! -e /usr/sbin/dnsmasq ] && [ ! -L /usr/sbin/telnetd ] && echo gone $(apk info -e busybox | wc -l)'
is audit '0' sh -c 'apk fix >fix.log 2>&1; grep -c ERROR fix.log; true'
finish

#!/bin/sh
# Off-device test for the S1/S2 signer. Needs: cc, openssl (+devel), llvm-objdump. Run in the dev toolbox.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
cc -std=c17 -D_DEFAULT_SOURCE -Wall -Wextra -O1 -I"$here/../Sources/Spikes/include" -o "$out/sign_test" "$here/sign_test.c" "$here/../Sources/Spikes/sign.c" -lcrypto
openssl req -x509 -newkey rsa:2048 -nodes -days 1 -keyout "$out/key.pem" -outform DER -out "$out/cert.der" \
	-subj "/CN=Apple Development: Test/OU=TEAMID1234/O=Test/C=US" 2>/dev/null
"$out/sign_test" "$out/key.pem" "$out/cert.der" "$out"
for f in elf macho; do
	# Detached CMS must verify against the CodeDirectory with the leaf cert (chain trust not checked here).
	openssl cms -verify -binary -inform DER -in "$out/$f.cms" -content "$out/$f.cd" -noverify -out /dev/null
done
llvm-objdump --macho --private-headers "$out/macho.bin" | grep -E 'cmd LC_|segname|platform' >/dev/null
llvm-objdump --macho --exports-trie "$out/macho.bin" | grep -q '_s1_answer'
llvm-objdump --macho -d "$out/macho.bin" | grep -q 'mov	w0, #0x2a'
echo "signer self-test OK"

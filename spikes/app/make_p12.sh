#!/bin/sh
# Bundles xtool's development identity (cert + private key) into the app as a .p12, so S1/S2 sign with the same
# team as the app itself. The output is a secret: it's gitignored. Don't share an IPA built with it.
# Usage: sh make_p12.sh TEAMID
set -eu
team=$1
src=$HOME/.config/xtool/data/$team
out=$(dirname "$0")/Sources/FairySpikes/Resources/dev.p12
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
umask 077
python3 -I - "$src" "$tmp" <<'PY'
import plistlib, sys
d = plistlib.load(open(sys.argv[1], "rb"))
open(sys.argv[2] + "/key.pem", "wb").write(d["privateKey"]["data"])
open(sys.argv[2] + "/cert.der", "wb").write(d["certificate"])
PY
openssl x509 -inform DER -in "$tmp/cert.der" -out "$tmp/cert.pem"
openssl x509 -in "$tmp/cert.pem" -noout -subject -enddate
mkdir -p "$(dirname "$out")"
# -legacy: iOS SecPKCS12Import doesn't read OpenSSL 3's default AES/PBKDF2 p12. [VERIFY] on device
openssl pkcs12 -export -legacy -inkey "$tmp/key.pem" -in "$tmp/cert.pem" -passout pass:fairyland -out "$out"
echo "wrote $out"

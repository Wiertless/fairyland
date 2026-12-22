# gnupg with its agent (sign, encrypt), pass with a git history, openssl s_server and s_client
. "$(dirname "$0")/lib2.sh"
export GNUPGHOME=$D/gpg PASSWORD_STORE_DIR=$D/store; mkdir -m 700 gpg
export GIT_AUTHOR_NAME=a GIT_AUTHOR_EMAIL=a@example.com GIT_COMMITTER_NAME=a GIT_COMMITTER_EMAIL=a@example.com
cleanups='gpgconf --kill all 2>/dev/null'
gpg_() { timeout 100 gpg --batch --no-tty -q --pinentry-mode loopback --passphrase '' "$@"; }
git config --global init.defaultBranch main
chk keygen gpg_ --quick-gen-key 'lx <lx@example.com>' default default never
is agent ok sh -c 'gpg-connect-agent "getinfo version" /bye | grep -q "^OK" && [ -S "$(gpgconf --list-dirs agent-socket)" ] && echo ok'
echo secret-message > m
is sign-verify ok sh -c 'gpg --batch -q --detach-sign -o m.sig m && gpg --batch --verify m.sig m 2>v.log && grep -q "Good signature" v.log && echo ok || cat v.log'
is encrypt 'secret-message' sh -c 'gpg --batch -q --trust-model always -r lx@example.com -e -o m.gpg m && gpg --batch -q -d m.gpg'
is symmetric 'secret-message' sh -c 'gpg --batch -q --pinentry-mode loopback --passphrase pp -c -o s.gpg m && gpg --batch -q --pinentry-mode loopback --passphrase pp -d s.gpg'
is pass 'hunter2' sh -c 'pass init lx@example.com >pass.log && pass git init >>pass.log && echo hunter2 | pass insert -e site/me >>pass.log && pass show site/me'
is pass-generate '24 3' sh -c 'pass generate -n new 24 >>pass.log && echo $(pass show new | tr -d "\n" | wc -c) $(pass git log --oneline | grep -c -E "Add|password")'
chk cert openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes -keyout key.pem -out cert.pem -days 2 -subj /CN=localhost -addext subjectAltName=DNS:localhost,IP:127.0.0.1
echo tls-served > index
bg s_server openssl s_server -accept 127.0.0.1:14433 -cert cert.pem -key key.pem -WWW
up 14433
is tls ok sh -c "printf 'GET /index HTTP/1.0\r\n\r\n' | timeout 30 openssl s_client -connect 127.0.0.1:14433 -CAfile cert.pem -verify_return_error -ign_eof >c.log 2>&1; grep -q 'Verify return code: 0' c.log && grep -q tls-served c.log && echo ok || tail -20 c.log"
is curl-tls 'tls-served' curl -sS -m 30 --cacert cert.pem https://127.0.0.1:14433/index
finish

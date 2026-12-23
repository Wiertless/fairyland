# phoc alone: the client foot runs. Echoes a typed line back to a file.
printf '\033[41m%2000s\033[0m\nfoot is up\n' ''
: > /tmp/foot-up
read x
echo "$x" > /tmp/foot-typed
sleep 120

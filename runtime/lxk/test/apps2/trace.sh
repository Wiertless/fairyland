# run by apps.sh after a failure, with every syscall logged to stderr: the failed script once more (cut off early)
case $1 in
*) LXK_STRACE=1 sh "$(dirname "$0")/$1.sh" ;;
esac

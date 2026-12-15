# lxk has no Linux namespaces: glycin (gdk-pixbuf image loading) would try bubblewrap and fail
export GLYCIN_DISABLE_SANDBOX=1
# No JIT in default mode (no writable+executable memory): V8 dies with SIGILL unless jitless. Children inherit it.
case " $NODE_OPTIONS " in *" --jitless "*) ;; *) export NODE_OPTIONS="--jitless${NODE_OPTIONS:+ $NODE_OPTIONS}";; esac

# lxk has no Linux namespaces: glycin (gdk-pixbuf image loading) would try bubblewrap and fail
export GLYCIN_DISABLE_SANDBOX=1
# No JIT in default mode (no writable+executable memory): V8 dies with SIGILL unless jitless. Children inherit it.
case " $NODE_OPTIONS " in *" --jitless "*) ;; *) export NODE_OPTIONS="--jitless${NODE_OPTIONS:+ $NODE_OPTIONS}";; esac
# Firefox would switch on its own sandbox now that lxk has seccomp: every file its pages open then takes a trap and a
# round trip to another process. Off until it has been tried on the iPad ([VERIFY], docs/IPAD_TESTS.md)
export MOZ_FAKE_NO_SANDBOX=1

# lxk has no Linux namespaces: glycin (gdk-pixbuf image loading) would try bubblewrap and fail
export GLYCIN_DISABLE_SANDBOX=1

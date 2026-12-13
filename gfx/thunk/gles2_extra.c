// Hand-written part of libGLESv2.so.2 (included at the end of the generated file).

// libEGL's eglGetProcAddress asks here for gl* names.
LX_EXPORT void *lxgl_proc(const char *name) { return lx_proc_find(lx_procs, sizeof lx_procs / sizeof *lx_procs, name); }

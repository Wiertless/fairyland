#!/usr/bin/env python3
"""Guest-side GL/EGL thunk generator (ARCHITECTURE §6, M6).

Reads the Khronos registry (egl.xml, gl.xml) and writes one C file per guest library. Each exported entry point
fetches the host (ANGLE) function for its index from lxk's per-process table (lx_abi.h LX_THREAD_GL; resolved by name
on first use) and calls it directly: guest and host share the process, so pointers pass through.

The guest is compiled for AAPCS64 (Linux) and the host function follows Apple's arm64 ABI. They differ in two ways
that matter here (GL/EGL have no variadics or structs by value):
  - Apple callees expect integer arguments narrower than 32 bits zero/sign-extended to 32 bits (Linux: upper bits
    unspecified): those parameters are declared as 32-bit in the host prototype, so the guest compiler extends them.
  - Stack arguments: Apple packs them at their natural size and alignment, Linux uses one 8-byte slot each. When a
    function has stack arguments, the guest packs them into 64-bit words laid out the Apple way and passes those
    words as the only stack arguments (integer registers padded to 8 first).

Usage: thunkgen.py egl EGL_XML OUT.c | thunkgen.py gles2 GL_XML OUT.c | thunkgen.py --selftest
"""
import sys
import xml.etree.ElementTree as ET

EGL_BASE, GL_BASE, SLOTS = 2, 1024, 8192 - 16  # lx_abi.h LX_GL_EGL_BASE, LX_GL_GL_BASE, LX_GL_LXK_BASE

# registry type -> (class, size, signed). class 'i' = integer/pointer register, 'f' = FP register.
TYPES = {}
for t in "GLenum GLbitfield GLuint EGLBoolean EGLenum".split():
    TYPES[t] = ("i", 4, False)
for t in "GLint GLsizei GLfixed GLclampx EGLint EGLNativeFileDescriptorKHR".split():
    TYPES[t] = ("i", 4, True)
for t in "GLboolean GLubyte".split():
    TYPES[t] = ("i", 1, False)
TYPES["GLbyte"] = ("i", 1, True)
TYPES["GLshort"] = ("i", 2, True)
for t in "GLushort GLhalf GLhalfNV".split():
    TYPES[t] = ("i", 2, False)
for t in "GLfloat GLclampf".split():
    TYPES[t] = ("f", 4, True)
for t in "GLdouble GLclampd".split():
    TYPES[t] = ("f", 8, True)
for t in ("GLint64 GLint64EXT GLintptr GLsizeiptr GLintptrARB GLsizeiptrARB GLvdpauSurfaceNV EGLAttrib EGLAttribKHR "
          "EGLsizeiANDROID EGLnsecsANDROID").split():
    TYPES[t] = ("i", 8, True)
for t in "GLuint64 GLuint64EXT GLhandleARB EGLTime EGLTimeKHR EGLTimeNV EGLuint64KHR EGLuint64NV".split():
    TYPES[t] = ("i", 8, False)
# opaque handles: declared void * in the thunks
HANDLES = set("GLsync GLeglImageOES GLeglClientBufferEXT EGLDisplay EGLConfig EGLSurface EGLContext EGLClientBuffer "
              "EGLImage EGLImageKHR EGLSync EGLSyncKHR EGLSyncNV EGLStreamKHR EGLObjectKHR EGLLabelKHR EGLDeviceEXT "
              "EGLOutputLayerEXT EGLOutputPortEXT EGLNativeDisplayType EGLNativeWindowType EGLNativePixmapType "
              "__eglMustCastToProperFunctionPointerType".split())
# Function pointers the host would call back into guest code: passed as NULL (callbacks into the guest are not
# supported yet; shortcut: a debug callback is never called, upgrade = a host trampoline that enters the guest)
CALLBACKS = set("GLDEBUGPROC GLDEBUGPROCKHR GLDEBUGPROCARB GLDEBUGPROCAMD GLVULKANPROCNV EGLDEBUGPROCKHR "
                "EGLSetBlobFuncANDROID EGLGetBlobFuncANDROID".split())
for t in CALLBACKS:
    TYPES[t] = ("i", 8, False)
# Hand-written in gfx/thunk/<lib>_extra.c (they still get a static lxh_<name> host call)
OVERRIDES = {
    "egl": set("eglGetDisplay eglGetPlatformDisplay eglGetPlatformDisplayEXT eglGetProcAddress eglQueryString "
               "eglCreateWindowSurface eglCreatePlatformWindowSurface eglCreatePlatformWindowSurfaceEXT "
               "eglCreatePixmapSurface eglCreatePlatformPixmapSurface eglCreatePlatformPixmapSurfaceEXT "
               "eglCreateImage eglCreateImageKHR eglDestroyImage eglDestroyImageKHR eglQueryDmaBufFormatsEXT "
               "eglQueryDmaBufModifiersEXT eglMakeCurrent eglGetCurrentSurface eglQuerySurface eglSurfaceAttrib "
               "eglDestroySurface eglSwapInterval eglSwapBuffers eglSwapBuffersWithDamageKHR "
               "eglSwapBuffersWithDamageEXT".split()),
    "gles2": {"glFlush", "glGetString", "glShaderSource"},
}


def ctype(cls, size, signed, ptr):
    if ptr:
        return "void *"
    if cls == "f":
        return "float" if size == 4 else "double"
    return ("int%d_t" if signed else "uint%d_t") % (size * 8)


def parse_param(el, fn):
    """-> (name, ptype or None, cls, size, signed, is_ptr)"""
    name = el.find("name").text
    text = "".join(el.itertext())
    pt = el.find("ptype")
    ptype = pt.text if pt is not None else None
    rest = text[: text.rfind(name)] + text[text.rfind(name) + len(name):]
    ptr = "*" in rest or "[" in rest or ptype in HANDLES
    if ptr or ptype is None:
        if not ptr and rest.replace("const", "").strip() != "void":
            raise SystemExit("%s: untyped parameter %r" % (fn, text))
        return name, ptype, "i", 8, False, True
    if ptype not in TYPES:
        raise SystemExit("%s: unknown type %s" % (fn, ptype))
    c, s, sg = TYPES[ptype]
    return name, ptype, c, s, sg, False


def apple_layout(params):
    """params: [(cls, size)]. -> (regs: [index], stack: [(index, offset)], stack_bytes). Apple arm64 rules."""
    ngrn = nsrn = off = 0
    regs, stack = [], []
    for i, (c, s) in enumerate(params):
        if c == "i" and ngrn < 8:
            ngrn += 1; regs.append(i)
        elif c == "f" and nsrn < 8:
            nsrn += 1; regs.append(i)
        else:
            off = (off + s - 1) // s * s
            stack.append((i, off)); off += s
    return regs, stack, (off + 7) // 8 * 8


def commands(root, lib):
    """-> sorted list of (name, ret, params) for the library."""
    want = set()
    for f in root.findall("feature"):
        if f.get("api") == lib:
            for r in f.findall("require"):
                if r.get("api") in (None, lib):
                    want |= {c.get("name") for c in r.findall("command")}
    for e in root.find("extensions"):
        if lib in (e.get("supported") or "").split("|"):
            for r in e.findall("require"):
                if r.get("api") in (None, lib):
                    want |= {c.get("name") for c in r.findall("command")}
    out = []
    for c in root.find("commands").findall("command"):
        proto = c.find("proto")
        name = proto.find("name").text
        if name not in want:
            continue
        rt = "".join(proto.itertext())
        rt = rt[: rt.rfind(name)].strip()
        pt = proto.find("ptype")
        if "*" in rt or (pt is not None and pt.text in HANDLES):
            ret = ("i", 8, False, True)
        elif pt is not None:
            if pt.text not in TYPES:
                raise SystemExit("%s: unknown return type %s" % (name, pt.text))
            ret = TYPES[pt.text] + (False,)
        elif rt.replace("const", "").strip() == "void":
            ret = None
        else:
            raise SystemExit("%s: unknown return %r" % (name, rt))
        out.append((name, ret, [parse_param(p, name) for p in c.findall("param")]))
    out.sort()
    return out


def gen(lib, xml_path):
    cmds = commands(ET.parse(xml_path).getroot(), lib)
    base = EGL_BASE if lib == "egl" else GL_BASE
    limit = GL_BASE if lib == "egl" else SLOTS
    assert base + len(cmds) <= limit, "too many commands for the index range"
    o = ["// Generated by gfx/thunkgen/thunkgen.py from the Khronos registry (%s). Do not edit." % xml_path.split("/")[-1],
         '#include "lxthunk.h"', ""]
    procs = []
    for k, (name, ret, params) in enumerate(cmds):
        idx = base + k
        rty = "void" if ret is None else ctype(ret[0], ret[1], ret[2], ret[3])
        decl = ", ".join("%s%s" % (ctype(c, s, sg, p), n if ctype(c, s, sg, p).endswith("*") else " " + n)
                         for n, _, c, s, sg, p in params) or "void"
        rn = rty + ("" if rty.endswith("*") else " ")
        o.append("LX_EXPORT %s%s(%s);" % (rn, name, decl))
        # host prototype + call arguments
        regs, stack, sbytes = apple_layout([(c, s) for _, _, c, s, _, _ in params])
        hp, ha, body = [], [], []
        def promoted(c, s, sg, p):
            return ctype(c, max(s, 4) if c == "i" and not p else s, sg, p)
        ints = [i for i in regs if params[i][2] == "i"]
        flts = [i for i in regs if params[i][2] == "f"]
        for i in ints:
            n, _, c, s, sg, p = params[i]
            hp.append(promoted(c, s, sg, p)); ha.append(n)
        if stack:
            hp += ["uint64_t"] * (8 - len(ints)); ha += ["0"] * (8 - len(ints))
        for i in flts:
            n, _, c, s, sg, p = params[i]
            hp.append(promoted(c, s, sg, p)); ha.append(n)
        if stack:
            body.append("uint64_t s_[%d] = {0};" % (sbytes // 8))
            for i, off in stack:
                n = params[i][0]
                body.append("__builtin_memcpy((char *)s_ + %d, &%s, %d);" % (off, n, params[i][3]))
            hp += ["uint64_t"] * (sbytes // 8); ha += ["s_[%d]" % w for w in range(sbytes // 8)]
        body.append("typedef %s (*F)(%s);" % (rty, ", ".join(hp) or "void"))
        body.append("%s((F)lx_fn(%d, \"%s\"))(%s);" % ("" if ret is None else "return ", idx, name, ", ".join(ha)))
        o.append("static %slxh_%s(%s) {\n\t%s\n}" % (rn, name, decl, "\n\t".join(body)))
        if name not in OVERRIDES[lib]:
            args = ", ".join("0" if pt in CALLBACKS else n for n, pt, *_ in params)
            o.append("%s%s(%s) { %slxh_%s(%s); }" % (rn, name, decl, "" if ret is None else "return ", name, args))
        procs.append((name, idx))
    o.append("")
    o.append("static const struct lx_proc lx_procs[] = {")
    o += ['\t{"%s", (void *)%s, %d},' % (n, n, i) for n, i in procs]
    o.append("};")
    o.append('#include "%s_extra.c"' % lib)
    return "\n".join(o) + "\n", len(cmds)


def selftest():
    # glBlitFramebuffer: 10 x 4-byte ints -> mask, filter packed at 0 and 4 (Linux: 0 and 8)
    assert apple_layout([("i", 4)] * 10) == (list(range(8)), [(8, 0), (9, 4)], 8)
    # glTexSubImage3D: 8 ints in regs, then format, type (4 bytes), pixels (pointer) at 0, 4, 8
    assert apple_layout([("i", 4)] * 10 + [("i", 8)])[1:] == ([(8, 0), (9, 4), (10, 8)], 16)
    # glTexImage2D: 8 ints in regs, pixels at 0
    assert apple_layout([("i", 4)] * 8 + [("i", 8)])[1:] == ([(8, 0)], 8)
    # floats and ints use separate registers: 9 floats + 1 int -> one float on the stack
    assert apple_layout([("f", 4)] * 9 + [("i", 4)]) == (list(range(8)) + [9], [(8, 0)], 8)
    # a byte after an int on the stack packs at offset 4, a short after it aligns to 6
    assert apple_layout([("i", 8)] * 8 + [("i", 4), ("i", 1), ("i", 2)])[1:] == ([(8, 0), (9, 4), (10, 6)], 8)
    print("thunkgen selftest ok")


if __name__ == "__main__":
    if sys.argv[1:] == ["--selftest"]:
        selftest()
    elif len(sys.argv) == 4 and sys.argv[1] in ("egl", "gles2"):
        src, n = gen(sys.argv[1], sys.argv[2])
        open(sys.argv[3], "w").write(src)
        print("thunkgen: %s %d entry points -> %s" % (sys.argv[1], n, sys.argv[3]))
    else:
        raise SystemExit(__doc__)

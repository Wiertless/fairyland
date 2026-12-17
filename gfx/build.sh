#!/bin/sh
# Builds the guest GL/EGL thunk libraries (libEGL.so.1, libGLESv2.so.2 -> ANGLE through lxk) and libgbm.so.1
# (GBM over lxk's DRM dumb buffers) into
# ROOT/usr/lib/fairyland (unconverted; mkroot.sh converts them with the rest). /etc/ld-musl-aarch64.path (overlay)
# puts that directory before /usr/lib, so they win over mesa's. Usage: sh gfx/build.sh ROOT
# Khronos registry XML (Apache-2.0) is fetched at pinned commits and checked by sha256, not vendored.
set -eu
here=$(cd "$(dirname "$0")" && pwd); root=$1
GL_COMMIT=6af574a14089ccfee87efe230ebcdd8742859813   # KhronosGroup/OpenGL-Registry
GL_SHA=b9ca2cfa5c676e901c20d34af3407f1687cde0f1336a5ff7a8974d04c7494ad3
EGL_COMMIT=aa39a34729e6d20b0b982e279c351976a5c91075  # KhronosGroup/EGL-Registry
EGL_SHA=1cd33bcfd8fdfb5352a4b8088d322bdc3d1ecbba5cdbddb2ecce82987eaad31b
sys=$(sh "$here/../rootfs/sysroot.sh" "$root")
k=${FAIRY_WORK:-$HOME/.cache/fairyland}/khronos; mkdir -p "$k"
fetch() {  # fetch URL FILE SHA
  [ -f "$k/$2" ] || { curl -fsSL -o "$k/$2.tmp" "$1" && mv "$k/$2.tmp" "$k/$2"; }
  echo "$3  $k/$2" | sha256sum -c - >/dev/null
}
fetch "https://raw.githubusercontent.com/KhronosGroup/OpenGL-Registry/$GL_COMMIT/xml/gl.xml" gl.xml $GL_SHA
fetch "https://raw.githubusercontent.com/KhronosGroup/EGL-Registry/$EGL_COMMIT/api/egl.xml" egl.xml $EGL_SHA
out=$root/usr/lib/fairyland; mkdir -p "$out"
o=$(mktemp -d)
python3 "$here/thunkgen/thunkgen.py" gles2 "$k/gl.xml" "$o/libGLESv2.c"
python3 "$here/thunkgen/thunkgen.py" egl "$k/egl.xml" "$o/libEGL.c"
cc() {  # -ffixed-x18: no x18 sites for lxconv to rewrite
  clang --target=aarch64-linux-musl --sysroot="$sys" -O2 -fPIC -ffixed-x18 -mno-outline-atomics -fvisibility=hidden \
    -Wall -Wno-unused-function -Wno-unused-parameter -I"$here/thunk" -I"$here/../runtime/include" -c -o "$1" "$2"
}
cc "$o/gles.o" "$o/libGLESv2.c"
cc "$o/egl.o" "$o/libEGL.c"
cc "$o/gbm.o" "$here/thunk/gbm.c"
# -Bsymbolic: the thunks' own name tables (eglGetProcAddress) and internal calls bind to these libraries, not to a
# stock libGL.so.1 another library loaded first (GNOME Settings: its no-op glGetString left windows blank)
ld.lld -shared -Bsymbolic -soname libGLESv2.so.2 -z max-page-size=16384 -o "$out/libGLESv2.so.2" "$o/gles.o" \
  -L"$sys/usr/lib" -L"$sys/lib" -lc
ld.lld -shared -Bsymbolic -soname libEGL.so.1 -z max-page-size=16384 -o "$out/libEGL.so.1" "$o/egl.o" "$out/libGLESv2.so.2" \
  -L"$sys/usr/lib" -L"$sys/lib" -lc
ld.lld -shared -soname libgbm.so.1 -z max-page-size=16384 -o "$out/libgbm.so.1" "$o/gbm.o" \
  -L"$sys/usr/lib" -L"$sys/lib" -lc
rm -rf "$o"
echo "gfx: $(ls "$out" | tr '\n' ' ')-> /usr/lib/fairyland"

#!/usr/bin/env bash
# GPU plan step 1: Mesa 25.0.7 (freedreno a3xx + ir3 + the GL ES state tracker)
# cross-built for armv7-apple-ios6.0, as static libraries under out/mesa/build.
#
#   bash gpu/mesa/build.sh            configure (first time) and build
#   bash gpu/mesa/build.sh clean      start again from the tarball
#
# Mesa itself is never committed: the tarball and tree live in out/mesa. Our
# patches (gpu/mesa/patches, in order) are applied to a fresh tree whenever
# they change. Needs: ninja and bison (Homebrew), out/gpu-venv (meson, mako, PyYAML) and
# the prebuilt zig in out/zig/current (its headers). See gpu/mesa/README.md.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
VER=25.0.7
SHA256=592272df3cf01e85e7db300c449df5061092574d099da275d19e97ef0510f8a6
B=$ROOT/out/mesa
SRC=$B/mesa-$VER
BUILD=$B/build
TC=$ROOT/gpu/toolchain
VENV=$ROOT/out/gpu-venv
# bison 3 (Homebrew, keg-only): macOS ships 2.3, too old for Mesa's grammars.
export PATH="$VENV/bin:$(brew --prefix bison)/bin:$PATH"

[ "${1:-}" = clean ] && rm -rf "$SRC" "$BUILD"
mkdir -p "$B"
cd "$B"
if [ ! -f mesa-$VER.tar.xz ]; then
    curl -sfL -o mesa-$VER.tar.xz https://archive.mesa3d.org/mesa-$VER.tar.xz
fi
echo "$SHA256  mesa-$VER.tar.xz" | shasum -a 256 -c --quiet

PATCHES=$(cat "$ROOT"/gpu/mesa/patches/*.patch | shasum -a 256 | cut -d' ' -f1)
if [ ! -d "$SRC" ] || [ "$(cat "$SRC/.surnia-patches" 2>/dev/null)" != "$PATCHES" ]; then
    rm -rf "$SRC" "$BUILD"
    tar xJf mesa-$VER.tar.xz
    for p in "$ROOT"/gpu/mesa/patches/*.patch; do
        echo "patch: $(basename "$p")"
        patch -s --no-backup-if-mismatch -d "$SRC" -p1 < "$p"
    done
    echo "$PATCHES" > "$SRC/.surnia-patches"
fi

# libatomic (gpu/toolchain/atomic): iOS 6 has none, and armv7 64-bit atomics are libcalls.
mkdir -p "$ROOT/out/gpu-lib"
"$TC/ios6-cc" -O2 -fno-builtin -c "$TC/atomic/atomic.c" -o "$ROOT/out/gpu-lib/atomic.o"
rm -f "$ROOT/out/gpu-lib/libatomic.a"
"$(xcrun -f ar)" rcs "$ROOT/out/gpu-lib/libatomic.a" "$ROOT/out/gpu-lib/atomic.o"
# libios6compat (gpu/toolchain/compat): what iOS 6's libSystem lacks (clock_gettime, ...).
"$TC/ios6-cc" -O2 -fno-builtin -c "$TC/compat/compat.c" -o "$ROOT/out/gpu-lib/compat.o"
rm -f "$ROOT/out/gpu-lib/libios6compat.a"
"$(xcrun -f ar)" rcs "$ROOT/out/gpu-lib/libios6compat.a" "$ROOT/out/gpu-lib/compat.o"
# libdrm_surnia (gpu/drm): libdrm over MSMGPU's user client (GPU plan step 3).
"$TC/ios6-cc" -O2 -Wall -Wextra -Werror -I"$TC/drm/include" -I"$SRC/include" -c "$ROOT/gpu/drm/libdrm_surnia.c" \
    -o "$ROOT/out/gpu-lib/libdrm_surnia.o"
rm -f "$ROOT/out/gpu-lib/libdrm_surnia.a"
"$(xcrun -f ar)" rcs "$ROOT/out/gpu-lib/libdrm_surnia.a" "$ROOT/out/gpu-lib/libdrm_surnia.o"

# The cross file, with this checkout's absolute paths.
CROSS=$B/ios6-armv7.cross
cat > "$CROSS" <<EOF
[binaries]
c = '$TC/ios6-cc'
cpp = '$TC/ios6-c++'
objc = '$TC/ios6-cc'
ar = '$(xcrun -f ar)'
strip = '$(xcrun -f strip)'
pkg-config = 'false'

[built-in options]
c_args = ['-DHAVE_LIBDRM', '-I$SRC/include']
cpp_args = ['-DHAVE_LIBDRM', '-I$SRC/include']

[host_machine]
system = 'darwin'
subsystem = 'ios'
kernel = 'xnu'
cpu_family = 'arm'
cpu = 'armv7'
endian = 'little'
EOF

if [ ! -f "$BUILD/build.ninja" ]; then
    PATH="$VENV/bin:$PATH" meson setup "$BUILD" "$SRC" --cross-file "$CROSS" \
        -Ddefault_library=static -Dbuildtype=release -Db_ndebug=true \
        -Dgallium-drivers=freedreno -Dfreedreno-kmds=msm -Dvulkan-drivers= \
        -Dplatforms= -Dglx=disabled -Degl=disabled -Dgbm=disabled -Dosmesa=false \
        -Dopengl=false -Dgles1=enabled -Dgles2=enabled -Dshared-glapi=enabled \
        -Dllvm=disabled -Dzstd=disabled -Dexpat=disabled -Dxmlconfig=disabled \
        -Dshader-cache=disabled -Dvalgrind=disabled -Dlibunwind=disabled -Dlmsensors=disabled \
        -Dbuild-tests=false -Dtools= -Dperfetto=false -Dvideo-codecs= -Dteflon=false
fi
# Default targets, plus the libraries only Mesa's own drivers (dri, EGL) pull
# in: the GL ES state tracker, GLSL, gallium aux, freedreno's kernel interface.
# Our GLEngine bundle (GPU plan step 4) links them all.
ninja -C "$BUILD" all \
    src/mesa/libmesa.a src/compiler/glsl/libglsl.a src/compiler/glsl/glcpp/libglcpp.a \
    src/compiler/spirv/libvtn.a src/gallium/auxiliary/libgallium.a \
    src/freedreno/drm/libfreedreno_drm.a src/freedreno/ir2/libfreedreno_ir2.a \
    src/freedreno/perfcntrs/libfreedreno_perfcntrs.a \
    src/gallium/winsys/freedreno/drm/libfreedrenowinsys.a src/loader/libloader.a \
    src/util/libxmlconfig.a

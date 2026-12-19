#!/usr/bin/env bash
# GPU plan step 1: Mesa 25.0.7 (freedreno a3xx + ir3 + the GL ES state tracker)
# cross-built for armv7-apple-ios6.0, as static libraries under out/mesa/build.
#
#   bash gpu/mesa/build.sh            configure (first time) and build
#   bash gpu/mesa/build.sh clean      start again from the tarball
#
# Mesa itself is never committed: the tarball and tree live in out/mesa. Our
# patches (gpu/mesa/patches, in order) are applied to a fresh tree whenever
# they change. Needs: zig, meson, ninja, llvm (Homebrew) and out/gpu-venv
# (mako, PyYAML). See gpu/mesa/README.md.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
VER=25.0.7
SHA256=592272df3cf01e85e7db300c449df5061092574d099da275d19e97ef0510f8a6
B=$ROOT/out/mesa
SRC=$B/mesa-$VER
BUILD=$B/build
TC=$ROOT/gpu/toolchain
VENV=$ROOT/out/gpu-venv
LLVM_BIN=$(brew --prefix llvm)/bin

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

# The cross file, with this checkout's absolute paths.
CROSS=$B/ios6-armv7.cross
cat > "$CROSS" <<EOF
[binaries]
c = '$TC/ios6-cc'
cpp = '$TC/ios6-c++'
objc = '$TC/ios6-cc'
ar = '$LLVM_BIN/llvm-ar'
strip = '$LLVM_BIN/llvm-strip'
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
PATH="$VENV/bin:$PATH" ninja -C "$BUILD"

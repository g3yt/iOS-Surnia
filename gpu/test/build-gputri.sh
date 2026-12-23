#!/usr/bin/env bash
# Builds out/surnia_gputri (gpu/test/gputri.c), or with `rdbench` as argument out/surnia_rdbench, against the Mesa libraries of
# `bash gpu/mesa/build.sh`, the libdrm stand-in and the iOS 6 stubs.
set -euo pipefail
P=${1:-gputri}
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
SRC=$ROOT/out/mesa/mesa-25.0.7
B=$ROOT/out/mesa/build
TC=$ROOT/gpu/toolchain
mkdir -p "$ROOT/out/gpu-test"
"$TC/ios6-cc" -O2 -Wall -Werror -std=c11 -DHAVE_LIBDRM -I"$TC/drm/include" \
    -I"$SRC/include" -I"$SRC/src" -I"$B/src" -I"$SRC/src/gallium/include" -I"$SRC/src/gallium/auxiliary" \
    -I"$B/src/gallium/auxiliary" -I"$SRC/src/gallium/winsys/freedreno/drm" -I"$B/src/util" -I"$B/src/compiler" \
    -I"$SRC/src/compiler" -I"$B/src/compiler/nir" -I"$SRC/src/compiler/nir" -I"$SRC/src/mapi" -I"$SRC/src/mesa" \
    -c "$ROOT/gpu/test/$P.c" -o "$ROOT/out/gpu-test/$P.o"
L="src/gallium/winsys/freedreno/drm/libfreedrenowinsys.a src/gallium/drivers/freedreno/libfreedreno.a
   src/freedreno/drm/libfreedreno_drm.a src/freedreno/ir3/libfreedreno_ir3.a src/freedreno/ir2/libfreedreno_ir2.a
   src/freedreno/isa/libir3encode.a src/freedreno/isa/libir3decode.a src/freedreno/common/libfreedreno_common.a
   src/freedreno/fdl/libfreedreno_layout.a src/freedreno/perfcntrs/libfreedreno_perfcntrs.a
   src/gallium/auxiliary/libgallium.a src/compiler/nir/libnir.a src/compiler/libcompiler.a
   src/compiler/isaspec/libisaspec.a src/util/libxmlconfig.a src/util/libmesa_util.a
   src/util/blake3/libblake3.a src/c11/impl/libmesa_util_c11.a"
LIBS=""
for l in $L; do LIBS="$LIBS $B/$l"; done
"$TC/ios6-c++" "$ROOT/out/gpu-test/$P.o" $LIBS "$ROOT/out/gpu-lib/libdrm_surnia.a" \
    "$ROOT/out/gpu-lib/libatomic.a" "$TC/stubs/IOKit.tbd" "$TC/stubs/CoreFoundation.tbd" "$TC/stubs/libz.tbd" \
    -Wl,-dead_strip -Wl,-dead_strip_dylibs -o "$ROOT/out/surnia_$P" 2>&1 | grep -v "built for newer iOS version\|two min versions" || true
test -f "$ROOT/out/surnia_$P"

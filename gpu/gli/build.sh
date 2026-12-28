#!/usr/bin/env bash
# Builds out/gli/SurniaGL, surnia's GL engine (GPU plan step 4), against the
# Mesa build of `bash gpu/mesa/build.sh`: the dispatch is generated from
# gpu/gli/slots.txt and Mesa's API XML (tools/gligen.py); the engine compiles
# with the flags meson used for Mesa's state tracker; the result is a dylib
# for /System/Library/Frameworks/OpenGLES.framework/GLEngine.bundle/SurniaGL.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
SRC=$ROOT/out/mesa/mesa-25.0.7
B=$ROOT/out/mesa/build
TC=$ROOT/gpu/toolchain
O=$ROOT/out/gli
mkdir -p "$O"
python3 -I "$ROOT/tools/gligen.py" "$ROOT/gpu/gli/slots.txt" "$SRC/src/mapi/glapi/gen" "$O/gli_dispatch.c"
# Mesa's own compile line for st_manager.c, minus its file, output and depfile.
FLAGS=$(python3 -I - "$B" <<'PY'
import json, shlex, sys
b = sys.argv[1]
e = next(x for x in json.load(open(b + '/compile_commands.json')) if x['file'].endswith('state_tracker/st_manager.c'))
a = shlex.split(e['command'])[1:]
out, skip = [], 0
for t in a:
    if skip:
        skip -= 1
        continue
    if t in ('-MQ', '-MF', '-o', '-c'):
        skip = 1
        continue
    if t == '-MD' or t.endswith('st_manager.c'):
        continue
    if t.startswith('-I') and not t.startswith('-I/'):
        t = '-I' + b + '/' + t[2:]
    out.append(t)
print(' '.join(shlex.quote(t) for t in out))
PY
)
# The build's stamp, in the engine's first log line: which engine a log is from.
STAMP="$(date +%Y%m%d-%H%M%S) $(git -C "$ROOT" rev-parse --short HEAD 2>/dev/null)$(git -C "$ROOT" diff --quiet 2>/dev/null || echo +)"
for f in "$ROOT/gpu/gli/surniagl.c" "$ROOT/gpu/gli/apple_ext.c" "$ROOT/gpu/gli/iosurface.c" "$ROOT/gpu/gli/timing.c" "$ROOT/gpu/gli/rowbytes.c" "$ROOT/gpu/gli/direct.c" "$ROOT/gpu/gli/tiles.c" "$ROOT/gpu/gli/nodepth.c" "$ROOT/gpu/gli/squeeze.c" "$ROOT/gpu/gli/bc3.c" "$O/gli_dispatch.c"; do
    eval "\"$TC/ios6-cc\" $FLAGS -DSURNIAGL_BUILD='\"$STAMP\"' -I\"$ROOT/gpu/gli\" -I\"$TC/drm/include\" \
        -I\"$SRC/src/gallium/winsys/freedreno/drm\" -I\"$SRC/src/mesa\" -Wno-unused-parameter -Wno-missing-prototypes -c \"$f\" -o \"$O/$(basename "${f%.c}").o\""
done
L="src/mesa/libmesa.a src/mapi/shared-glapi/libglapi.a src/compiler/glsl/libglsl.a src/compiler/glsl/glcpp/libglcpp.a
   src/gallium/winsys/freedreno/drm/libfreedrenowinsys.a src/gallium/drivers/freedreno/libfreedreno.a
   src/freedreno/drm/libfreedreno_drm.a src/freedreno/ir3/libfreedreno_ir3.a src/freedreno/ir2/libfreedreno_ir2.a
   src/freedreno/isa/libir3encode.a src/freedreno/isa/libir3decode.a src/freedreno/common/libfreedreno_common.a
   src/freedreno/fdl/libfreedreno_layout.a src/freedreno/perfcntrs/libfreedreno_perfcntrs.a
   src/gallium/auxiliary/libgallium.a src/compiler/nir/libnir.a src/compiler/spirv/libvtn.a src/compiler/libcompiler.a
   src/compiler/isaspec/libisaspec.a src/util/libxmlconfig.a src/util/libmesa_util.a src/util/libmesa_util_sse41.a
   src/util/blake3/libblake3.a src/c11/impl/libmesa_util_c11.a"
LIBS=""
for l in $L; do LIBS="$LIBS $B/$l"; done
"$TC/ios6-c++" -dynamiclib -install_name /System/Library/Frameworks/OpenGLES.framework/GLEngine.bundle/SurniaGL \
    "$O/surniagl.o" "$O/apple_ext.o" "$O/iosurface.o" "$O/timing.o" "$O/rowbytes.o" "$O/direct.o" "$O/tiles.o" "$O/nodepth.o" "$O/squeeze.o" "$O/bc3.o" "$O/gli_dispatch.o" $LIBS "$ROOT/out/gpu-lib/libdrm_surnia.a" \
    "$ROOT/out/gpu-lib/libatomic.a" "$TC/stubs/IOKit.tbd" "$TC/stubs/IOSurface.tbd" "$TC/stubs/CoreFoundation.tbd" "$TC/stubs/libz.tbd" \
    -Wl,-dead_strip -o "$O/SurniaGL" 2>&1 | grep -v "built for newer iOS version\|two min versions" || true
test -f "$O/SurniaGL"

# `build.sh glbench`: the same engine inside a test program for tools/gpurig.sh.
if [ "${1:-}" = glbench ]; then
    "$TC/ios6-cc" -O2 -Wall -Werror -std=gnu11 -DHAVE_LIBDRM -I"$TC/drm/include" -I"$SRC/include" \
        ${CAMBENCH:+-DCAMBENCH=$CAMBENCH} ${SCENES:+-DSCENES} ${CPUBENCH:+-DCPUBENCH} -c "$ROOT/gpu/test/glbench.c" -o "$O/glbench.o"
    "$TC/ios6-cc" -O2 -Wall -Werror -std=gnu11 -c "$ROOT/user/h2isp/convert.c" -o "$O/convert.o"
    "$TC/ios6-cc" -O2 -Wall -Werror -std=gnu11 -c "$ROOT/gpu/test/nocxx.c" -o "$O/nocxx.o"
    "$TC/ios6-cc" "$O/glbench.o" "$O/convert.o" "$O/nocxx.o" "$TC/stubs/libc++abi.tbd" "$O/surniagl.o" "$O/apple_ext.o" "$O/iosurface.o" "$O/timing.o" "$O/rowbytes.o" "$O/direct.o" \
        "$O/tiles.o" "$O/nodepth.o" "$O/squeeze.o" "$O/bc3.o" "$O/gli_dispatch.o" $LIBS "$ROOT/out/gpu-lib/libdrm_surnia.a" "$ROOT/out/gpu-lib/libatomic.a" \
        "$TC/stubs/IOKit.tbd" "$TC/stubs/IOSurface.tbd" "$TC/stubs/CoreFoundation.tbd" "$TC/stubs/libz.tbd" \
        -Wl,-dead_strip -Wl,-dead_strip_dylibs -o "$ROOT/out/surnia_glbench" 2>&1 | grep -v "built for newer iOS version\|two min versions" || true
    test -f "$ROOT/out/surnia_glbench"
fi

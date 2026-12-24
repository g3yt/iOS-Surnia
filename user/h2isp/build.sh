#!/bin/bash
# iOS's camera plug-in: out/H2ISP.mediacapture (user/h2isp/h2isp.c).
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
TC=$ROOT/gpu/toolchain
O=$ROOT/out/h2isp
mkdir -p "$O"
rm -f "$ROOT/out/H2ISP.mediacapture"
for f in h2isp convert; do
    "$TC/ios6-cc" -O2 -Wall -Werror -std=gnu11 -fvisibility=hidden -c "$ROOT/user/h2isp/$f.c" -o "$O/$f.o"
done
"$TC/ios6-cc" -dynamiclib -install_name /System/Library/MediaCapture/H2ISP.mediacapture "$O/h2isp.o" "$O/convert.o" \
    "$TC"/stubs/{CoreFoundation,CoreMedia,CoreVideo,MediaToolbox,IOKit}.tbd -Wl,-dead_strip \
    -o "$O/H2ISP" 2>&1 | grep -v "built for newer iOS version\|two min versions" || true
mv "$O/H2ISP" "$ROOT/out/H2ISP.mediacapture"

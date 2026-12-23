#!/bin/bash
# gpurig.sh APPLE_RAMDISK.hfs PROGRAM OUT.hfs: a small RAM disk that runs PROGRAM.
#
# Apple's restore RAM disk (fw/n94/ramdisk.hfs) without what PROGRAM does not
# need and with PROGRAM as restored_external, which its rc.boot starts. With
# rd=md0 msmsd=0 and REBOOT= the phone runs it without touching the card and
# comes back to fastboot by itself. No root needed. OUT holds Apple's files: keep
# it under out/.
set -euo pipefail
SRC=$1 PROG=$2 OUT=$3
HERE=$(cd "$(dirname "$0")/.." && pwd)
W=$(mktemp -d "${TMPDIR:-/tmp}/gpurig.XXXXXX")
W=$(cd "$W" && pwd -P)
# Never delete while something is still mounted below $W.
cleanup() {
    for m in "$W/a" "$W/b"; do
        if mount | grep -qF " on $m ("; then hdiutil detach -quiet "$m" || true; fi
    done
    if mount | grep -qF " on $W/"; then echo "still mounted below $W: left alone" >&2; else rm -rf "$W"; fi
}
trap cleanup EXIT
mkdir "$W/a" "$W/b" "$W/tree"
cp "$SRC" "$W/src.dmg"
hdiutil attach -quiet -readonly -owners off -nobrowse -noautoopen -mountpoint "$W/a" "$W/src.dmg"
(cd "$W/a" && ditto bin "$W/tree/bin" && for d in *; do [ "$d" = bin ] || [ -L "$d" ] || ditto "$d" "$W/tree/$d"; done
    for d in *; do [ ! -L "$d" ] || cp -P "$d" "$W/tree/$d"; done)
hdiutil detach -quiet "$W/a"
cd "$W/tree"
rm -rf usr/standalone usr/local/bin/ioflashstoragetool usr/lib/libsqlite3.0.dylib usr/lib/libTiSerialFlasher.dylib \
    System/Library/Frameworks/{ImageIO,CoreGraphics,Security,SystemConfiguration}.framework \
    System/Library/PrivateFrameworks/{Bom,CoreSurface,DiskImages,MediaKit,MobileKeyBag}.framework
cp "$PROG" usr/local/bin/restored_external
strip -x usr/local/bin/restored_external 2>/dev/null
chmod 755 usr/local/bin/restored_external
cd "$HERE"
hdiutil create -quiet -size "$(($(du -sm "$W/tree" | cut -f1) + 3))m" -fs "Case-sensitive HFS+" -volname ramdisk \
    -layout NONE -type UDIF "$W/new.dmg"
hdiutil attach -quiet -owners off -nobrowse -noautoopen -mountpoint "$W/b" "$W/new.dmg"
ditto "$W/tree" "$W/b"
hdiutil detach -quiet "$W/b"
python3 -I tools/hfs_perms.py "$W/src.dmg" "$W/new.dmg" | tail -3
cp "$W/new.dmg" "$OUT"
ls -l "$OUT" | awk '{print $5, $9}'

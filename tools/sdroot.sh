#!/bin/sh
# sdroot.sh ROOT.hfs OUT.img: a microSD card image with ROOT.hfs as its root
# partition (tools/mksdroot.py), for payload/config-sd.
#
# The volume is copied first; only the copy's /etc/fstab changes, from the
# RAM disk's "/dev/md0" to the card's partition. With boot-arg msmsd=2 the
# card is the only disk the kernel sees, so it is disk0 and its first MBR
# partition disk0s1.
#
# macOS only (hdiutil). Then write OUT.img to the card (mksdroot.py's help
# says how; it overwrites the whole card).
set -eu
SRC=${1:?usage: sdroot.sh ROOT.hfs OUT.img}
OUT=${2:?usage: sdroot.sh ROOT.hfs OUT.img}
HERE=$(cd "$(dirname "$0")/.." && pwd)
WORK=$(mktemp -d "${TMPDIR:-/tmp}/sdroot.XXXXXX")
MNT="$WORK/mnt"
detach() { mount | grep -q " on $MNT " && hdiutil detach -quiet "$MNT"; rm -rf "$WORK"; return 0; }
trap detach EXIT

cp "$SRC" "$WORK/root.hfs"
mkdir -p "$MNT"
hdiutil attach -quiet -imagekey diskimage-class=CRawDiskImage -owners off -nobrowse -noautoopen \
    -mountpoint "$MNT" "$WORK/root.hfs"
printf '/dev/disk0s1 / hfs rw 0 1\n' > "$MNT/private/etc/fstab"
hdiutil detach -quiet "$MNT"
python3 -I "$HERE/tools/mksdroot.py" "$WORK/root.hfs" -o "$OUT"

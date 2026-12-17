#!/bin/sh
# rootfs_add_mon.sh ROOT.hfs: put surniamon into a surnia root filesystem
# image (tools/build_rootfs.sh step 8, or an existing image in place):
#
#   /usr/libexec/surniamon                      out/surniamon (make mon)
#   /System/Library/LaunchDaemons/org.surnia.mon.plist   mon/org.surnia.mon.plist
#   /usr/share/surniamon/kernel.syms            fw/n94/kernel.syms, so the
#                                               monitor can name kernel frames
#   /usr/libexec/surnia_keybag                  out/surnia_keybag (make keybag)
#   /System/Library/LaunchDaemons/org.surnia.keybag.plist
#                                               keybag/org.surnia.keybag.plist:
#                                               sets the system key bag at boot
#   /usr/libexec/surnia_hidd                    out/surnia_hidd (make hidd)
#   /System/Library/LaunchDaemons/org.surnia.hidd.plist
#                                               hid/org.surnia.hidd.plist:
#                                               touches and buttons to iOS
#
# then makes them root:wheel (launchd skips job plists not owned by root) with
# tools/hfs_perms.py --set. macOS only (hdiutil). The image must be unmounted.
set -eu
ROOT=${1:?usage: rootfs_add_mon.sh ROOT.hfs}
HERE=$(cd "$(dirname "$0")/.." && pwd)
MON="$HERE/out/surniamon" PLIST="$HERE/mon/org.surnia.mon.plist" SYMS="$HERE/fw/n94/kernel.syms"
KB="$HERE/out/surnia_keybag" KBPLIST="$HERE/keybag/org.surnia.keybag.plist"
HID="$HERE/out/surnia_hidd" HIDPLIST="$HERE/hid/org.surnia.hidd.plist"
for f in "$MON" "$PLIST" "$SYMS" "$KB" "$KBPLIST" "$HID" "$HIDPLIST"; do
    [ -f "$f" ] || { echo "missing $f (make mon keybag hidd; make xnu-inputs)" >&2; exit 1; }
done
# pwd -P: mount(8) prints the resolved path (/private/var/..., not /var/...).
MNT=$(cd "$(mktemp -d "${TMPDIR:-/tmp}/surnia-root.XXXXXX")" && pwd -P)
cleanup() { mount | grep -q " on $MNT " && hdiutil detach -quiet "$MNT"; rmdir "$MNT" 2>/dev/null || true; }
trap cleanup EXIT
hdiutil attach -quiet -owners off -nobrowse -noautoopen -imagekey diskimage-class=CRawDiskImage -mountpoint "$MNT" "$ROOT"
mdutil -i off "$MNT" >/dev/null 2>&1 || true
mkdir -p "$MNT/usr/share/surniamon"
cp "$MON" "$MNT/usr/libexec/surniamon"
cp "$PLIST" "$MNT/System/Library/LaunchDaemons/org.surnia.mon.plist"
cp "$SYMS" "$MNT/usr/share/surniamon/kernel.syms"
cp "$KB" "$MNT/usr/libexec/surnia_keybag"
cp "$KBPLIST" "$MNT/System/Library/LaunchDaemons/org.surnia.keybag.plist"
cp "$HID" "$MNT/usr/libexec/surnia_hidd"
cp "$HIDPLIST" "$MNT/System/Library/LaunchDaemons/org.surnia.hidd.plist"
rm -rf "$MNT/.fseventsd"
# The catalog is edited below with the volume unmounted: a failed detach stops here.
hdiutil detach -quiet "$MNT"
rmdir "$MNT"
trap - EXIT
if mount | grep -q " on $MNT "; then echo "still mounted: $MNT" >&2; exit 1; fi
python3 -I "$HERE/tools/hfs_perms.py" --set "$ROOT" \
    /usr/libexec/surniamon=0:0:755 \
    /System/Library/LaunchDaemons/org.surnia.mon.plist=0:0:644 \
    /usr/share/surniamon=0:0:755 \
    /usr/share/surniamon/kernel.syms=0:0:644 \
    /usr/libexec/surnia_keybag=0:0:755 \
    /System/Library/LaunchDaemons/org.surnia.keybag.plist=0:0:644 \
    /usr/libexec/surnia_hidd=0:0:755 \
    /System/Library/LaunchDaemons/org.surnia.hidd.plist=0:0:644

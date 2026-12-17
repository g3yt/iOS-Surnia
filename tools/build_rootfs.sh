#!/bin/sh
# build_rootfs.sh IPSW KEYS OUTDIR: the iOS 6.1.3 (10B329) root filesystem as a
# raw HFSX image for surnia's md0 root (OUTDIR/root.hfs), without root:
#
#   1. extract 048-2613-005.dmg and decrypt it (out/vfdecrypt, the RootFileSystem
#      key from the keys JSON), convert it to a read-write raw image;
#   2. trim it (tools/rootfs_trim.sh) on a mount that ignores ownership;
#   3. copy the tree with ditto (keeps HFS compression) into a fresh, compact
#      case-sensitive HFS+ image: the original volume cannot shrink, its data
#      is spread over all 1.2 GB;
#   4. put Apple's owners, groups and modes back into the new catalog
#      (tools/hfs_perms.py: ditto as a normal user makes every file ours);
#   5. /etc/fstab: the root is md0, read-write, with /private/var on it;
#   6. remove launchd jobs this hardware cannot back (NO_KEYSTORE_JOBS below);
#   7. logs on the screen (there is no UART): /etc/syslog.conf sends syslogd's
#      BSD output to /dev/console, and backboardd and SpringBoard write their
#      stdout/stderr, with NSLog copied there, to /dev/console as well.
#   8. surniamon, surnia's own monitor (mon/, built by `make mon`), and its
#      launchd job, root-owned (tools/rootfs_add_mon.sh): it prints processes,
#      threads and their call chains on the console every few minutes.
#
# macOS only (hdiutil, ditto). Nothing here is committed: OUTDIR goes under fw/.
set -eu
IPSW=${1:?usage: build_rootfs.sh IPSW KEYS OUTDIR}
KEYS=${2:?usage: build_rootfs.sh IPSW KEYS OUTDIR}
OUT=${3:?usage: build_rootfs.sh IPSW KEYS OUTDIR}
SIZE=${ROOTFS_SIZE:-530m}
HERE=$(cd "$(dirname "$0")/.." && pwd)
mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)
SRC="$OUT/src" DST="$OUT/dst"

detach() { for m in "$SRC" "$DST"; do mount | grep -q " on $m " && hdiutil detach -quiet "$m"; done; return 0; }
trap detach EXIT

[ -x "$HERE/out/vfdecrypt" ] || cc -std=c11 -O2 -Wall -Wextra -Werror "$HERE/tools/host/vfdecrypt.c" -o "$HERE/out/vfdecrypt"
(cd "$OUT" && unzip -o -q "$IPSW" 048-2613-005.dmg)
KEY=$(python3 -I -c 'import json, sys
d = json.load(open(sys.argv[1]))
print([k["key"] for k in d["keys"] if k["image"] == "RootFileSystem"][0])' "$KEYS")
"$HERE/out/vfdecrypt" "$KEY" "$OUT/048-2613-005.dmg" "$OUT/rootfs.udif.dmg"
rm -f "$OUT/rootfs-rw.dmg"
hdiutil convert -quiet "$OUT/rootfs.udif.dmg" -format UDRW -o "$OUT/rootfs-rw.dmg"

mkdir -p "$SRC" "$DST"
hdiutil attach -quiet -owners off -nobrowse -noautoopen -mountpoint "$SRC" "$OUT/rootfs-rw.dmg"
"$HERE/tools/rootfs_trim.sh" "$SRC"
hdiutil detach -quiet "$SRC"

rm -f "$OUT/root.dmg"
hdiutil create -quiet -size "$SIZE" -fs "Case-sensitive HFS+" -volname BrightonMaps10B329.N94OS \
    -layout NONE -type UDIF "$OUT/root.dmg"
hdiutil attach -quiet -readonly -owners off -nobrowse -noautoopen -mountpoint "$SRC" "$OUT/rootfs-rw.dmg"
hdiutil attach -quiet -owners off -nobrowse -noautoopen -mountpoint "$DST" "$OUT/root.dmg"
mdutil -i off "$DST" >/dev/null 2>&1 || true
ditto "$SRC" "$DST" 2>&1 | grep -v -e '/\.Trashes: Permission denied' -e '/\.file: Permission denied' || true
printf '/dev/md0 / hfs rw 0 1\n' > "$DST/private/etc/fstab"
# keybagd needs the system key bag (/private/var/keybags/systembag.kb) that
# restore creates: AppleKeyStore wraps its class keys with the A5's UID key
# (AES engine) and the bag file with a key in NAND effaceable storage, neither
# of which surnia has. With the kernel's key store empty and no bag, keybagd
# reboots into recovery ("FATAL KEYBAG ERROR: kb_load", run 44). The job is
# removed, not just stopped from starting at load: it is OnDemand on a Mach
# service, so any client would start it again. The root volume has no content
# protection, so files need no class keys; the keychain's do.
# Its boot-time part, setting the system bag, is done instead by
# /usr/libexec/surnia_keybag (keybag/, installed by rootfs_add_mon.sh) with a
# bag the kernel makes and this port saves itself, outside the effaceable
# layer. TODO(keystore): keybagd's other jobs (passcode changes, backup and
# escrow bags) are still missing; putting keybagd back needs a systembag.kb
# in its format, whose outer key would have to come from somewhere other
# than effaceable storage.
NO_KEYSTORE_JOBS="com.apple.mobile.keybagd.plist"
for j in $NO_KEYSTORE_JOBS; do rm -f "$DST/System/Library/LaunchDaemons/$j"; done
# VirtualAudio.plugin is the CoreAudio HAL plugin for the iPhone 4S's audio
# hardware (the IOAudio2 codec engines, Songbird DSP, ANC), none of which exists
# here. Loaded by mediaserverd it deadlocked during Fig's audio-session setup
# (run 64 stackshots: mediaserverd's main thread in
# FigPlayerCMSessionOneTimeInitialization, a queue thread in
# AudioObjectSetPropertyData -> VirtualAudio, both on mutexes), so SpringBoard
# blocked in AudioServicesAddSystemSoundCompletion and was killed ("RPCTimeout
# ... InitializeSystemSoundPorts", 0xbe18d1ee) over and over. It is moved out
# of the HAL's plug-in folder (kept, to put back) so mediaserverd starts with no
# audio devices. TODO(audio): an IOAudio2Device for the MSM8916 (LPASS LPAIF
# MI2S DMA + the msm8916 digital codec + PM8916 analog codec/speaker), then
# check whether VirtualAudio goes back.
HAL="$DST/Library/Audio/Plug-Ins/HAL"
if [ -d "$HAL/VirtualAudio.plugin" ]; then
    mkdir -p "$DST/Library/Audio/Plug-Ins/HAL.surnia-off"
    mv "$HAL/VirtualAudio.plugin" "$DST/Library/Audio/Plug-Ins/HAL.surnia-off/"
fi
printf '*.*\t/dev/console\n' > "$DST/private/etc/syslog.conf"
# syslogd's BSD output (on by default) has printed nothing on the console in
# runs 46-47, not even its copy of the kernel log, so the daemons the Lock
# Screen depends on also write straight to the console: launchd opens
# /dev/console (0622) as their stdout/stderr, and CFLOG_FORCE_STDERR makes
# NSLog/CFLog copy every message to stderr.
for j in com.apple.backboardd com.apple.SpringBoard; do
    P="$DST/System/Library/LaunchDaemons/$j.plist"
    plutil -replace StandardOutPath -string /dev/console "$P"
    plutil -replace StandardErrorPath -string /dev/console "$P"
    plutil -replace EnvironmentVariables -json '{"CFLOG_FORCE_STDERR":"1"}' "$P"
done
rm -rf "$DST/.fseventsd"
df -k "$DST" | awk 'NR == 2 { printf "root: %d MB used, %d MB free\n", $3 / 1024, $4 / 1024 }'
detach

python3 -I "$HERE/tools/hfs_perms.py" "$OUT/rootfs-rw.dmg" "$OUT/root.dmg" | tail -1
python3 -I "$HERE/tools/hfs_perms.py" "$OUT/rootfs-rw.dmg" "$OUT/root.dmg" --check | tail -1
# -layout NONE UDRW is the bare volume: HFSX header at 1024, no trailer.
[ "$(dd if="$OUT/root.dmg" bs=1 skip=1024 count=2 2>/dev/null)" = HX ] || { echo "root.dmg is not a bare HFSX volume" >&2; exit 1; }
mv "$OUT/root.dmg" "$OUT/root.hfs"
"$HERE/tools/rootfs_add_mon.sh" "$OUT/root.hfs"
echo "root filesystem: $OUT/root.hfs ($(wc -c < "$OUT/root.hfs") bytes)"

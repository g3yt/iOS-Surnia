#!/bin/sh
# sd_update.sh [--virtualaudio] [VOLUME]: put this port's own userland programs onto a microSD
# root card that macOS has mounted, without rewriting the card:
#
#   /usr/libexec/surniamon                     out/surniamon (make mon; it saves the kernel log
#                                              to /private/var/surnia-kmsg.txt on the card)
#   /usr/libexec/surnia_keybag                 out/surnia_keybag (make keybag)
#   /System/Library/LaunchDaemons/org.surnia.keybag.plist
#   /usr/libexec/surnia_hidd                   out/surnia_hidd (make hidd: touches and buttons
#                                              to iOS; logs to /private/var/surnia-hidd.txt)
#   /System/Library/LaunchDaemons/org.surnia.hidd.plist
#
# and moves /Library/Audio/Plug-Ins/HAL/VirtualAudio.plugin aside to
# HAL.surnia-off (as tools/build_rootfs.sh does; see there for why), or,
# with --virtualaudio (or VIRTUALAUDIO=on after sudo: sudo drops the
# caller's environment, which is how run A2 lost it), back into HAL
# (docs/AUDIO-PLAN.md),
# and points syslogd at a file too, /private/var/log/syslog (emptied each
# time, after its copy to out/card-logs/syslog.txt): CoreAudio's and
# VirtualAudio's error messages are otherwise seen nowhere. iOS's syslogd
# writes syslog.conf's outputs only when started with "-bsd_out 1", so its
# launchd plist gets those arguments (run A2's file stayed empty without),
# and turns on backboardd's touch log, written to
# /private/var/surnia-backboardd.txt (tools/bblog.py)
# and sets ForceNoBuddy so SpringBoard skips the first-run Setup app
# (tools/nobuddy.py)
# and patches lockdownd so it reports the device as activated locally,
# with no server (tools/activate.py)
# and gives apps that have a launch image a 4-inch (-568h) one, so iOS runs
# them full height instead of letterboxed (tools/tallapps.py)
#
# (what tools/rootfs_add_mon.sh puts into a root image). launchd ignores a
# job plist not owned by root, and macOS mounts external volumes ignoring
# ownership, so this runs as root (it asks for sudo itself), turns
# ownership on for the volume, and installs root:wheel files. VOLUME is the
# card's root volume (default: the one /Volumes/BrightonMaps*). Files macOS
# adds to a volume it mounts (.fseventsd, .Spotlight-V100, .Trashes) are
# removed again, then the card is ejected. Before that, the phone's
# root-only crash reports (/private/var/logs/CrashReporter) are copied to
# out/card-logs, readable by the Mac user who ran this.
set -eu
HERE=$(cd "$(dirname "$0")/.." && pwd)
MON="$HERE/out/surniamon" KB="$HERE/out/surnia_keybag" KBPLIST="$HERE/keybag/org.surnia.keybag.plist"
HID="$HERE/out/surnia_hidd" HIDPLIST="$HERE/hid/org.surnia.hidd.plist"
for f in "$MON" "$KB" "$KBPLIST" "$HID" "$HIDPLIST"; do
    [ -f "$f" ] || { echo "missing $f (make mon keybag hidd)" >&2; exit 1; }
done
if [ "${1:-}" = --virtualaudio ]; then
    VIRTUALAUDIO=on
    shift
fi
VOL=${1:-}
if [ -z "$VOL" ]; then
    for v in /Volumes/BrightonMaps*; do [ -d "$v" ] && VOL=$v; done
fi
[ -n "$VOL" ] && [ -d "$VOL" ] || { echo "card volume not mounted (insert the card; or give its /Volumes path)" >&2; exit 1; }
[ -f "$VOL/usr/libexec/surniamon" ] || { echo "$VOL: no /usr/libexec/surniamon: not a surnia root card?" >&2; exit 1; }
if [ "$(id -u)" != 0 ]; then
    echo "root-owned files needed on the card: asking for sudo"
    exec sudo VIRTUALAUDIO="${VIRTUALAUDIO:-off}" "$0" "$VOL"   # (the env var survives this way)
fi
diskutil enableOwnership "$VOL" >/dev/null
mdutil -i off "$VOL" >/dev/null 2>&1 || true
install -o 0 -g 0 -m 755 "$MON" "$VOL/usr/libexec/surniamon"
install -o 0 -g 0 -m 755 "$KB" "$VOL/usr/libexec/surnia_keybag"
install -o 0 -g 0 -m 644 "$KBPLIST" "$VOL/System/Library/LaunchDaemons/org.surnia.keybag.plist"
install -o 0 -g 0 -m 755 "$HID" "$VOL/usr/libexec/surnia_hidd"
install -o 0 -g 0 -m 644 "$HIDPLIST" "$VOL/System/Library/LaunchDaemons/org.surnia.hidd.plist"
for f in usr/libexec/surniamon usr/libexec/surnia_keybag System/Library/LaunchDaemons/org.surnia.keybag.plist \
         usr/libexec/surnia_hidd System/Library/LaunchDaemons/org.surnia.hidd.plist; do
    ls -ln "$VOL/$f" | awk -v f="$f" '{ if ($3 != 0) { print f ": not root-owned" > "/dev/stderr"; exit 1 } }'
done
cmp -s "$MON" "$VOL/usr/libexec/surniamon" && cmp -s "$KB" "$VOL/usr/libexec/surnia_keybag" &&
    cmp -s "$HID" "$VOL/usr/libexec/surnia_hidd" ||
    { echo "copy did not verify" >&2; exit 1; }
HAL="$VOL/Library/Audio/Plug-Ins/HAL"
OFF="$VOL/Library/Audio/Plug-Ins/HAL.surnia-off"
if [ "${VIRTUALAUDIO:-off}" = on ]; then
    [ -d "$OFF/VirtualAudio.plugin" ] && [ ! -e "$HAL/VirtualAudio.plugin" ] && mv "$OFF/VirtualAudio.plugin" "$HAL/"
    [ -d "$HAL/VirtualAudio.plugin" ] || { echo "VirtualAudio.plugin not in $HAL" >&2; exit 1; }
    VA="VirtualAudio.plugin in HAL (on)"
else
    if [ -d "$HAL/VirtualAudio.plugin" ]; then
        mkdir -p "$OFF"
        mv "$HAL/VirtualAudio.plugin" "$OFF/"
    fi
    [ ! -e "$HAL/VirtualAudio.plugin" ] || { echo "VirtualAudio.plugin still in $HAL" >&2; exit 1; }
    VA="VirtualAudio.plugin moved to HAL.surnia-off"
fi
/usr/bin/python3 -I "$HERE/tools/bblog.py" "$VOL"
/usr/bin/python3 -I "$HERE/tools/nobuddy.py" "$VOL"
/usr/bin/python3 -I "$HERE/tools/activate.py" "$VOL"
/usr/bin/python3 -I "$HERE/tools/tallapps.py" "$VOL"
# Crash reports the phone's system writes root-only (/private/var/logs/CrashReporter:
# backboardd's and launchd's reports on SpringBoard and others): a readable
# copy for the Mac user who ran this, in out/card-logs (replaced each time).
LOGS="$HERE/out/card-logs"
rm -rf "$LOGS"
mkdir -p "$LOGS"
if [ -d "$VOL/private/var/logs/CrashReporter" ]; then
    find "$VOL/private/var/logs/CrashReporter" -maxdepth 1 -type f -name '*.plist' -exec cp {} "$LOGS/" \;
fi
# and the port's own logs (surniamon's, the saved kernel log, surnia_hidd's),
# so the card's last run can be read after it is ejected.
# NUL bytes are dropped: backboardd's log (bblog.py) starts with a run of
# them after it was emptied here (run 78), which makes grep call it binary.
for f in "$VOL"/private/var/surnia-*.txt; do
    [ -f "$f" ] && tr -d '\000' < "$f" > "$LOGS/$(basename "$f")"
done
# syslogd's file (below): this run's copy, then empty for the next.
SYSLOG="$VOL/private/var/log/syslog"
[ -f "$SYSLOG" ] && tr -d '\000' < "$SYSLOG" > "$LOGS/syslog.txt"
printf '*.*\t/dev/console\n*.*\t/private/var/log/syslog\n' > "$VOL/private/etc/syslog.conf"
/usr/bin/python3 -I - "$VOL/System/Library/LaunchDaemons/com.apple.syslogd.plist" <<'PY'
import plistlib, sys
p = sys.argv[1]
with open(p, "rb") as f:
    head = f.read(8)
    f.seek(0)
    d = plistlib.load(f)
want = ["/usr/sbin/syslogd", "-bsd_out", "1"]
if d.get("ProgramArguments") != want:
    d["ProgramArguments"] = want
    fmt = plistlib.FMT_BINARY if head.startswith(b"bplist") else plistlib.FMT_XML
    with open(p, "wb") as f:
        plistlib.dump(d, f, fmt=fmt)
PY
chown 0:0 "$VOL/System/Library/LaunchDaemons/com.apple.syslogd.plist"
chmod 644 "$VOL/System/Library/LaunchDaemons/com.apple.syslogd.plist"
chown 0:0 "$VOL/private/etc/syslog.conf"
chmod 644 "$VOL/private/etc/syslog.conf"
: > "$SYSLOG"
chown 0:0 "$SYSLOG"
chmod 644 "$SYSLOG"
# Crash reports of mobile-user processes (mediaserverd, SpringBoard, ...):
# copied, then moved aside on the card, so each run's are new (and
# CrashReporter's per-process limit is not reached).
MCR="$VOL/private/var/mobile/Library/Logs/CrashReporter"
if [ -d "$MCR" ]; then
    mkdir -p "$LOGS/mobile" "$MCR.surnia-seen"
    find "$MCR" -maxdepth 1 -type f -name '*.plist' -exec cp {} "$LOGS/mobile/" \; \
        -exec mv {} "$MCR.surnia-seen/" \;
    find "$MCR" -maxdepth 1 -type l -name 'LatestCrash-*' -exec rm {} \;
fi
# backboardd appends to its log every boot: start the next run's empty.
BBLOG="$VOL/private/var/surnia-backboardd.txt"
[ -f "$BBLOG" ] && : > "$BBLOG"
[ -n "${SUDO_UID:-}" ] && chown -R "$SUDO_UID:${SUDO_GID:-20}" "$LOGS"
chmod -R u+rw "$LOGS"
rm -rf "$VOL/.fseventsd" "$VOL/.Spotlight-V100" "$VOL/.Trashes" 2>/dev/null || true
sync
diskutil eject "$VOL" >/dev/null
echo "card updated (surniamon, surnia_keybag, surnia_hidd and their launchd plists, all root:wheel; $VA; syslog to /private/var/log/syslog) and ejected; crash reports, syslog and surnia logs copied to out/card-logs"

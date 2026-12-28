#!/bin/sh
# sd_update.sh [--virtualaudio | --no-virtualaudio] [VOLUME]: put this port's own userland programs onto a microSD
# root card that macOS has mounted, without rewriting the card:
#
#   /usr/libexec/surniamon                     out/surniamon (make mon; it saves the kernel log
#                                              to /private/var/surnia-kmsg.txt on the card)
#   /usr/libexec/surnia_keybag                 out/surnia_keybag (make keybag)
#   /System/Library/LaunchDaemons/org.surnia.keybag.plist
#   /usr/libexec/surnia_hidd                   out/surnia_hidd (make hidd: touches and buttons
#                                              to iOS; logs to /private/var/surnia-hidd.txt)
#   /System/Library/LaunchDaemons/org.surnia.hidd.plist
#   /usr/libexec/surnia_gputest                out/surnia_gputest (make gputest, if built: the GPU
#                                              user client tested once per boot; logs to
#                                              /private/var/surnia-gputest.txt)
#   /System/Library/LaunchDaemons/org.surnia.gputest.plist
#   /usr/libexec/surnia_gputri                 out/surnia_gputri (make gputri, if built: Mesa's
#                                              freedreno draws a triangle; /private/var/surnia-gputri*.txt)
#   /System/Library/LaunchDaemons/org.surnia.gputri.plist
#   /usr/libexec/surnia_glestest               out/surnia_glestest (make glestest, if built: GL ES
#                                              through OpenGLES.framework; /private/var/surnia-glestest*.txt)
#   /System/Library/LaunchDaemons/org.surnia.glestest.plist
#   .../OpenGLES.framework/GLEngine.bundle/SurniaGL  out/gli/SurniaGL (make gli, if built), with the
#                                              shared cache patched to load it (tools/cache_patch.py)
#
# and, with --no-virtualaudio, moves /Library/Audio/Plug-Ins/HAL/VirtualAudio.plugin
# aside to HAL.surnia-off (as tools/build_rootfs.sh does; see there for why),
# or, with --virtualaudio, back into HAL (docs/AUDIO-PLAN.md). With neither
# it stays where it is (run A3 was undone by collecting its logs without
# the flag, which used to move it aside). VIRTUALAUDIO=on/off after sudo
# does the same (sudo drops the caller's environment: run A2 lost it).
# and points syslogd at a file too, /private/var/log/syslog (emptied each
# time, after its copy to out/card-logs/syslog.txt): CoreAudio's and
# VirtualAudio's error messages are otherwise seen nowhere. iOS's syslogd
# writes syslog.conf's outputs only when started with "-bsd_out 1", so its
# launchd plist gets those arguments (run A2's file stayed empty without),
# and sets VirtualAudio's log level (off by default since run C2: syslogd took
# 13% of the CPU; VALOG=details or another level turns it on),
# and points backboardd's stderr at /private/var/surnia-backboardd.txt, with
# its touch log off unless SURNIA_TOUCH_LOG=on (tools/bblog.py)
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
case "${1:-}" in
    --virtualaudio) VIRTUALAUDIO=on; shift ;;
    --no-virtualaudio) VIRTUALAUDIO=off; shift ;;
esac
VOL=${1:-}
if [ -z "$VOL" ]; then
    for v in /Volumes/BrightonMaps*; do [ -d "$v" ] && VOL=$v; done
fi
[ -n "$VOL" ] && [ -d "$VOL" ] || { echo "card volume not mounted (insert the card; or give its /Volumes path)" >&2; exit 1; }
[ -f "$VOL/usr/libexec/surniamon" ] || { echo "$VOL: no /usr/libexec/surniamon: not a surnia root card?" >&2; exit 1; }
if [ "$(id -u)" != 0 ]; then
    echo "root-owned files needed on the card: asking for sudo"
    exec sudo VIRTUALAUDIO="${VIRTUALAUDIO:-keep}" "$0" "$VOL"   # (the env var survives this way)
fi
# Any stop before the end says so, and leaves its place in out/card-update.txt.
stopped() {
    rc=$?
    [ "${DONE:-no}" = yes ] && return
    echo "stopped with code $rc after: ${STEP:-start}" > "$HERE/out/card-update.txt"
    printf '\n*** THE CARD WAS NOT UPDATED (stopped after: %s, code %s). Run this again. ***\n' "${STEP:-start}" "$rc" >&2
}
trap stopped EXIT
# Runs end in a hard reset, and cards made before 2026-12-23 have no journal
# (it is turned on below): check and repair the file system first. launchctl asks for a restart when its own check of the
# root fails, which the port cannot do: "panic" 30 s later (2026-12-22).
DEV=$(df "$VOL" | awk 'NR == 2 { print $1 }')
case "$DEV" in
    /dev/disk*)
        echo "checking the card's file system ($DEV; result in out/card-fsck.txt)"
        diskutil unmount "$DEV" >/dev/null
        ok=0
        for try in 1 2 3; do
            echo "== fsck_hfs -fy, pass $try" >> "$HERE/out/card-fsck.new"
            if /sbin/fsck_hfs -fy "$DEV" >> "$HERE/out/card-fsck.new" 2>&1; then ok=1; break; fi
        done
        mv -f "$HERE/out/card-fsck.new" "$HERE/out/card-fsck.txt"
        tail -4 "$HERE/out/card-fsck.txt"
        STEP="file system check"
        # macOS may still hold the card, or mount it by itself, perhaps under
        # another name (2026-12-22: the update ended here, unnoticed).
        for try in 1 2 3 4 5 6 7 8 9 10; do
            diskutil mount "$DEV" >/dev/null 2>&1 || true
            NOW=$(mount | sed -n "s|^$DEV on \(.*\) (.*|\1|p")
            [ -n "$NOW" ] && break
            sleep 1
        done
        [ -n "$NOW" ] && VOL=$NOW
        [ $ok = 1 ] || { echo "the card's file system could not be repaired: nothing was installed" >&2; exit 1; }
        [ -f "$VOL/usr/libexec/surniamon" ] || { echo "the card did not come back at $VOL" >&2; exit 1; }
        ;;
    *) echo "$VOL is on $DEV, not a disk: file system not checked" ;;
esac
STEP="mounting the card at $VOL"
diskutil enableOwnership "$VOL" >/dev/null || true
# With a journal, as on Apple's own phones, launchctl's quick check (fsck -q)
# passes after a hard reset. Without one it runs fsck -fy, which reads the
# whole catalog twice: 34 s of every boot (2026-12-23).
STEP="turning on the journal"
if mount | grep "^$DEV on " | grep -q journaled; then
    echo "journal: already on"
elif diskutil enableJournal "$VOL" >/dev/null && mount | grep "^$DEV on " | grep -q journaled; then
    echo "journal: turned on"
else
    echo "journal: could not be turned on (iOS then checks the whole card at each start)" >&2
fi
mdutil -i off "$VOL" >/dev/null 2>&1 || true
# Before anything is written: Cydia may have moved /Applications and others to
# /var/stash and left links, which here would point into the Mac's own folders.
STEP="putting back the folders Cydia moved"
/usr/bin/python3 -I "$HERE/tools/cydia.py" unstash "$VOL"
STEP="programs"
install -o 0 -g 0 -m 755 "$MON" "$VOL/usr/libexec/surniamon"
install -o 0 -g 0 -m 755 "$KB" "$VOL/usr/libexec/surnia_keybag"
install -o 0 -g 0 -m 644 "$KBPLIST" "$VOL/System/Library/LaunchDaemons/org.surnia.keybag.plist"
install -o 0 -g 0 -m 755 "$HID" "$VOL/usr/libexec/surnia_hidd"
install -o 0 -g 0 -m 644 "$HIDPLIST" "$VOL/System/Library/LaunchDaemons/org.surnia.hidd.plist"
# The GPU tests, each run once per boot by launchd when built (gpu/test).
# gputri and glestest (Mesa, both passed: G3d, G5a) only with
# SURNIA_GPU_TESTS=on: at boot they compete for the GPU with the apps being
# tried (a glestest hang left GL Demo black, 2026-12-19); off removes their
# launchd plists, the programs stay.
for t in gputest gputri glestest iosurftest; do
    if { [ "$t" = gputri ] || [ "$t" = glestest ]; } && [ "${SURNIA_GPU_TESTS:-off}" != on ]; then
        rm -f "$VOL/System/Library/LaunchDaemons/org.surnia.$t.plist"
        continue
    fi
    if [ -f "$HERE/out/surnia_$t" ]; then
        install -o 0 -g 0 -m 755 "$HERE/out/surnia_$t" "$VOL/usr/libexec/surnia_$t"
        install -o 0 -g 0 -m 644 "$HERE/gpu/test/org.surnia.$t.plist" "$VOL/System/Library/LaunchDaemons/org.surnia.$t.plist"
        cmp -s "$HERE/out/surnia_$t" "$VOL/usr/libexec/surnia_$t" || { echo "$t copy did not verify" >&2; exit 1; }
    fi
done
# Bluetooth: BlueTool's start script for the 4S loads Broadcom's firmware; ours only
# resets the radio, which the kernel has started (kext/msmaudio/bt.c).
mkdir -p "$VOL/private/etc/bluetool"
for t in boot init deepsleep; do
    [ $t = deepsleep ] && DO='msleep 1' || DO='hci reset'
    printf '%s\n' "$DO" > "$VOL/private/etc/bluetool/iPhone4,1.$t.script"
done
chown -R 0:0 "$VOL/private/etc/bluetool"
chmod 755 "$VOL/private/etc/bluetool"
chmod 644 "$VOL/private/etc/bluetool"/*.script
# BTServer's own log (/private/var/mobile/Library/Logs/BTServer_stdout.log);
# `SURNIA_BT_LOG=off` turns it off.
/usr/bin/python3 -I - "$VOL/private/var/mobile/Library/Preferences/com.apple.MobileBluetooth.debug.plist" "${SURNIA_BT_LOG:-on}" <<'PY'
import os, plistlib, sys
path, on = sys.argv[1], sys.argv[2] != "off"
try:
    with open(path, "rb") as f:
        d = plistlib.load(f)
except (OSError, plistlib.InvalidFileException):
    d = {}
d["DiagnosticMode"] = on
with open(path, "wb") as f:
    plistlib.dump(d, f, fmt=plistlib.FMT_BINARY)
os.chown(path, 501, 501)
os.chmod(path, 0o600)
PY
mkdir -p "$VOL/private/var/mobile/Library/Logs"
chown 501:501 "$VOL/private/var/mobile/Library/Logs"
# The modem's settings (tools/android/modemst.py), private to this phone. Once only:
# from then on the modem keeps its own changes in the card's copies.
for t in modemst1 modemst2 fsc fsg; do
    if [ -f "$HERE/fw/modem/settings/$t" ] && [ ! -f "$VOL/private/var/surnia-modem/$t" ]; then
        mkdir -p "$VOL/private/var/surnia-modem"
        chown 0:0 "$VOL/private/var/surnia-modem"
        chmod 700 "$VOL/private/var/surnia-modem"
        install -o 0 -g 0 -m 600 "$HERE/fw/modem/settings/$t" "$VOL/private/var/surnia-modem/$t"
        echo "modem settings: $t copied to the card"
    fi
done
# Weather's folder put back after Cydia rebuilds the list of apps, and a check of
# whether tweaks can change loaded code (jb/; `make jb`).
for t in apps codeprobe; do
    if [ -f "$HERE/out/surnia_$t" ]; then
        install -o 0 -g 0 -m 755 "$HERE/out/surnia_$t" "$VOL/usr/libexec/surnia_$t"
        install -o 0 -g 0 -m 644 "$HERE/jb/org.surnia.$t.plist" "$VOL/System/Library/LaunchDaemons/org.surnia.$t.plist"
        cmp -s "$HERE/out/surnia_$t" "$VOL/usr/libexec/surnia_$t" || { echo "surnia_$t copy did not verify" >&2; exit 1; }
    fi
done
# The cameras (docs/CAMERA-PLAN.md): the capture plug-in and the sizes iOS may ask
# for. The original list of sizes stays beside ours. `sudo SURNIA_CAMERA=off
# tools/sd_update.sh` puts iOS back as it was without a camera.
STEP="cameras"
DSC="$VOL/System/Library/Caches/com.apple.dyld/dyld_shared_cache_armv7"
CAMSET="$VOL/System/Library/Frameworks/MediaToolbox.framework/N94/AVCaptureSession.plist"
CAMPLUG="$VOL/System/Library/MediaCapture/H2ISP.mediacapture"
if [ "${SURNIA_CAMERA:-on}" = off ]; then
    rm -f "$CAMPLUG"
    [ ! -f "$CAMSET.apple" ] || cp -p "$CAMSET.apple" "$CAMSET"
    /usr/bin/python3 -I "$HERE/tools/cache_patch.py" "$DSC" revert photo
    echo "cameras: off"
elif [ -f "$HERE/out/H2ISP.mediacapture" ] && [ -f "$CAMSET" ]; then
    [ -f "$CAMSET.apple" ] || cp -p "$CAMSET" "$CAMSET.apple"
    /usr/bin/python3 -I "$HERE/tools/campresets.py" "$CAMSET.apple" "$HERE/out/AVCaptureSession.plist"
    install -o 0 -g 0 -m 644 "$HERE/out/AVCaptureSession.plist" "$CAMSET"
    mkdir -p "$(dirname "$CAMPLUG")"
    install -o 0 -g 0 -m 755 "$HERE/out/H2ISP.mediacapture" "$CAMPLUG"
    cmp -s "$HERE/out/H2ISP.mediacapture" "$CAMPLUG" || { echo "camera plug-in copy did not verify" >&2; exit 1; }
    /usr/bin/python3 -I "$HERE/tools/cache_patch.py" "$DSC" apply photo
    echo "cameras: installed"
fi

# Programs that ask for iCloud documents are told at once that there are none: the
# service never answers here, and they waited for ever. SURNIA_ICLOUD=on: as Apple made it.
STEP="iCloud"
if [ "${SURNIA_ICLOUD:-off}" = on ]; then
    /usr/bin/python3 -I "$HERE/tools/cache_patch.py" "$DSC" revert icloud
else
    /usr/bin/python3 -I "$HERE/tools/cache_patch.py" "$DSC" apply icloud
fi
# What installed apps call and iOS 6 lacks (jb/surnia_compat.c); Substrate loads it.
STEP="compatibility"
TWEAKS="$VOL/Library/MobileSubstrate/DynamicLibraries"
if [ -f "$HERE/out/SurniaCompat.dylib" ] && [ -d "$TWEAKS" ]; then
    install -o 0 -g 0 -m 755 "$HERE/out/SurniaCompat.dylib" "$TWEAKS/SurniaCompat.dylib"
    install -o 0 -g 0 -m 644 "$HERE/jb/SurniaCompat.plist" "$TWEAKS/SurniaCompat.plist"
    cmp -s "$HERE/out/SurniaCompat.dylib" "$TWEAKS/SurniaCompat.dylib" || { echo "SurniaCompat copy did not verify" >&2; exit 1; }
fi
STEP="programs"
# surnia's GL engine (gpu/gli, GPU plan step 4), when built: installed where
# OpenGLES looks once tools/cache_patch.py has pointed it there. It serves only
# processes with SURNIA_GL=1 (glestest); the rest still get no EAGLContext.
# `sudo SURNIA_GL_ENGINE=off tools/sd_update.sh` puts Apple's back (sudo drops the caller's environment).
ENGINE_DIR="$VOL/System/Library/Frameworks/OpenGLES.framework/GLEngine.bundle"
if [ "${SURNIA_GL_ENGINE:-on}" = off ]; then
    /usr/bin/python3 -I "$HERE/tools/cache_patch.py" "$DSC" revert
    rm -f "$ENGINE_DIR/SurniaGL"
elif [ -f "$HERE/out/gli/SurniaGL" ]; then
    mkdir -p "$ENGINE_DIR"
    install -o 0 -g 0 -m 755 "$HERE/out/gli/SurniaGL" "$ENGINE_DIR/SurniaGL"
    cmp -s "$HERE/out/gli/SurniaGL" "$ENGINE_DIR/SurniaGL" || { echo "SurniaGL copy did not verify" >&2; exit 1; }
    /usr/bin/python3 -I "$HERE/tools/cache_patch.py" "$DSC" apply
    # GL Demo (gpu/test/gldemo.c), a Home Screen app drawing into a CAEAGLLayer;
    # the engine serves the programs named in surnia-gl-allow.
    if [ -f "$HERE/out/GLDemo" ]; then
        mkdir -p "$VOL/Applications/GLDemo.app"
        install -o 0 -g 0 -m 755 "$HERE/out/GLDemo" "$VOL/Applications/GLDemo.app/GLDemo"
        install -o 0 -g 0 -m 644 "$HERE/gpu/test/GLDemo-Info.plist" "$VOL/Applications/GLDemo.app/Info.plist"
        /usr/bin/python3 -I "$HERE/tools/addapp.py" "$VOL" /Applications/GLDemo.app
        # backboardd too (GPU plan step 5: CoreAnimation composites on the GPU),
        # unless `sudo SURNIA_CA_GPU=off tools/sd_update.sh` (back to the CPU).
        # `SURNIA_SCANOUT=off`: backboardd's frames are copied (readback +
        # msmfb copy) instead of rendered into the flip buffers.
        if [ "${SURNIA_SCANOUT:-on}" = off ]; then
            touch "$VOL/private/var/surnia-gl-noscanout"
        else
            rm -f "$VOL/private/var/surnia-gl-noscanout"
        fi
        # `SURNIA_PIPELINE=off`: each scan-out frame is finished (glFinish)
        # before its swap, as before run C19, instead of msmfb flipping once
        # the GPU is done while the CPU builds the next frame.
        if [ "${SURNIA_PIPELINE:-on}" = off ]; then
            touch "$VOL/private/var/surnia-gl-nopipeline"
        else
            rm -f "$VOL/private/var/surnia-gl-nopipeline"
        fi
        # SURNIA_IMPORT=off: app GL frames are read back and uploaded again
        # instead of drawn straight into their surface.
        if [ "${SURNIA_IMPORT:-on}" = off ]; then
            touch "$VOL/private/var/surnia-gl-noimport"
        else
            rm -f "$VOL/private/var/surnia-gl-noimport"
        fi
        # SURNIA_FP16=off: full precision pixel shaders (slower), to compare.
        if [ "${SURNIA_FP16:-on}" = off ]; then
            touch "$VOL/private/var/surnia-gl-nofp16"
        else
            rm -f "$VOL/private/var/surnia-gl-nofp16"
        fi
        # What a full-screen game gets, each with its own way back, e.g.
        # `sudo SURNIA_GL_SWITCHES="plaintex full" tools/sd_update.sh`:
        #   plaintex  its textures are not compressed (gpu/gli/squeeze.c)
        #   full      drawn at 1136x640 instead of the panel's size
        #   copy      its picture goes to the screen through iOS again
        #   noturn    not drawn turned to the panel's rows
        for x in plaintex full copy noturn; do
            case " ${SURNIA_GL_SWITCHES:-} " in
            *" $x "*) touch "$VOL/private/var/surnia-gl-$x"; echo "graphics switch: $x" ;;
            *) rm -f "$VOL/private/var/surnia-gl-$x" ;;
            esac
        done
        if [ "${SURNIA_CA_GPU:-on}" = off ]; then
            printf 'GLDemo\n' > "$VOL/private/var/surnia-gl-allow"
        else
            printf 'GLDemo\nbackboardd\nMaps\n' > "$VOL/private/var/surnia-gl-allow"
        fi
        # Installed apps (Veteris, .ipa files) get the GPU as well, unless
        # SURNIA_APP_GPU=off. Their sandbox lets them read /Library only.
        mkdir -p "$VOL/Library/Surnia"
        if [ "${SURNIA_APP_GPU:-on}" = off ]; then
            touch "$VOL/Library/Surnia/no-app-gl"
        else
            rm -f "$VOL/Library/Surnia/no-app-gl"
        fi
        if [ -f "$VOL/private/var/surnia-gl-tiled" ]; then
            install -o 0 -g 0 -m 644 "$VOL/private/var/surnia-gl-tiled" "$VOL/Library/Surnia/gl-tiled"
        fi
        chmod 755 "$VOL/Library/Surnia"
        # Your own apps: every out/apps/NAME.app (tools/addipa.py unpacks an
        # .ipa there) goes on the Home Screen and gets the GPU.
        mkdir -p "$VOL/private/var/mobile/Documents"
        chown 501:501 "$VOL/private/var/mobile/Documents"
        for a in "$HERE"/out/apps/*.app; do
            [ -d "$a" ] || continue
            n=$(basename "$a")
            x=$(plutil -extract CFBundleExecutable raw -o - "$a/Info.plist")
            case "$x" in ''|*/*) echo "$n: no usable CFBundleExecutable, skipped" >&2; continue ;; esac
            if [ -d "$VOL/Applications/$n" ] && [ ! -f "$VOL/Applications/$n/.surnia-app" ]; then
                echo "$n: an app of that name is already there and is not ours, skipped" >&2; continue
            fi
            mkdir -p "$VOL/Applications/$n"
            touch "$VOL/Applications/$n/.surnia-app"
            COPYFILE_DISABLE=1 cp -RX "$a/" "$VOL/Applications/$n/"
            chown -R 0:0 "$VOL/Applications/$n"
            chmod -R u=rwX,go=rX "$VOL/Applications/$n"
            chmod 755 "$VOL/Applications/$n/$x"
            cmp -s "$a/$x" "$VOL/Applications/$n/$x" || { echo "$n: copy did not verify" >&2; exit 1; }
            /usr/bin/python3 -I "$HERE/tools/addapp.py" "$VOL" "/Applications/$n"
            printf '%s\n' "$x" >> "$VOL/private/var/surnia-gl-allow"
            [ -f "$VOL/private/var/surnia-gl-$x.txt" ] || touch "$VOL/private/var/surnia-gl-$x.txt"
            chown 501:501 "$VOL/private/var/surnia-gl-$x.txt"
            echo "installed $n"
        done
        chmod 644 "$VOL/private/var/surnia-gl-allow"
        # Created when missing, never emptied here: the run's logs are copied
        # to out/card-logs further down (the app rewrites its own log; the
        # engine's grows).
        for f in surnia-gldemo.txt surnia-gl-GLDemo.txt surnia-gl-backboardd.txt; do
            [ -f "$VOL/private/var/$f" ] || touch "$VOL/private/var/$f"
        done
        chown 501:501 "$VOL/private/var/surnia-gldemo.txt" "$VOL/private/var/surnia-gl-GLDemo.txt"
        # Tiled textures: off until GL Demo's speed test finds them right and faster
        # and writes "1" and the order; that is kept (it is the GPU's, not the
        # build's). SURNIA_TILES=off: off again until the next test.
        if [ "${SURNIA_TILES:-keep}" = off ] || ! grep -q '^1 ' "$VOL/private/var/surnia-gl-tiled" 2>/dev/null; then
            printf '0\n' > "$VOL/private/var/surnia-gl-tiled"
            echo "tiled textures: off (GL Demo's speed test turns them on)"
        else
            echo "tiled textures: on, kept"
        fi
        chown 501:501 "$VOL/private/var/surnia-gl-tiled"
        chmod 644 "$VOL/private/var/surnia-gl-tiled"
    fi
fi
# Everything the trimmed root left out: Apple's apps, wallpapers, ringtones,
# fonts, keyboards, voices (tools/fullios.py; about 650 MB, once).
# `sudo SURNIA_FULL=off tools/sd_update.sh` skips it, SURNIA_FULL=remove takes
# it off again, SURNIA_SIRI=on adds Siri's files too.
FULLDMG="$HERE/fw/rootfs/rootfs.udif.dmg" FULLLOG="$HERE/out/full-ios-added.txt"
if [ "${SURNIA_FULL:-on}" = remove ]; then
    [ -f "$FULLLOG" ] || { echo "no $FULLLOG: nothing to remove" >&2; exit 1; }
    /usr/bin/python3 -I "$HERE/tools/fullios.py" --remove "$FULLLOG" "$VOL"
    mv "$FULLLOG" "$FULLLOG.removed"
elif [ "${SURNIA_FULL:-on}" = on ] && [ -f "$FULLDMG" ]; then
    FULLMNT=$(mktemp -d /tmp/surnia-full.XXXXXX)
    hdiutil attach -quiet -readonly -owners on -nobrowse -noautoopen -mountpoint "$FULLMNT" "$FULLDMG"
    rc=0
    /usr/bin/python3 -I "$HERE/tools/fullios.py" "$FULLMNT" "$VOL" --log "$FULLLOG" \
        $([ "${SURNIA_SIRI:-off}" = on ] && echo --siri) || rc=$?
    hdiutil detach -quiet "$FULLMNT" || hdiutil detach -quiet -force "$FULLMNT" || true
    rmdir "$FULLMNT" 2>/dev/null || true
    [ -n "${SUDO_UID:-}" ] && [ -f "$FULLLOG" ] && chown "$SUDO_UID:${SUDO_GID:-20}" "$FULLLOG"
    [ $rc = 0 ] || { echo "the full iOS files did not all copy; run this again" >&2; exit 1; }
fi
# Cydia with apt and dpkg, once; later runs leave it alone (tools/cydia.py).
# `python3 tools/cydia.py fetch` gets the packages. `SURNIA_CYDIA=off` skips it.
if [ "${SURNIA_CYDIA:-on}" = on ] && [ -d "$HERE/fw/cydia" ]; then
    CYLOG=$(mktemp "$HERE/out/cydia-added.XXXXXX")
    /usr/bin/python3 -I "$HERE/tools/cydia.py" install "$VOL" "$CYLOG"
    if [ -s "$CYLOG" ]; then mv "$CYLOG" "$HERE/out/cydia-added.txt"; else rm -f "$CYLOG"; fi
    [ -n "${SUDO_UID:-}" ] && [ -f "$HERE/out/cydia-added.txt" ] && chown "$SUDO_UID:${SUDO_GID:-20}" "$HERE/out/cydia-added.txt"
    /usr/bin/python3 -I "$HERE/tools/addapp.py" "$VOL" /Applications/Cydia.app
fi
for f in usr/libexec/surniamon usr/libexec/surnia_keybag System/Library/LaunchDaemons/org.surnia.keybag.plist \
         usr/libexec/surnia_hidd System/Library/LaunchDaemons/org.surnia.hidd.plist; do
    ls -ln "$VOL/$f" | awk -v f="$f" '{ if ($3 != 0) { print f ": not root-owned" > "/dev/stderr"; exit 1 } }'
done
cmp -s "$MON" "$VOL/usr/libexec/surniamon" && cmp -s "$KB" "$VOL/usr/libexec/surnia_keybag" &&
    cmp -s "$HID" "$VOL/usr/libexec/surnia_hidd" ||
    { echo "copy did not verify" >&2; exit 1; }
HAL="$VOL/Library/Audio/Plug-Ins/HAL"
OFF="$VOL/Library/Audio/Plug-Ins/HAL.surnia-off"
# Where the card had it on the run just finished, before any change.
if [ -d "$HAL/VirtualAudio.plugin" ]; then WAS=on; else WAS=off; fi
if [ "${VIRTUALAUDIO:-keep}" = keep ]; then
    VA="VirtualAudio.plugin left $WAS"
elif [ "$VIRTUALAUDIO" = on ]; then
    [ -d "$OFF/VirtualAudio.plugin" ] && [ ! -e "$HAL/VirtualAudio.plugin" ] && mv "$OFF/VirtualAudio.plugin" "$HAL/"
    [ -d "$HAL/VirtualAudio.plugin" ] || { echo "VirtualAudio.plugin not in $HAL" >&2; exit 1; }
    VA="VirtualAudio.plugin in HAL (on; was $WAS)"
else
    if [ -d "$HAL/VirtualAudio.plugin" ]; then
        mkdir -p "$OFF"
        mv "$HAL/VirtualAudio.plugin" "$OFF/"
    fi
    [ ! -e "$HAL/VirtualAudio.plugin" ] || { echo "VirtualAudio.plugin still in $HAL" >&2; exit 1; }
    VA="VirtualAudio.plugin moved to HAL.surnia-off (off; was $WAS)"
fi
# `SURNIA_TOUCH_LOG=on`: backboardd logs every touch event (heavy: off by default)
# `SURNIA_LAYERS=on`: CoreAnimation may give the display a GL layer of its own
# again (the CPU mixes them: slow); by default the GPU draws one picture.
[ "${SURNIA_LAYERS:-off}" = on ] && LAYERS=layers || LAYERS=
/usr/bin/python3 -I "$HERE/tools/bblog.py" "$VOL" "${SURNIA_TOUCH_LOG:-off}" $LAYERS
/usr/bin/python3 -I "$HERE/tools/nobuddy.py" "$VOL"
# locationd crash-loops on this hardware (libUSBControl probe aborts at
# start; run C18: 56 crash reports, launchd respawning it every few seconds
# and ReportCrash writing each one). Its job moves to private/var/surnia-orig
# (outside LaunchDaemons) unless `SURNIA_LOCATIOND=on`, which puts it back.
LD="$VOL/System/Library/LaunchDaemons/com.apple.locationd.plist"
LDOFF="$VOL/private/var/surnia-orig/com.apple.locationd.plist"
mkdir -p "$VOL/private/var/surnia-orig"
if [ "${SURNIA_LOCATIOND:-off}" = on ]; then
    [ -e "$LD" ] || { [ -e "$LDOFF" ] && mv "$LDOFF" "$LD"; }
    echo "locationd: on"
else
    [ -e "$LD" ] && mv "$LD" "$LDOFF"
    echo "locationd: off (its job in private/var/surnia-orig)"
fi
/usr/bin/python3 -I "$HERE/tools/activate.py" "$VOL"
/usr/bin/python3 -I "$HERE/tools/tallapps.py" "$VOL"
/usr/bin/python3 -I "$HERE/tools/cameraui.py" "$VOL"      # the Camera app's 4-inch bar and shutter button
/usr/bin/python3 -I "$HERE/tools/addapp.py" "$VOL" --containers
# Crash reports the phone's system writes root-only (/private/var/logs/CrashReporter:
# backboardd's and launchd's reports on SpringBoard and others): a readable
# copy for the Mac user who ran this, in out/card-logs (replaced each time).
LOGS="$HERE/out/card-logs"
rm -rf "$LOGS"
mkdir -p "$LOGS"
# Once copied they are archived on the Mac (out/crash-archive/<time>, kept
# across runs) and deleted from the card. Kept on the card they piled up
# (run A14: 25 old mediaserverd reports, then ReportCrash stopped saving),
# and moved aside there they filled the card's 555 MB root volume (run H1e:
# "No space left on device", the UI froze). The old .surnia-seen folders
# are archived and removed too.
FREE_BEFORE=$(df -k "$VOL" | awk 'NR==2 {print $4}')
ARCH="$HERE/out/crash-archive/$(date +%Y%m%d-%H%M%S)"
mkdir -p "$ARCH"
RCR="$VOL/private/var/logs/CrashReporter"
if [ -d "$RCR" ]; then
    find "$RCR" -maxdepth 1 -type f -name '*.plist' -exec cp {} "$LOGS/" \; -exec cp {} "$ARCH/" \; -exec rm {} \;
    find "$RCR" -maxdepth 1 -type l -name 'LatestCrash*' -exec rm {} \;
fi
if [ -d "$RCR.surnia-seen" ]; then
    mkdir -p "$ARCH/root-seen"
    cp -p "$RCR.surnia-seen"/* "$ARCH/root-seen/" 2>/dev/null || true
    rm -rf "$RCR.surnia-seen"
fi
# and the port's own logs (surniamon's, the saved kernel log, surnia_hidd's),
# so the card's last run can be read after it is ejected.
# NUL bytes are dropped: backboardd's log (bblog.py) starts with a run of
# them after it was emptied here (run 78), which makes grep call it binary.
# ReportCrash's reports on our own programs (gpu/test: run G3b crashed).
mkdir -p "$LOGS/crash"
for f in "$VOL"/Library/Logs/CrashReporter/surnia_* "$VOL"/private/var/mobile/Library/Logs/CrashReporter/surnia_*; do
    [ -f "$f" ] && cp "$f" "$LOGS/crash/" && rm -f "$f"
done
for f in "$VOL"/private/var/surnia-*.txt; do
    [ -f "$f" ] && tr -d '\000' < "$f" > "$LOGS/$(basename "$f")"
done
# syslogd's file (below): this run's copy, then empty for the next. Its raw
# size and NUL count are kept too (an empty syslog.txt could be a file never
# written, or written but lost to NULs at power-off), and what the card's
# syslogd setup was for the run just finished.
SYSLOG="$VOL/private/var/log/syslog"
if [ -f "$SYSLOG" ]; then
    tr -d '\000' < "$SYSLOG" > "$LOGS/syslog.txt"
    RAW=$(wc -c < "$SYSLOG" | tr -d ' ')
    NUL=$(tr -cd '\000' < "$SYSLOG" | wc -c | tr -d ' ')
    SL="syslog $RAW bytes on the card, $NUL of them NUL"
else
    SL="no syslog file on the card"
fi
{
    echo "$SL"
    echo "VirtualAudio.plugin in HAL during the run: $WAS"
    echo "syslog.conf:"; cat "$VOL/private/etc/syslog.conf" 2>/dev/null || echo "(none)"
    echo "syslogd ProgramArguments:"
    /usr/bin/plutil -extract ProgramArguments json -o - "$VOL/System/Library/LaunchDaemons/com.apple.syslogd.plist" 2>&1
    echo; echo "/private/var/log:"; ls -la "$VOL/private/var/log" 2>&1
} > "$LOGS/card-state.txt"
STEP="programs and logs"
# The Wi-Fi interface's service in iOS's network settings; SURNIA_WIFI=off takes it out.
if [ "${SURNIA_WIFI:-on}" = off ]; then
    /usr/bin/python3 -I "$HERE/tools/netprefs.py" "$VOL" remove
else
    /usr/bin/python3 -I "$HERE/tools/netprefs.py" "$VOL"
fi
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
# VirtualAudio's own log level (its Log.cpp: domain com.apple.audio.virtualaudio,
# key logpriority = error|warning|note|info|details|minutiae, and the trace*
# category keys, below). mediaserverd
# runs as mobile; "details" shows device creation step by step (run A5's
# deadlock). Off unless VALOG=<level> is given (sudo VALOG=details tools/sd_update.sh).
VAPREF="$VOL/private/var/mobile/Library/Preferences/com.apple.audio.virtualaudio.plist"
if [ "${VALOG:-off}" = off ]; then
    rm -f "$VAPREF"
else
    mkdir -p "$(dirname "$VAPREF")"
    /usr/bin/python3 -I - "$VAPREF" "${VALOG:-off}" <<'PY'
import plistlib, sys
# Messages above "warning" also need their category's trace key set to 1
# (RunTimeDefaults.cpp: a number, boolean or numeric string; run A6 showed
# nothing new with logpriority alone). All but traceio (every IO cycle).
cats = """virtualaudiocontrol virtualaudiodevice virtualaudioplugin virtualaudioport
virtualaudiostream singleton devicemanager routingmanager portmanager
systemsettingsmanager iapmanager coretelephonyinterface utilities object
serialization aggregatedevice device control routinghandler routingutilities
portutilities stream port platformutilities dsp anc headphones routing
sampleformat samplerate volume airtunes bluetooth displayport usbiap""".split()
d = {"logpriority": sys.argv[2], "tracepriority": sys.argv[2], "printthreadid": 1}
d.update({"trace" + c: 1 for c in cats})
with open(sys.argv[1], "wb") as f:
    plistlib.dump(d, f, fmt=plistlib.FMT_BINARY)
PY
    chown 501:501 "$VAPREF"
    chmod 600 "$VAPREF"
fi
# Crash reports of mobile-user processes (mediaserverd, SpringBoard, ...):
# copied, archived on the Mac and deleted from the card, as the root ones.
MCR="$VOL/private/var/mobile/Library/Logs/CrashReporter"
if [ -d "$MCR" ]; then
    mkdir -p "$LOGS/mobile" "$ARCH/mobile"
    find "$MCR" -maxdepth 1 -type f -name '*.plist' -exec cp {} "$LOGS/mobile/" \; \
        -exec cp {} "$ARCH/mobile/" \; -exec rm {} \;
    find "$MCR" -maxdepth 1 -type l -name 'LatestCrash-*' -exec rm {} \;
fi
if [ -d "$MCR.surnia-seen" ]; then
    mkdir -p "$ARCH/mobile-seen"
    cp -p "$MCR.surnia-seen"/* "$ARCH/mobile-seen/" 2>/dev/null || true
    rm -rf "$MCR.surnia-seen"
fi
# /private/var/tmp: temporary files left from earlier boots (12 MB in run
# H1f, with 9 MB free on the card). Nothing there survives a reboot's use.
[ -d "$VOL/private/var/tmp" ] && find "$VOL/private/var/tmp" -mindepth 1 -delete 2>/dev/null || true
FREE_AFTER=$(df -k "$VOL" | awk 'NR==2 {print $4}')
FREE="card free space: $((FREE_BEFORE / 1024)) MB before, $((FREE_AFTER / 1024)) MB after clearing crash reports and /private/var/tmp"
echo "$FREE" >> "$LOGS/card-state.txt"
# What fills the card (run H1e: 7 MB free with the crash reports gone): the
# largest folders, two levels into /private/var and one into the rest.
{
    echo; echo "largest folders (MB):"
    du -xmd 2 "$VOL/private/var" 2>/dev/null | sort -rn | head -15
    du -xmd 1 "$VOL" 2>/dev/null | sort -rn | head -10
} >> "$LOGS/card-state.txt"
# backboardd appends to its log every boot: start the next run's empty.
BBLOG="$VOL/private/var/surnia-backboardd.txt"
[ -f "$BBLOG" ] && : > "$BBLOG"
[ -n "${SUDO_UID:-}" ] && chown -R "$SUDO_UID:${SUDO_GID:-20}" "$LOGS" "$HERE/out/crash-archive"
chmod -R u+rw "$LOGS" "$HERE/out/crash-archive"
rm -rf "$VOL/.fseventsd" "$VOL/.Spotlight-V100" "$VOL/.Trashes" 2>/dev/null || true
STEP="network settings and clean-up"
sync
diskutil eject "$VOL" >/dev/null || diskutil eject "$VOL" >/dev/null || { echo "eject the card in Finder before taking it out" >&2; }
DONE=yes
date "+updated %Y-%m-%d %H:%M:%S" > "$HERE/out/card-update.txt"
echo "$SL; VirtualAudio was $WAS during the run (out/card-logs/card-state.txt)"
echo "$FREE (old reports in out/crash-archive)"
echo "card updated (surniamon, surnia_keybag, surnia_hidd and their launchd plists, all root:wheel; $VA; syslog to /private/var/log/syslog) and ejected; crash reports, syslog and surnia logs copied to out/card-logs"

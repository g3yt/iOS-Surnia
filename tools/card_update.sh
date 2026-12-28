#!/bin/bash
# Update the card while it stays in the phone, then start iOS.
#
#   tools/card_update.sh [IMAGE]      install (tools/sd_update.sh, asks for the Mac password), then boot IMAGE
#   tools/card_update.sh logs         show the card on the Mac, install nothing
#   tools/card_update.sh done         eject the card again and put the phone in fastboot
#
# The phone is in fastboot or already in Android. Android (out/android-debug.img, started
# from memory, nothing flashed) shows the whole card to the Mac as a USB drive
# (f_mass_storage; tried 2026-12-27). Settings for sd_update.sh go after sudo as always:
# they are passed on when set here: SURNIA_CAMERA, SURNIA_GL_SWITCHES, SURNIA_GL_ENGINE, SURNIA_CA_GPU.
set -euo pipefail
HERE=$(cd "$(dirname "$0")/.." && pwd)
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
G=/sys/class/android_usb/android0
die() { echo "*** $*" >&2; exit 1; }
android() { adb devices | grep -q 'device$'; }
in_fastboot() { fastboot devices | grep -q fastboot; }
card() { ls -d /Volumes/BrightonMaps* 2>/dev/null | head -1 || true; }
until_true() { local n=$1; shift; for ((i = 0; i < n; i++)); do "$@" && return 0; sleep 1; done; return 1; }
has_card() { local v; v=$(card); [ -n "$v" ] && [ -d "$v/private/var" ]; }     # the folder is there a moment before what is in it
no_card() { ! has_card; }
# a command as root in Android, through the helper in out/android-debug.img
root() {
    printf '%s\n' "$1" > "$TMP/cmd.sh"
    adb shell rm -f /data/local/tmp/out.txt
    adb push "$TMP/cmd.sh" /data/local/tmp/cmd.sh >/dev/null 2>&1
    until_true 20 root_done || die "Android's root helper did not answer"
    adb shell cat /data/local/tmp/out.txt | tr -d '\r'
}
root_done() { adb shell ls /data/local/tmp/ | tr -d '\r' | grep -qx out.txt; }

put_away() {
    local v; v=$(card)
    if [ -n "$v" ]; then
        sync
        diskutil eject "$v" >/dev/null || die "the Mac still uses the card: close what is open on it, then: tools/card_update.sh done"
    fi
    until_true 20 no_card || die "the card is still mounted"
    if android; then adb reboot bootloader; fi
    until_true 40 in_fastboot || die "the phone did not come to fastboot"
}

show() {
    if has_card; then echo "the card is already on the Mac"; return; fi
    if ! android; then
        in_fastboot || die "phone neither in fastboot nor in Android"
        echo "starting Android from memory (about 25 s)"
        fastboot boot "$HERE/out/android-debug.img" >/dev/null 2>&1
        until_true 80 android || die "Android did not start"
        sleep 6
    fi
    root 'grep mmcblk1p1 /proc/partitions || echo NOCARD' | grep -q mmcblk1p1 || die "Android does not see the card: take it out, put it back in"
    cat > "$TMP/show.sh" <<S
sleep 2
echo 0 > $G/enable
echo mass_storage,ffs > $G/functions
echo 0 > $G/f_mass_storage/lun/ro
echo /dev/block/mmcblk1 > $G/f_mass_storage/lun/file
echo 1 > $G/enable
S
    adb push "$TMP/show.sh" /data/local/tmp/show.sh >/dev/null 2>&1
    root '(/system/bin/sh /data/local/tmp/show.sh </dev/null >/dev/null 2>&1 &); echo ok' >/dev/null
    until_true 40 has_card || die "the card did not appear on the Mac"
    echo "card: $(card)"
}

case "${1:-}" in
logs) show ;;
done) put_away; echo "phone in fastboot" ;;
*)
    IMG=${1:-$HERE/out/surnia-io-new.img}
    [ -f "$IMG" ] || die "no $IMG"
    show
    ENVS=()
    for n in SURNIA_CAMERA SURNIA_GL_SWITCHES SURNIA_GL_ENGINE SURNIA_CA_GPU; do
        [ -n "${!n:-}" ] && ENVS+=("$n=${!n}")
    done
    sudo ${ENVS[@]+"${ENVS[@]}"} "$HERE/tools/sd_update.sh"
    grep -q '^updated' "$HERE/out/card-update.txt" || die "the card was not updated"
    put_away
    fastboot boot "$IMG"
    echo "iOS is starting" ;;
esac

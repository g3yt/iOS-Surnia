#!/bin/sh
# rootfs_trim.sh MOUNT: cut the iOS 6.1.3 (10B329) root filesystem down to what
# the boot to the Lock Screen needs, so it fits in RAM on surnia (no storage
# driver yet: the root is an md RAM disk).
#
# MOUNT must be a read-write mount of a *copy* of the decrypted root image
# (see the Makefile's rootfs target), attached with `-owners off` so the
# on-disk owners (root, mobile) stay as Apple set them. Only data is removed:
# every framework, library and daemon binary stays, and code runs from the
# dyld shared cache.
set -eu
M=${1:?usage: rootfs_trim.sh MOUNT}
[ -x "$M/sbin/launchd" ] && [ -f "$M/System/Library/CoreServices/SystemVersion.plist" ] ||
    { echo "$M is not an iOS root filesystem" >&2; exit 1; }
M=$(cd "$M" && pwd -P)
mount | grep -q " on $M " || { echo "$M is not a mount point" >&2; exit 1; }
cd "$M"

rmr() { for p in "$@"; do [ -e "$p" ] || [ -L "$p" ] && rm -rf -- "$p"; done; return 0; }

# Factory assets copied into /var/mobile on first boot (186 MB).
rmr private/var/mobile/Library/PreinstalledAssets

# Apps: not needed for the Lock Screen. Setup (activation) and Preferences stay.
for a in Applications/*.app; do
    case "$a" in Applications/Setup.app|Applications/Preferences.app) ;; *) rmr "$a" ;; esac
done

# Fonts: Latin UI fonts stay (Helvetica, Helvetica Neue, Courier, Arial, Georgia,
# Times, Avenir, Trebuchet, Verdana) with LockClock (the Lock Screen clock),
# PhoneKeyCaps/Phonepad (passcode keypad), DB_LCD, LastResort and Fallback.
cd System/Library/Fonts/Cache
rmr STHeiti-*.ttc Hiragino*.otf AppleSDGothicNeo*.otf AppleGothic.otf *SangamMN.ttc GurmukhiMN.ttc \
    Kailasa.ttc EuphemiaCAS.ttc Thonburi*.ttf GeezaPro*.ttf ArialHB*.ttf HKGPW3UI.ttf \
    AppleColorEmoji@2x.ttf Zapfino.ttf Papyrus.ttc Chalkduster.ttf AcademyEngraved.ttf Copperplate.ttc \
    _H_AmericanTypewriter.ttc _H_Baskerville.ttc _H_Bodoni*.tt? _H_BradleyHand-Bold.ttf \
    _H_ChalkboardSE.ttc _H_Cochin.ttc _H_Didot.ttc _H_Futura.ttc _H_GillSans.ttc _H_HoeflerText.ttc \
    _H_Marion.ttc _H_MarkerFelt*.ttf _H_Noteworthy.ttc _H_Optima.ttc _H_Palatino.ttc _H_PartyLET.ttf \
    _H_SnellRoundhand.ttc
cd "$M"

# Keyboards and language data (English keyboard stays).
for t in System/Library/TextInput/*; do
    case "$t" in */TextInput_en.bundle) ;; *) rmr "$t" ;; esac
done
rmr System/Library/LinguisticData usr/share/mecabra usr/share/tokenizer usr/share/langid

# Speech, handwriting and workout data (the frameworks' binaries stay).
rmr System/Library/PrivateFrameworks/VoiceServices.framework/TTSResources \
    System/Library/PrivateFrameworks/VoiceServices.framework/RecognitionResources \
    System/Library/PrivateFrameworks/SportsWorkout.framework/voices \
    System/Library/PrivateFrameworks/CoreHandwriting.framework/CDModel-bin

# Siri, Game Center artwork, map road-shield packs, the location factory
# database, spelling dictionaries other than English, VoiceOver.
rmr System/Library/SpringBoardPlugins/Assistant.uibundle System/Library/Assistant \
    System/Library/Frameworks/GameKit.framework/GameKit@2x.artwork \
    System/Library/Frameworks/GameKit.framework/GameKit@2x~iphone.artwork \
    System/Library/PrivateFrameworks/GeoServices.framework/*.shieldpack \
    System/Library/Frameworks/CoreLocation.framework/Support/factory.db \
    System/Library/CoreServices/VoiceOverTouch.app
for l in System/Library/PrivateFrameworks/ProofReader.framework/*.lproj; do
    case "$l" in */English.lproj) ;; *) rmr "$l" ;; esac
done

# Baseband firmware updates, wallpapers (SpringBoard falls back to black),
# ringtones, developer tools.
rmr usr/standalone/update Library/Wallpaper Library/Ringtones Developer

du -sk . 2>/dev/null | awk '{ printf "rootfs_trim: %d MB left\n", $1 / 1024 }'

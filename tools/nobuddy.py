#!/usr/bin/env python3
"""nobuddy.py VOLUME: skip the first-run Setup app on a surnia root card.

SpringBoard (10B329) launches /Applications/Setup.app when Preferences'
PSSetupAssistantNeedsToRun() returns true. That function first reads the
boolean ForceNoBuddy from the com.apple.purplebuddy preferences of user
mobile; when it is true it returns false at once, and the other keys
(SetupVersion, SetupDone) are not looked at. Setup.app itself stays on the
card, untouched, and can be brought back by removing the key.

The value is read for kCFPreferencesCurrentHost, so CFPreferences looks in
mobile's Library/Preferences/ByHost/com.apple.purplebuddy.<host id>.plist.
The host id is the device's own: it is taken from the names of the ByHost
files iOS has already written on this card (DOMAIN.<id>.plist). If there are
none yet, nothing can be named correctly, so the key goes only into the
plain domain file and this says so; boot once more and run it again.

Run as root (sd_update.sh does): the files belong to mobile (uid 501).
"""
import os
import plistlib
import re
import sys

MOBILE = 501
DOMAIN = "com.apple.purplebuddy"
KEY = "ForceNoBuddy"
# DOMAIN.<id>.plist; the id is a UUID or a 12-digit MAC on CoreFoundation's builds
HOSTFILE = re.compile(r"^.+\.([0-9A-Fa-f]{8}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{12}|[0-9A-Fa-f]{12})\.plist$")


def set_key(path):
    prefs, fmt = {}, plistlib.FMT_BINARY
    if os.path.exists(path):
        with open(path, "rb") as f:
            data = f.read()
        if data:
            fmt = plistlib.FMT_XML if data.lstrip().startswith(b"<") else plistlib.FMT_BINARY
            prefs = plistlib.loads(data)
    prefs[KEY] = True
    with open(path, "wb") as f:
        plistlib.dump(prefs, f, fmt=fmt)
    os.chown(path, MOBILE, MOBILE)
    os.chmod(path, 0o600)


def main():
    vol = sys.argv[1]
    pdir = os.path.join(vol, "private/var/mobile/Library/Preferences")
    if not os.path.isdir(pdir):
        sys.exit("%s: no mobile preferences folder" % pdir)
    set_key(os.path.join(pdir, DOMAIN + ".plist"))

    byhost = os.path.join(pdir, "ByHost")
    ids = set()
    if os.path.isdir(byhost):
        for name in os.listdir(byhost):
            m = HOSTFILE.match(name)
            if m:
                ids.add(m.group(1))
    if not ids:
        print("Setup: ForceNoBuddy set in %s.plist; no ByHost files on the card yet, so the host id is"
              " unknown: boot iOS once more, then run sd_update again" % DOMAIN)
        return
    if len(ids) > 1:
        print("Setup: several host ids in ByHost (%s); writing for each" % ", ".join(sorted(ids)))
    for hid in sorted(ids):
        set_key(os.path.join(byhost, "%s.%s.plist" % (DOMAIN, hid)))
    print("Setup: ForceNoBuddy set for host %s; Setup.app will not launch" % ", ".join(sorted(ids)))


if __name__ == "__main__":
    main()

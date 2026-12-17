#!/usr/bin/env python3
"""bblog.py VOLUME: turn on backboardd's touch log on a surnia root card.

backboardd (10B329) logs through its own categories. A category is on when
its name is in the BackBoardLogging array of the com.apple.backboardd
preferences (read at backboardd+0x69a4). The touch handler
(backboardd+0xcf08) logs each hand event under "touch". The lines go out
through NSLogv, and backboardd's launchd job sets CFLOG_FORCE_STDERR, so they
land on its stderr. That stderr is /dev/console, which no saved log
captures, so this points it at LOG on the card instead.

What it changes on VOLUME:
  - mobile's com.apple.backboardd.plist: BackBoardLogging gets "touch".
    backboardd runs as mobile (uid 501).
  - System/Library/LaunchDaemons/com.apple.backboardd.plist: StandardErrorPath
    becomes LOG. The first run copies the original job to
    private/var/surnia-orig/, outside LaunchDaemons, so launchd never loads
    the copy.
  - LOG is created empty, owned by mobile, if it is missing.

Run as root (sd_update.sh does): the files belong to root and mobile.
"""
import os
import plistlib
import shutil
import sys

LOG = "/private/var/surnia-backboardd.txt"
MOBILE = 501


def main():
    vol = sys.argv[1]
    pref = os.path.join(vol, "private/var/mobile/Library/Preferences/com.apple.backboardd.plist")
    prefs = {}
    fmt = plistlib.FMT_BINARY
    if os.path.exists(pref):
        with open(pref, "rb") as f:
            data = f.read()
        fmt = plistlib.FMT_XML if data.lstrip().startswith(b"<") else plistlib.FMT_BINARY
        prefs = plistlib.loads(data)
    cats = list(prefs.get("BackBoardLogging", []))
    if "touch" not in cats:
        cats.append("touch")
    prefs["BackBoardLogging"] = cats
    with open(pref, "wb") as f:
        plistlib.dump(prefs, f, fmt=fmt)
    os.chown(pref, MOBILE, MOBILE)
    os.chmod(pref, 0o600)

    job = os.path.join(vol, "System/Library/LaunchDaemons/com.apple.backboardd.plist")
    keep = os.path.join(vol, "private/var/surnia-orig")
    os.makedirs(keep, exist_ok=True)
    orig = os.path.join(keep, "com.apple.backboardd.plist")
    if not os.path.exists(orig):
        shutil.copy2(job, orig)
    with open(job, "rb") as f:
        data = f.read()
    fmt = plistlib.FMT_XML if data.lstrip().startswith(b"<") else plistlib.FMT_BINARY
    j = plistlib.loads(data)
    if j.get("Label") != "com.apple.backboardd":
        sys.exit("%s: not backboardd's job" % job)
    j["StandardErrorPath"] = LOG
    with open(job, "wb") as f:
        plistlib.dump(j, f, fmt=fmt)
    os.chown(job, 0, 0)
    os.chmod(job, 0o644)

    log = os.path.join(vol, LOG.lstrip("/"))
    if not os.path.exists(log):
        open(log, "wb").close()
    os.chown(log, MOBILE, MOBILE)
    os.chmod(log, 0o644)
    print("backboardd: touch log on, stderr to %s" % LOG)


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""bblog.py VOLUME [on|off] [layers]: backboardd's stderr to a file on a surnia root
card, and its touch log on or off (default off).

The touch log is about 8 lines per touch event, each written to the file and
through syslogd (to its file and the console): run C11's syslogd used 72 s of
CPU and backboardd, whose main thread handles the touches, formatted them all.
Turn it on only to debug touches.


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
  - Its environment gets CA_DISABLE_DETACHED=1 (removed again with "layers"):
    CoreAnimation then draws every layer into one picture on the GPU instead
    of handing an app's GL layer to the display as a second one (QuartzCore's
    detach_contents tests the flag). msm8916 has a single scaling pipe, so
    two layers had to be mixed by the CPU: ~70 ms a frame.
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
    on = len(sys.argv) > 2 and sys.argv[2] == "on"
    pref = os.path.join(vol, "private/var/mobile/Library/Preferences/com.apple.backboardd.plist")
    prefs = {}
    fmt = plistlib.FMT_BINARY
    if os.path.exists(pref):
        with open(pref, "rb") as f:
            data = f.read()
        fmt = plistlib.FMT_XML if data.lstrip().startswith(b"<") else plistlib.FMT_BINARY
        prefs = plistlib.loads(data)
    cats = [c for c in prefs.get("BackBoardLogging", []) if c != "touch"]
    if on:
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
    layers = "layers" in sys.argv[3:]
    env = j.setdefault("EnvironmentVariables", {})
    env.pop("CA_DISABLE_DETACHED", None)
    if not layers:
        env["CA_DISABLE_DETACHED"] = "1"
    with open(job, "wb") as f:
        plistlib.dump(j, f, fmt=fmt)
    os.chown(job, 0, 0)
    os.chmod(job, 0o644)

    log = os.path.join(vol, LOG.lstrip("/"))
    if not os.path.exists(log):
        open(log, "wb").close()
    os.chown(log, MOBILE, MOBILE)
    os.chmod(log, 0o644)
    print("backboardd: touch log %s, stderr to %s, %s" % ("on" if on else "off", LOG,
          "separate display layers" if layers else "one picture (CA_DISABLE_DETACHED)"))


if __name__ == "__main__":
    main()

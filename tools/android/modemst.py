#!/usr/bin/env python3
"""modemst.py: copy the modem's settings partitions (modemst1, modemst2, fsc, fsg) off the phone,
through root on Android, into fw/modem/settings. They are only read, never written. They hold the
phone's own number (IMEI) and radio calibration: the folder is private, not in the repository, and
nothing from inside the files is printed. tools/sd_update.sh puts them on the card, where the port's
modem driver uses the copies (docs/MODEM-PLAN.md)."""
import os
import subprocess
import sys
import tempfile
import time

NAMES = ("modemst1", "modemst2", "fsc", "fsg")
HERE = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
OUT = os.path.join(HERE, "fw", "modem", "settings")
TMP = "/data/local/tmp"


def adb(*a):
    return subprocess.run(["adb", *a], capture_output=True)


def root(cmd, wait=60):
    with tempfile.TemporaryDirectory() as t:
        with open(os.path.join(t, "cmd.sh"), "w") as f:
            f.write(cmd + "\n")
        adb("shell", f"rm -f {TMP}/out.txt")
        adb("push", os.path.join(t, "cmd.sh"), f"{TMP}/cmd.sh")
    for _ in range(wait * 2):
        if b"out.txt" in adb("shell", f"ls {TMP}/").stdout:
            return adb("shell", f"cat {TMP}/out.txt").stdout.decode(errors="replace")
        time.sleep(0.5)
    sys.exit("no answer from the root helper on the phone (tools/android_debug_boot.py)")


def main():
    os.makedirs(OUT, mode=0o700, exist_ok=True)
    os.chmod(OUT, 0o700)
    os.umask(0o077)
    bad = 0
    for n in NAMES:
        r = root(f"p=$(ls -d /dev/block/bootdevice/by-name/{n} /dev/block/platform/*/by-name/{n} "
                 f"/dev/block/platform/*/*/by-name/{n} 2>/dev/null | head -n 1)\n"
                 f"[ -n \"$p\" ] && dd if=$p of={TMP}/{n}.bin bs=4096 && chmod 644 {TMP}/{n}.bin && echo COPIED")
        path = os.path.join(OUT, n)
        if "COPIED" in r:
            adb("pull", f"{TMP}/{n}.bin", path)
        root(f"rm -f {TMP}/{n}.bin")
        size = os.path.getsize(path) if os.path.exists(path) else 0
        if size:
            os.chmod(path, 0o600)
        print(f"{n}: {size} bytes" if size else f"{n}: NOT copied")
        bad += not size
    return bad != 0


if __name__ == "__main__":
    sys.exit(main())

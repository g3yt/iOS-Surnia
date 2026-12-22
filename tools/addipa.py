#!/usr/bin/env python3
"""Unpack an .ipa's app to out/apps, from where sd_update.sh installs it.

    python3 -I tools/addipa.py FILE.ipa

Refuses paths that leave the app, apps without 32-bit ARM code, and ones
still encrypted for another device. Nothing of the app is run.
Standard library only.
"""
import os
import plistlib
import shutil
import struct
import sys
import zipfile

OUT = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "out", "apps")


def check(b):
    """None if b has an armv7 (or v6, v7s) slice that is not encrypted, else why not."""
    heads = [0]
    if b[:4] == b"\xca\xfe\xba\xbe":
        heads = [struct.unpack_from(">5I", b, 8 + 20 * k)[2] for k in range(struct.unpack_from(">I", b, 4)[0])]
    arm = False
    for o in heads:
        magic, cpu, _, _, n = struct.unpack_from("<5I", b, o)
        if magic != 0xFEEDFACE or cpu != 12:
            continue
        arm = True
        p = o + 28
        for _ in range(n):
            c, s = struct.unpack_from("<II", b, p)
            if c == 0x21 and struct.unpack_from("<I", b, p + 16)[0]:
                return "its code is still encrypted (App Store copy)"
            p += s
    return None if arm else "no 32-bit ARM code"


def main(argv):
    if len(argv) != 2:
        raise SystemExit(__doc__)
    with zipfile.ZipFile(argv[1]) as z:
        info = [n for n in z.namelist() if n.startswith("Payload/") and n.endswith(".app/Info.plist") and n.count("/") == 2]
        if len(info) != 1:
            raise SystemExit("not one app in Payload/")
        pre = info[0][:-len("Info.plist")]
        name = pre.split("/")[1]
        exe = plistlib.loads(z.read(info[0]))["CFBundleExecutable"]
        why = check(z.read(pre + exe))
        if why:
            raise SystemExit("%s: %s" % (name, why))
        tmp = os.path.realpath(os.path.join(OUT, "." + name + ".new"))
        shutil.rmtree(tmp, ignore_errors=True)
        for i in z.infolist():
            if not i.filename.startswith(pre) or i.is_dir() or i.filename.endswith(".DS_Store"):
                continue
            q = os.path.realpath(os.path.join(tmp, i.filename[len(pre):]))
            if not q.startswith(tmp + os.sep):
                raise SystemExit("unsafe path in the archive: %r" % i.filename)
            os.makedirs(os.path.dirname(q), exist_ok=True)
            with open(q, "wb") as f:
                f.write(z.read(i))
    dst = os.path.join(OUT, name)
    shutil.rmtree(dst, ignore_errors=True)
    os.rename(tmp, dst)
    print("%s -> %s; `sudo tools/sd_update.sh` puts it on the card" % (name, dst))


if __name__ == "__main__":
    main(sys.argv)

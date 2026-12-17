#!/usr/bin/env python3
"""activate.py VOLUME: make lockdownd report surnia as activated, locally.

iOS 6's lockdownd (10B329) decides the device's activation state in
dealwith_activation (lockdownd+0xf1bc). Without a server-issued activation
record it settles on "Unactivated", and SpringBoard then holds on the
activation screen. The same function already carries an all-local path that
sets ActivationState = "Activated" and writes it to the data ark and the
lockdown cache -- the "Short circuiting activation state to Activated."
branch (lockdownd+0xf480) that factory/internal units take. It is reached
when the internal check at lockdownd+0x1bca0 returns true.

This flips the one conditional branch that guards it (lockdownd+0xf22c,
beq.w -> b.w) into an unconditional branch, so every boot takes the local
Activated path. No network, no server: the state a dev-fused unit reaches
on its own. surnia is a Moto E running this port, not an iPhone; iOS 6
predates Activation Lock, so there is no account or anti-theft binding
here -- just the stock carrier/genuineness gate, which is meaningless on
non-Apple hardware.

The port boots with amfi_get_out_of_my_way=1 cs_enforcement_disable=1 and
already runs unsigned binaries, so the now-stale code signature is not
checked. The original lockdownd is kept in private/var/surnia-orig/ the
first time, so removing the patch restores it. Idempotent.

Run as root (sd_update.sh does).
"""
import os
import shutil
import struct
import sys

LD = "usr/libexec/lockdownd"
VA = 0xF22C                      # the beq.w that guards the short-circuit
ORIG = (0x00, 0xF0, 0x28, 0x81)  # beq.w 0xf480
PATCH = (0x00, 0xF0, 0x28, 0xB9)  # b.w  0xf480 (unconditional)


def file_offset(d, va):
    ncmds = struct.unpack_from("<I", d, 16)[0]
    o = 28
    for _ in range(ncmds):
        cmd, sz = struct.unpack_from("<II", d, o)
        if cmd == 1:  # LC_SEGMENT
            vaddr, vsize, foff, fsize = struct.unpack_from("<4I", d, o + 24)
            if vaddr <= va < vaddr + fsize:
                return va - vaddr + foff
        o += sz
    return None


def main():
    vol = sys.argv[1]
    path = os.path.join(vol, LD)
    if not os.path.exists(path):
        sys.exit("%s: lockdownd not on the card" % path)
    with open(path, "rb") as f:
        d = bytearray(f.read())
    if d[:4] != b"\xce\xfa\xed\xfe":
        sys.exit("%s: not a 32-bit Mach-O" % path)
    if b"dealwith_activation" not in d:
        sys.exit("%s: does not look like 10B329 lockdownd" % path)
    off = file_offset(d, VA)
    if off is None:
        sys.exit("%s: cannot map lockdownd+0x%x" % (path, VA))
    cur = tuple(d[off:off + 4])
    if cur == PATCH:
        print("Activation: lockdownd already reports Activated")
        return
    if cur != ORIG:
        sys.exit("Activation: lockdownd+0x%x is %s, not the expected %s; not patching"
                 % (VA, bytes(cur).hex(), bytes(ORIG).hex()))

    keep = os.path.join(vol, "private/var/surnia-orig")
    os.makedirs(keep, exist_ok=True)
    backup = os.path.join(keep, "lockdownd")
    if not os.path.exists(backup):
        shutil.copy2(path, backup)

    d[off:off + 4] = bytes(PATCH)
    st = os.stat(path)
    with open(path, "wb") as f:
        f.write(d)
    os.chown(path, st.st_uid, st.st_gid)
    os.chmod(path, st.st_mode & 0o7777)
    print("Activation: lockdownd patched to report Activated (original in surnia-orig/)")


if __name__ == "__main__":
    main()

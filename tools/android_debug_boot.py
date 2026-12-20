#!/usr/bin/env python3
"""Stock Android boot image -> one with a root adb shell, for `fastboot boot`
only (never flash): reads the clocks real Android runs the GPU's memory
path at (run C27: bimc_gpu, bimc_gfx and gfx_tbu measure 19.2 MHz under
iOS, which caps GPU memory traffic at ~250 MB/s; nothing we vote moves
them).

    tools/android_debug_boot.py STOCK_BOOT.img out/android-debug.img

Changes: default.prop in the ramdisk gets ro.secure=0, ro.adb.secure=0,
ro.debuggable=1 and persist.sys.usb.config=mtp,adb (adbd stays root, no
authorization prompt); the kernel command line gets enforcing=0
androidboot.selinux=permissive (debugfs readable). Kernel, device trees and
everything on the phone's storage are untouched; the next normal boot is
stock Android again.

Then, with Android up:
    adb shell 'mount -t debugfs none /sys/kernel/debug 2>/dev/null;
               for c in gcc_bimc_gpu_clk gcc_bimc_gfx_clk gcc_gfx_tbu_clk
                        gcc_oxili_gfx3d_clk bimc_clk; do
                 echo $c $(cat /sys/kernel/debug/clk/$c/measure); done'
"""
import gzip
import struct
import sys

PROPS = {
    b"ro.secure": b"0",
    b"ro.adb.secure": b"0",
    b"ro.debuggable": b"1",
    b"persist.sys.usb.config": b"mtp,adb",
}
CMDLINE_ADD = b" enforcing=0 androidboot.selinux=permissive rpm_smd.debug_mask=3 log_buf_len=4M"

# A user build's adbd always drops to the shell user (no ALLOW_ADBD_ROOT),
# and ignores androidboot.selinux. So: init switches SELinux to permissive
# itself, and runs a root helper that executes /data/local/tmp/cmd.sh (pushed
# by adb as the shell user) and writes its output to /data/local/tmp/out.txt.
INIT_RC_ADD = b"""
on early-init
    setenforce 0

service surniadbg /system/bin/sh /sbin/surnia-dbg.sh
    class core
    user root
    group root
    seclabel u:r:init:s0
"""
DBG_SH = b"""#!/system/bin/sh
while true; do
  if [ -f /data/local/tmp/cmd.sh ]; then
    mv /data/local/tmp/cmd.sh /data/local/tmp/cmd.run
    /system/bin/sh /data/local/tmp/cmd.run > /data/local/tmp/out.tmp 2>&1
    chmod 666 /data/local/tmp/out.tmp
    mv /data/local/tmp/out.tmp /data/local/tmp/out.txt
  fi
  sleep 1
done
"""


def pad(n, page):
    return (page - n % page) % page


def cpio_entries(data):
    off = 0
    while True:
        if data[off:off + 6] != b"070701":
            raise SystemExit("ramdisk: not a newc cpio at %d" % off)
        f = [int(data[off + 6 + 8 * i: off + 14 + 8 * i], 16) for i in range(13)]
        namesize, filesize = f[11], f[6]
        name = data[off + 110: off + 110 + namesize - 1]
        p = off + 110 + namesize
        p += (4 - p % 4) % 4
        body = data[p:p + filesize]
        end = p + filesize
        end += (4 - end % 4) % 4
        yield f, name, body
        if name == b"TRAILER!!!":
            return
        off = end


def cpio_write(entries):
    out = bytearray()
    for f, name, body in entries:
        f = list(f)
        f[6] = len(body)
        f[11] = len(name) + 1
        out += b"070701" + b"".join(b"%08X" % v for v in f) + name + b"\0"
        out += b"\0" * ((4 - len(out) % 4) % 4)
        out += body
        out += b"\0" * ((4 - len(out) % 4) % 4)
    out += b"\0" * ((512 - len(out) % 512) % 512)
    return bytes(out)


def fix_props(body):
    lines, seen = [], set()
    for line in body.split(b"\n"):
        k = line.split(b"=", 1)[0].strip()
        if k in PROPS:
            line = k + b"=" + PROPS[k]
            seen.add(k)
        lines.append(line)
    if lines and lines[-1] == b"":
        lines.pop()
    for k, v in PROPS.items():
        if k not in seen:
            lines.append(k + b"=" + v)
    return b"\n".join(lines) + b"\n"


def permissive_policy(p):
    """Every SELinux type permissive: the policy's permissive-type bitmap
    (right after the policy capabilities, near the file's start) set for
    type values 0-4095. A user build's init refuses setenforce 0."""
    if struct.unpack_from("<I", p, 0)[0] != 0xF97CFF8C:
        raise SystemExit("sepolicy: bad magic")
    off = 8 + struct.unpack_from("<I", p, 4)[0]
    ver = struct.unpack_from("<I", p, off)[0]
    if ver < 23:
        raise SystemExit("sepolicy: version %d has no permissive map" % ver)
    off += 16
    for which in ("capabilities", "permissive"):
        mu, hb, cnt = struct.unpack_from("<3I", p, off)
        if mu != 64:
            raise SystemExit("sepolicy: odd bitmap")
        if which == "permissive":
            nodes = b"".join(struct.pack("<IQ", 64 * i, 0xFFFFFFFFFFFFFFFF) for i in range(64))
            return p[:off] + struct.pack("<3I", 64, 4096, 64) + nodes + p[off + 12 + 12 * cnt:]
        off += 12 + 12 * cnt


def main():
    src, dst = sys.argv[1], sys.argv[2]
    d = open(src, "rb").read()
    if d[:8] != b"ANDROID!":
        raise SystemExit("not an Android boot image")
    ks, ka, rs, ra, ss, sa, ta, page, dts = struct.unpack_from("<9I", d, 8)
    off = page
    kernel = d[off:off + ks]
    off += ks + pad(ks, page)
    ramdisk = d[off:off + rs]
    off += rs + pad(rs, page)
    second = d[off:off + ss]
    off += ss + pad(ss, page)
    dt = d[off:off + dts]
    entries = list(cpio_entries(gzip.decompress(ramdisk)))
    found = False
    for i, (f, name, body) in enumerate(entries):
        if name == b"default.prop":
            entries[i] = (f, name, fix_props(body))
            found = True
            print(entries[i][2].decode(errors="replace"))
    if not found:
        raise SystemExit("ramdisk: no default.prop")
    for i, (f, name, body) in enumerate(entries):
        if name == b"init.rc":
            entries[i] = (f, name, body + INIT_RC_ADD)
            break
    else:
        raise SystemExit("ramdisk: no init.rc")
    for i, (f, name, body) in enumerate(entries):
        if name == b"sepolicy":
            entries[i] = (f, name, permissive_policy(body))
    ino = max(f[0] for f, _, _ in entries) + 1
    newf = [ino, 0o100750, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0]
    entries.insert(len(entries) - 1, (newf, b"sbin/surnia-dbg.sh", DBG_SH))
    newrd = gzip.compress(cpio_write(entries), 9)
    hdr = bytearray(d[:page])
    cmd = hdr[64:64 + 512].split(b"\0")[0]
    if CMDLINE_ADD.strip() not in cmd:
        cmd += CMDLINE_ADD
    if len(cmd) >= 512:
        raise SystemExit("command line too long")
    hdr[64:64 + 512] = cmd + b"\0" * (512 - len(cmd))
    struct.pack_into("<I", hdr, 16, len(newrd))
    hdr[576:576 + 32] = b"\0" * 32              # id: not checked by the bootloader
    out = bytes(hdr) + kernel + b"\0" * pad(ks, page) + newrd + b"\0" * pad(len(newrd), page)
    out += second + b"\0" * pad(ss, page) + dt + b"\0" * pad(dts, page)
    open(dst, "wb").write(out)
    print("%s: %d bytes; command line: %s" % (dst, len(out), cmd.decode()))


if __name__ == "__main__":
    main()

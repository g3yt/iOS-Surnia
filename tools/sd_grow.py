#!/usr/bin/env python3
"""Grow the card's iOS partition and volume to fill the whole microSD card,
keeping everything on it.

    sudo python3 tools/sd_grow.py            (asks before writing)
    sudo python3 tools/sd_grow.py --yes      (does not ask)

The card was made by tools/mksdroot.py: an MBR with one partition (type
0xAF at LBA 2048) exactly the size of the 530 MB root volume, so iOS saw a
555 MB disk however large the card. macOS cannot grow that volume in place
("file system volume format does not support resizing", diskutil
resizeVolume, tried on a copy 2026-12-19), but hdiutil resize grows a bare
HFS+ image. So:

1. back up the card's first MiB (the MBR) and the whole partition to
   out/card-backup/<time>/ (mbr.bin, root.hfs);
2. copy root.hfs, grow the copy with hdiutil resize to the card's size
   less 1 MiB, and check it with fsck_hfs;
3. write to the card only what the grown volume holds: its data (the old
   volume's 530 MB, the new alternate volume header at its end) and, in
   full, the extents of its special files (allocation bitmap, B-trees), so
   no stale bytes on the card are read as metadata; the rest of the card
   is free space to HFS+, its contents irrelevant;
4. read every written range back and compare, then write the new MBR.

To undo: write mbr.bin to the card's first MiB and root.hfs at 1 MiB
(sudo dd if=mbr.bin of=/dev/rdiskN bs=1m; sudo dd if=root.hfs
of=/dev/rdiskN bs=1m seek=1).
"""
import hashlib
import os
import plistlib
import shutil
import struct
import subprocess
import sys
import time

VOLNAME = "BrightonMaps10B329.N94OS"
SECTOR = 512
MIB = 1 << 20
START_LBA = 2048
HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def run(*cmd, check=True):
    r = subprocess.run(cmd, capture_output=True, text=True)
    if check and r.returncode:
        sys.exit("%s failed: %s%s" % (" ".join(cmd), r.stdout, r.stderr))
    return r


def plist(*cmd):
    return plistlib.loads(subprocess.run(cmd, capture_output=True, check=True).stdout)


def find_card():
    """The one external physical disk with one MBR partition holding the iOS volume."""
    found = []
    for d in plist("diskutil", "list", "-plist", "external", "physical").get("AllDisksAndPartitions", []):
        parts = d.get("Partitions", [])
        if d.get("Content") == "FDisk_partition_scheme" and len(parts) == 1 \
                and parts[0].get("VolumeName") == VOLNAME:
            found.append(d["DeviceIdentifier"])
    if len(found) != 1:
        sys.exit("expected exactly one card with the %s partition, found %s" % (VOLNAME, found or "none"))
    disk = found[0]
    info = plist("diskutil", "info", "-plist", disk)
    if info.get("Internal") or info.get("VirtualOrPhysical") not in ("Physical", None):
        sys.exit("%s is not an external physical disk" % disk)
    size = info["TotalSize"]
    if not (1 << 30) <= size <= (512 << 30):
        sys.exit("%s: unexpected size %d" % (disk, size))
    return disk, size, info


def read_at(fd, off, n):
    os.lseek(fd, off, os.SEEK_SET)
    b = bytearray()
    while len(b) < n:
        c = os.read(fd, min(n - len(b), 4 * MIB))
        if not c:
            break
        b += c
    return bytes(b)


def write_at(fd, off, data):
    os.lseek(fd, off, os.SEEK_SET)
    v = memoryview(data)
    while len(v):
        v = v[os.write(fd, v[:4 * MIB]):]


def copy_range(src_fd, src_off, dst_fd, dst_off, n):
    done = 0
    while done < n:
        k = min(4 * MIB, n - done)
        write_at(dst_fd, dst_off + done, read_at(src_fd, src_off + done, k))
        done += k


def hfs_ranges(path, vol_size):
    """Byte ranges of the image to write: its data and its special files' extents."""
    ranges = []
    fd = os.open(path, os.O_RDONLY)
    try:
        off = 0
        while off < vol_size:
            try:
                d = os.lseek(fd, off, os.SEEK_DATA)
            except OSError:
                break
            h = os.lseek(fd, d, os.SEEK_HOLE)
            ranges.append((d, h))
            off = h
        vh = read_at(fd, 1024, 512)
    finally:
        os.close(fd)
    if vh[:2] not in (b"H+", b"HX"):
        sys.exit("%s: no HFS+ volume header" % path)
    bsize = struct.unpack_from(">I", vh, 0x28)[0]
    for fork in (0x70, 0xC0, 0x110, 0x160, 0x1B0):   # allocation, extents, catalog, attributes, startup
        for i in range(8):
            start, count = struct.unpack_from(">II", vh, fork + 16 + 8 * i)
            if count:
                ranges.append((start * bsize, (start + count) * bsize))
    ranges.append((0, MIB))                               # boot blocks + volume header
    ranges.append((vol_size - MIB, vol_size))             # alternate volume header
    # to whole MiBs, merged
    ranges = sorted((max(0, a // MIB * MIB), min(vol_size, -(-b // MIB) * MIB)) for a, b in ranges)
    merged = []
    for a, b in ranges:
        if merged and a <= merged[-1][1]:
            merged[-1] = (merged[-1][0], max(merged[-1][1], b))
        else:
            merged.append((a, b))
    return merged


def fsck_image(path):
    out = run("hdiutil", "attach", "-nomount", "-imagekey", "diskimage-class=CRawDiskImage", path).stdout
    dev = out.split()[0]
    try:
        r = run("/sbin/fsck_hfs", "-n", "-f", dev, check=False)
    finally:
        run("hdiutil", "detach", "-quiet", dev, check=False)
    if "appears to be OK" not in r.stdout:
        sys.exit("fsck of the grown image failed:\n" + r.stdout + r.stderr)


def main():
    if os.geteuid() != 0:
        sys.exit("run with sudo: sudo python3 tools/sd_grow.py")
    disk, card_size, info = find_card()
    raw = "/dev/r" + disk
    print("card: /dev/%s, %s, %.1f GB" % (disk, info.get("MediaName", "?"), card_size / 1e9))

    run("diskutil", "unmountDisk", disk)
    fd = os.open(raw, os.O_RDONLY)
    try:
        mbr = read_at(fd, 0, MIB)
        if mbr[510:512] != b"\x55\xaa":
            sys.exit("no MBR signature")
        status, ptype, start, count = struct.unpack_from("<B3xB3xII", mbr, 446)
        if ptype != 0xAF or start != START_LBA or any(mbr[462:510]):
            sys.exit("partition table is not the one mksdroot.py makes (type %02x, start %d)" % (ptype, start))
        vol_size = (card_size - START_LBA * SECTOR) // MIB * MIB
        old_size = count * SECTOR
        print("partition: %d MB now, %d MB after" % (old_size >> 20, vol_size >> 20))
        if vol_size <= old_size:
            sys.exit("the partition already fills the card")

        bk = os.path.join(HERE, "out", "card-backup", time.strftime("%Y%m%d-%H%M%S"))
        os.makedirs(bk)
        with open(os.path.join(bk, "mbr.bin"), "wb") as f:
            f.write(mbr)
        root = os.path.join(bk, "root.hfs")
        with open(root, "wb") as f:
            fo = f.fileno()
            done = 0
            while done < old_size:
                k = min(4 * MIB, old_size - done)
                write_at(fo, done, read_at(fd, START_LBA * SECTOR + done, k))
                done += k
        print("backed up to %s" % bk)
    finally:
        os.close(fd)

    grown = os.path.join(bk, "grown.hfs")
    shutil.copyfile(root, grown)
    run("hdiutil", "resize", "-size", "%dm" % (vol_size // MIB), "-imagekey", "diskimage-class=CRawDiskImage",
        grown)
    if os.path.getsize(grown) != vol_size:
        sys.exit("hdiutil resize made %d bytes, wanted %d" % (os.path.getsize(grown), vol_size))
    fsck_image(grown)
    ranges = hfs_ranges(grown, vol_size)
    total = sum(b - a for a, b in ranges)
    print("grown image checks OK; writing %d MB in %d ranges" % (total >> 20, len(ranges)))

    if "--yes" not in sys.argv[1:] and input("write it to /dev/%s? type yes: " % disk).strip() != "yes":
        sys.exit("not written (backup kept in %s)" % bk)

    base = START_LBA * SECTOR
    src = os.open(grown, os.O_RDONLY)
    dst = os.open(raw, os.O_RDWR)
    try:
        for a, b in ranges:
            copy_range(src, a, dst, base + a, b - a)
        os.fsync(dst)
        for a, b in ranges:
            for o in range(a, b, 4 * MIB):
                k = min(4 * MIB, b - o)
                if hashlib.sha1(read_at(src, o, k)).digest() != hashlib.sha1(read_at(dst, base + o, k)).digest():
                    sys.exit("read-back mismatch at %d; MBR not changed. Restore the card from %s "
                             "(see the top of tools/sd_grow.py)" % (o, bk))
        new = bytearray(mbr[:SECTOR])
        struct.pack_into("<I", new, 446 + 12, vol_size // SECTOR)
        write_at(dst, 0, bytes(new))
        os.fsync(dst)
    finally:
        os.close(src)
        os.close(dst)
    os.remove(grown)
    uid, gid = os.environ.get("SUDO_UID"), os.environ.get("SUDO_GID", "20")
    if uid:
        for dp, dn, fn in os.walk(os.path.dirname(bk)):
            for n in [dp] + [os.path.join(dp, x) for x in fn]:
                os.chown(n, int(uid), int(gid))
    print("written and verified; new MBR: partition of %d MB" % (vol_size >> 20))

    # Have macOS read the new partition table, then check the volume on the card.
    run("diskutil", "eject", disk, check=False)
    print("card ejected: take it out and put it back in, then run  sudo tools/sd_update.sh")
    print("(it reports the card's free space; old contents backed up in %s)" % bk)


if __name__ == "__main__":
    main()

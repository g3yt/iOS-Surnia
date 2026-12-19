#!/usr/bin/env python3
"""Make a microSD card image whose one partition is the iOS root filesystem.

    mksdroot.py ROOT.hfs -o OUT.img

The image is an MBR with one primary partition of type 0xAF at 1 MiB,
holding ROOT.hfs byte for byte. On the phone the MSMSDHC driver
(kext/msmfb/sdblk.c) publishes the card, IOFDiskPartitionScheme maps type
0xAF to Content "Apple_HFS" (its "Content Table" personality property), and
with no rd= boot-arg IOFindBSDRoot roots from the first Apple_HFS media it
sees (docs/MILESTONE-2.md, run 30). The eMMC's partitions are GPT with
Android type GUIDs, so the card's is the only one.

Write the image to the card from the Mac (check the disk number first:
this overwrites the whole disk):

    diskutil list                       # find the card, e.g. /dev/disk5
    diskutil unmountDisk /dev/diskN
    sudo dd if=OUT.img of=/dev/rdiskN bs=4m

The partition is only as large as ROOT.hfs; afterwards grow it to fill the
card, keeping its contents: sudo python3 tools/sd_grow.py
"""
import argparse
import os
import struct
import sys

SECTOR = 512
START_LBA = 2048                      # 1 MiB: erase-block aligned
TYPE_APPLE_HFS = 0xAF


def mbr(start_lba, sectors):
    if start_lba + sectors > 0xFFFFFFFF:
        raise SystemExit("partition does not fit an MBR")
    # status, CHS first (unused: LBA only), type, CHS last, LBA first, count
    entry = struct.pack("<B3sB3sII", 0x00, b"\xfe\xff\xff", TYPE_APPLE_HFS, b"\xfe\xff\xff",
                        start_lba, sectors)
    return bytes(446) + entry + bytes(16 * 3) + b"\x55\xaa"


def check_hfs(path):
    with open(path, "rb") as f:
        f.seek(1024)
        hdr = f.read(2)
    if hdr not in (b"H+", b"HX"):
        raise SystemExit("%s: no HFS+ volume header at offset 1024" % path)


def build(src, out):
    check_hfs(src)
    size = os.path.getsize(src)
    sectors = (size + SECTOR - 1) // SECTOR
    with open(src, "rb") as fi, open(out, "wb") as fo:
        fo.write(mbr(START_LBA, sectors))
        fo.write(bytes(START_LBA * SECTOR - SECTOR))
        while True:
            chunk = fi.read(1 << 22)
            if not chunk:
                break
            fo.write(chunk)
        pad = sectors * SECTOR - size
        if pad:
            fo.write(bytes(pad))
    return sectors


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("hfs")
    ap.add_argument("-o", "--out", required=True)
    a = ap.parse_args(argv)
    sectors = build(a.hfs, a.out)
    print("%s: MBR, partition 1 type 0xAF at LBA %d, %d sectors (%d MiB)"
          % (a.out, START_LBA, sectors, sectors * SECTOR >> 20))


if __name__ == "__main__":
    sys.exit(main())

#!/usr/bin/env python3
"""Android boot image (header v0 + Qualcomm dt.img) tool for surnia.

    surnia_bootimg.py info  boot.img [--extract DIR]
    surnia_bootimg.py pack  --stock stock-boot.img --kernel out/shim.bin \\
                            --ramdisk out/payload.bin -o out/surnia-shim-boot.img

`pack` keeps everything LK uses to pick a device tree from the phone's own
stock boot image: the load addresses, the page size, the command line and
the device trees themselves, either the Qualcomm "QCDT" table (dt_size in
the header) or DTBs appended to the zImage. Only the kernel (the shim) and
the ramdisk (the payload) are replaced. LK then hands the shim the same
board-matched device tree it would give Linux.

The result is for `fastboot boot` only. Never flash it.
"""
import argparse
import hashlib
import os
import re
import struct
import sys
import zlib

BOOT_MAGIC = b"ANDROID!"
HDR_FMT = "<8s10I16s512s32s1024s"     # v0 header; field 9 is Qualcomm's dt_size
HDR_SIZE = struct.calcsize(HDR_FMT)
FDT_MAGIC = b"\xd0\x0d\xfe\xed"
ZIMAGE_MAGIC = 0x016F2818
SHIM_MARK = b"SRNSHIM1"
SHIM_RAM_SPAN = 0x100000        # shim image + bss + stacks, with margin (see shim/shim.ld)
MSM8916_TAGS_ADDR = 0x81E00000  # CAF LK msm8916 ABOOT_FORCE_TAGS_ADDR
# Where LK really puts the ramdisk (the payload): 0x82000000 whatever the
# header says (CAF LK ABOOT_FORCE_RAMDISK_ADDR; hardware run 35 reported
# initrd 82000000-836f9000 for a header saying 0x8c400000). cont_splash_mem
# starts at 0x83000000 and the splash screen overwrites what lies there, so
# the payload must end below it (run 35: the RAM disk at the tail failed its CRC).
MSM8916_RAMDISK_ADDR = 0x82000000
PAYLOAD_END = 0x83000000
# A bigger payload goes in the kernel slot at this offset from the shim
# (PAYLOAD_KSLOT_OFFSET in shim/include/payload.h), with an empty container
# (no entries) in the ramdisk slot telling the shim to look there.
PAYLOAD_KSLOT_OFFSET = 0x100000
# The root filesystem container is appended after everything LK reads, this
# aligned; `fastboot boot` downloads the whole file into LK's scratch buffer
# (0x90000000, 256 MiB) where the shim reads it (shim/include/payload.h).
ROOTFS_ALIGN = 0x1000
BOOT_ID_OFF = 8 + 10 * 4 + 16 + 512     # the v0 header's id[32]
FASTBOOT_BUF_SIZE = 0x10000000
# Download-buffer offsets LK writes after the download: on `fastboot boot` of an
# unlocked phone aboot draws the unlocked/warning logo, reading its entry from
# the 4 MiB logo partition to scratch + 128 MiB (0x98000000; aboot 0x8f645780,
# called from the logo routine at 0x8f63774c). Run 43 lost 0x98000000+ there.
LK_HOLES = ((0x08000000, 0x08400000),)
ROOT_CRC_CHUNK = 1 << 20


def rootfs_container(base, rootfs, boot_id, holes=LK_HOLES):
    """The appended root container placed at download-buffer offset `base`.

    The LZMA stream is cut into "ramdisk", "ramdisk.1", ... so that no part of
    it lies in a hole; each hole is covered by a zero "lk-hole.N" entry. The shim
    joins the parts in name order and checks them against "root-crcs" (crc32
    of each MiB of the whole stream) before decoding.
    """
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    import mkpayload
    al = mkpayload.ALIGN
    crcs = b"".join(struct.pack("<I", zlib.crc32(rootfs[i:i + ROOT_CRC_CHUNK]) & 0xFFFFFFFF)
                    for i in range(0, len(rootfs), ROOT_CRC_CHUNK))
    def up(n):
        return (n + al - 1) // al * al

    def part(k, data):
        return ("ramdisk", data, mkpayload.F_LZMA) if k == 0 else (f"ramdisk.{k}", data, 0)

    def layout(n):
        """Cut around the first n holes the stream reaches; also say whether the rest still crosses one."""
        pos = base + up(mkpayload.HDR_SIZE + mkpayload.ENT_SIZE * (2 * n + 3))
        entries, left = [], rootfs
        for hs, he in sorted(holes):
            if len(entries) == 2 * n:
                break
            if pos + len(left) <= hs or pos >= he:
                continue
            cut = max(0, (hs - pos) // al * al)
            entries.append(part(len(entries) // 2, left[:cut]))
            left, pos = left[cut:], up(pos + cut)
            entries.append((f"lk-hole.{len(entries) // 2}", bytes(he - pos), 0))
            pos = he
        k = len(entries) // 2
        entries += [part(k, left), ("root-crcs", crcs, 0), ("boot-id", boot_id, 0)]
        tail = up(len(left)) + up(len(crcs)) + len(boot_id)
        crosses = any(pos < he and pos + tail > hs for hs, he in holes)
        return entries, k, crosses

    for n in range(len(holes) + 1):
        entries, k, crosses = layout(n)
        if k == n and not crosses:
            if len(entries[0][1]) < 16:
                break
            return mkpayload.build(entries)
    raise SystemExit("cannot lay the root container out around LK's buffers")


def read(path):
    with open(path, "rb") as f:
        return f.read()


def page_round(n, page):
    return (n + page - 1) // page * page


class BootImage:
    def __init__(self, blob):
        if blob[:8] != BOOT_MAGIC:
            raise ValueError("not an Android boot image (no ANDROID! magic)")
        f = struct.unpack_from(HDR_FMT, blob, 0)
        (_, self.kernel_size, self.kernel_addr, self.ramdisk_size, self.ramdisk_addr,
         self.second_size, self.second_addr, self.tags_addr, self.page_size,
         self.dt_size, self.os_version, name, cmdline, self.id, extra) = f
        if self.page_size not in (2048, 4096, 8192, 16384):
            raise ValueError(f"unexpected page size {self.page_size}")
        self.name = name.rstrip(b"\0")
        self.cmdline = cmdline.rstrip(b"\0")
        self.extra_cmdline = extra.rstrip(b"\0")
        p = self.page_size
        off = p
        self.kernel = blob[off:off + self.kernel_size]
        off += page_round(self.kernel_size, p)
        self.ramdisk = blob[off:off + self.ramdisk_size]
        off += page_round(self.ramdisk_size, p)
        self.second = blob[off:off + self.second_size]
        off += page_round(self.second_size, p)
        self.dt = blob[off:off + self.dt_size]
        if len(self.kernel) != self.kernel_size or len(self.dt) != self.dt_size:
            raise ValueError("boot image is truncated")

    @property
    def base_guess(self):
        return self.kernel_addr & 0xFFF00000


def appended_dtbs(kernel):
    """DTBs concatenated after a zImage, found the way LK does (end offset at 0x2c)."""
    if len(kernel) < 0x30 or struct.unpack_from("<I", kernel, 0x24)[0] != ZIMAGE_MAGIC:
        return 0, []
    start, end = struct.unpack_from("<II", kernel, 0x28)
    end -= start
    dtbs = []
    off = end
    while off + 8 <= len(kernel) and kernel[off:off + 4] == FDT_MAGIC:
        size = struct.unpack_from(">I", kernel, off + 4)[0]
        if size < 40 or off + size > len(kernel):
            break
        dtbs.append(kernel[off:off + size])
        off += size
    return end, dtbs


def qcdt_entries(dt):
    """Parses a Qualcomm dt.img table (versions 1-3)."""
    if dt[:4] != b"QCDT":
        return None
    version, count = struct.unpack_from("<II", dt, 4)
    words = {1: 5, 2: 6, 3: 10}.get(version)
    if words is None:
        raise ValueError(f"unknown QCDT version {version}")
    out = []
    for i in range(count):
        w = struct.unpack_from(f"<{words}I", dt, 12 + 4 * words * i)
        ent = {"platform_id": w[0], "variant_id": w[1], "offset": w[-2], "size": w[-1]}
        if version >= 2:
            ent["subtype"] = w[2]
            ent["soc_rev"] = w[3]
        else:
            ent["soc_rev"] = w[2]
        out.append(ent)
    return version, out


def image_id(kernel, ramdisk, second, dt):
    """SHA-1 id as Qualcomm's mkbootimg computes it (including the dt image)."""
    h = hashlib.sha1()
    for part in (kernel, ramdisk, second, dt):
        h.update(part)
        h.update(struct.pack("<I", len(part)))
    return h.digest() + b"\0" * 12


def build(img, kernel, ramdisk, kernel_addr, dt, cmdline, tags_addr, ramdisk_addr=None):
    p = img.page_size
    hdr = struct.pack(HDR_FMT, BOOT_MAGIC, len(kernel), kernel_addr, len(ramdisk),
                      img.ramdisk_addr if ramdisk_addr is None else ramdisk_addr, 0, img.second_addr,
                      tags_addr, p, len(dt),
                      img.os_version, img.name[:16], cmdline[:511], image_id(kernel, ramdisk, b"", dt),
                      img.extra_cmdline[:1023])
    out = bytearray(hdr)
    out += b"\0" * (page_round(len(out), p) - len(out))
    for part in (kernel, ramdisk, dt):
        out += part
        out += b"\0" * (page_round(len(part), p) - len(part))
    return bytes(out)


def rootfs_offset(img):
    """Where an appended root container starts: past header, kernel, ramdisk, second and dt."""
    p = img.page_size
    end = p
    for n in (img.kernel_size, img.ramdisk_size, img.second_size, img.dt_size):
        end += page_round(n, p)
    return (end + ROOTFS_ALIGN - 1) // ROOTFS_ALIGN * ROOTFS_ALIGN


def cmd_info(args):
    blob = read(args.image)
    img = BootImage(blob)
    print(f"page_size    {img.page_size}")
    print(f"kernel       {img.kernel_size:#x} bytes @ {img.kernel_addr:#010x}")
    print(f"ramdisk      {img.ramdisk_size:#x} bytes @ {img.ramdisk_addr:#010x}")
    print(f"second       {img.second_size:#x} bytes @ {img.second_addr:#010x}")
    print(f"tags         {img.tags_addr:#010x}")
    print(f"dt_size      {img.dt_size:#x}")
    print(f"name         {img.name.decode(errors='replace')}")
    print(f"cmdline      {img.cmdline.decode(errors='replace')}")
    if img.kernel[0x34:0x3c] == SHIM_MARK:
        print("kernel       surnia shim")
    q = qcdt_entries(img.dt) if img.dt_size else None
    if q:
        ver, ents = q
        print(f"QCDT v{ver}: {len(ents)} device trees")
        for e in ents:
            extra = f" subtype {e['subtype']:#x}" if "subtype" in e else ""
            print(f"  platform {e['platform_id']:#x} variant {e['variant_id']:#x}{extra} "
                  f"soc_rev {e['soc_rev']:#x}  {e['size']:#x} bytes @ {e['offset']:#x}")
    end, dtbs = appended_dtbs(img.kernel)
    if dtbs:
        print(f"zImage ends at {end:#x}; {len(dtbs)} appended DTB(s)")
    if not q and not dtbs:
        print("no device tree found: LK will refuse to boot a kernel built from this image")
    if img.ramdisk[:8] == b"SRNPAYL1":
        sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
        import mkpayload
        blob = img.ramdisk
        entries = mkpayload.parse(blob)
        kslot = img.kernel[PAYLOAD_KSLOT_OFFSET:]
        if not entries and kslot[:8] == b"SRNPAYL1":
            print(f"payload in the kernel slot at {img.kernel_addr + PAYLOAD_KSLOT_OFFSET:#x}")
            entries = mkpayload.parse(kslot)
        for name, data, flags, ok in entries:
            lz = " lzss" if flags & mkpayload.F_LZSS else ""
            print(f"payload      {name:<16} {len(data):7d} bytes crc {'ok' if ok else 'BAD'}{lz}")
    tail = rootfs_offset(img)
    whole = read(args.image)
    if whole[tail:tail + 8] == b"SRNPAYL1":
        sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
        import mkpayload
        print(f"root container appended at +{tail:#x} (download buffer {0x90000000 + tail:#x})")
        for name, data, flags, ok in mkpayload.parse(whole[tail:]):
            lz = " lzma" if flags & mkpayload.F_LZMA else ""
            print(f"rootfs       {name:<16} {len(data):9d} bytes crc {'ok' if ok else 'BAD'}{lz}")
    if args.extract:
        os.makedirs(args.extract, exist_ok=True)
        for name, part in (("kernel", img.kernel), ("ramdisk", img.ramdisk),
                           ("second", img.second), ("dt.img", img.dt)):
            if part:
                with open(os.path.join(args.extract, name), "wb") as f:
                    f.write(part)
        for i, d in enumerate(dtbs):
            with open(os.path.join(args.extract, f"appended-{i}.dtb"), "wb") as f:
                f.write(d)
        print(f"extracted to {args.extract}")
    return 0


def cmd_pack(args):
    stock = BootImage(read(args.stock))
    kernel = bytearray(read(args.kernel))
    ramdisk = read(args.ramdisk)

    if kernel[0x34:0x3c] != SHIM_MARK:
        raise SystemExit("--kernel is not a surnia shim image (no SRNSHIM1 marker at 0x34)")
    shim_size = struct.unpack_from("<I", kernel, 0x2C)[0]
    if shim_size != len(kernel):
        raise SystemExit(f"shim header says {shim_size:#x} bytes but the file has {len(kernel):#x}")

    kernel_addr = int(args.kernel_addr, 0)
    if kernel_addr != stock.kernel_addr:
        print(f"warning: stock kernel_addr is {stock.kernel_addr:#x}, using {kernel_addr:#x}",
              file=sys.stderr)

    dt = b""
    if stock.dt_size:
        if not qcdt_entries(stock.dt):
            raise SystemExit("stock dt image is not a QCDT table")
        dt = stock.dt
        how = f"QCDT table ({len(qcdt_entries(dt)[1])} trees) from the stock image"
    else:
        _, dtbs = appended_dtbs(stock.kernel)
        if not dtbs:
            raise SystemExit("stock image has neither a QCDT table nor appended DTBs; "
                             "LK would not find a device tree")
        for d in dtbs:
            kernel += d
        how = f"{len(dtbs)} appended DTB(s) from the stock zImage"

    rd_addr = MSM8916_RAMDISK_ADDR
    where = f"payload @ {rd_addr:#x}"
    if rd_addr + len(ramdisk) > PAYLOAD_END:
        if len(kernel) > PAYLOAD_KSLOT_OFFSET or not stock.dt_size:
            raise SystemExit(f"payload of {len(ramdisk):#x} bytes would reach cont_splash_mem at {PAYLOAD_END:#x} "
                             f"and the kernel slot cannot take it (shim {len(kernel):#x} bytes, "
                             f"{'QCDT' if stock.dt_size else 'appended DTBs'})")
        sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
        import mkpayload
        kernel += bytes(PAYLOAD_KSLOT_OFFSET - len(kernel)) + ramdisk
        where = f"payload @ {kernel_addr + PAYLOAD_KSLOT_OFFSET:#x} in the kernel slot"
        print(f"note: payload of {len(ramdisk):#x} bytes would reach cont_splash_mem at {PAYLOAD_END:#x}; "
              f"{where}", file=sys.stderr)
        ramdisk = mkpayload.build([])
    end = kernel_addr + len(kernel)
    if end > rd_addr and kernel_addr < rd_addr + len(ramdisk):
        raise SystemExit("kernel would overlap the ramdisk load address")

    # The device tree LK passes must not land on the shim or its bss/stacks.
    # Stock surnia images say tags_addr = 0x80000100 (mkbootimg's default),
    # which only works because CAF LK for msm8916 forces 0x81E00000
    # (ABOOT_FORCE_TAGS_ADDR). Write that address explicitly so the shim
    # does not depend on Motorola's LK keeping the override.
    dtb_max = max((e["size"] for e in qcdt_entries(dt)[1]), default=0) if dt else 0x100000
    shim_span = (kernel_addr, kernel_addr + SHIM_RAM_SPAN)
    tags_addr = stock.tags_addr
    if tags_addr < shim_span[1] and tags_addr + dtb_max > shim_span[0]:
        print(f"note: stock tags_addr {tags_addr:#x} would put the device tree over the shim; "
              f"using {MSM8916_TAGS_ADDR:#x}", file=sys.stderr)
        tags_addr = MSM8916_TAGS_ADDR

    # LK copies the ramdisk (the payload, which can carry the 14 MB iOS
    # kernel) to ramdisk_addr and the device tree to tags_addr afterwards:
    # an overlap would silently corrupt the payload.
    if end > tags_addr and kernel_addr < tags_addr + dtb_max:
        raise SystemExit(f"kernel slot {kernel_addr:#x}-{end:#x} would overlap the device tree LK "
                         f"places at {tags_addr:#x}")
    rd_end = rd_addr + len(ramdisk)
    if rd_addr < tags_addr + dtb_max and tags_addr < rd_end:
        raise SystemExit(f"payload {rd_addr:#x}-{rd_end:#x} would overlap the device tree LK "
                         f"places at {tags_addr:#x} (+{dtb_max:#x})")

    cmdline = stock.cmdline if args.cmdline is None else args.cmdline.encode()
    out = build(stock, bytes(kernel), ramdisk, kernel_addr, dt, cmdline, tags_addr, rd_addr)
    if args.rootfs:
        sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
        import mkpayload
        rootfs = read(args.rootfs)
        if rootfs[:8] != mkpayload.LZMA_MAGIC:
            raise SystemExit("--rootfs is not an LZMA entry (tools/host/lzmapack output)")
        # The header's id field (SHA-1 over kernel, ramdisk, second and dt): the shim
        # only takes a container carrying the id of the image it was booted from.
        boot_id = out[BOOT_ID_OFF:BOOT_ID_OFF + 32]
        pad = (len(out) + ROOTFS_ALIGN - 1) // ROOTFS_ALIGN * ROOTFS_ALIGN - len(out)
        cont = rootfs_container(len(out) + pad, rootfs, boot_id)
        out = out + bytes(pad) + cont
        if len(out) > FASTBOOT_BUF_SIZE:
            raise SystemExit(f"image is {len(out):#x} bytes; fastboot's download buffer holds "
                             f"{FASTBOOT_BUF_SIZE:#x}")
        where += f", root filesystem appended ({len(cont):#x} bytes)"
    if args.modem:
        sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
        import mkpayload
        if args.rootfs:
            raise SystemExit("--rootfs and --modem share the appended container: one of them")
        names = sorted(n for n in os.listdir(args.modem) if re.fullmatch(r"mba\.mbn|modem\.(mdt|b\d\d)", n))
        if "mba.mbn" not in names or "modem.mdt" not in names:
            raise SystemExit(f"{args.modem}: no mba.mbn and modem.mdt (tools/modemfw.py)")
        boot_id = out[BOOT_ID_OFF:BOOT_ID_OFF + 32]
        pad = -len(out) % ROOTFS_ALIGN
        cont = mkpayload.build([(n, read(os.path.join(args.modem, n)), 0) for n in names] + [("boot-id", boot_id, 0)])
        out = out + bytes(pad) + cont
        if len(out) > LK_HOLES[0][0]:
            raise SystemExit(f"image is {len(out):#x} bytes; LK writes at {LK_HOLES[0][0]:#x}")
        where += f", modem firmware appended ({len(cont):#x} bytes)"
    with open(args.output, "wb") as f:
        f.write(out)
    print(f"{args.output}: {len(out)} bytes; shim @ {kernel_addr:#x}, {where}, "
          f"device trees: {how}")
    print("boot it with:  fastboot boot " + args.output + "   (never `fastboot flash`)")
    return 0


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    i = sub.add_parser("info")
    i.add_argument("image")
    i.add_argument("--extract")
    p = sub.add_parser("pack")
    p.add_argument("--stock", required=True)
    p.add_argument("--kernel", required=True)
    p.add_argument("--ramdisk", required=True)
    p.add_argument("--kernel-addr", default="0x80008000")
    p.add_argument("--cmdline", help="replace the stock command line")
    p.add_argument("--modem", help="folder with the modem's firmware to append (tools/modemfw.py)")
    p.add_argument("--rootfs", help="LZMA root filesystem entry to append (read from fastboot's buffer)")
    p.add_argument("-o", "--output", required=True)
    args = ap.parse_args(argv)
    return cmd_info(args) if args.cmd == "info" else cmd_pack(args)


if __name__ == "__main__":
    sys.exit(main())

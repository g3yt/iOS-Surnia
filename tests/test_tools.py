#!/usr/bin/env python3
"""Tests for the tools in tools/ (no device needed)."""
import contextlib
import io
import os
import struct
import sys
import tempfile
import unittest
import zlib
from contextlib import redirect_stdout, redirect_stderr

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "tools"))
sys.path.insert(0, HERE)
import mkpayload  # noqa: E402
import surnia_bootimg as sb  # noqa: E402
import kpatch  # noqa: E402
import img3  # noqa: E402
import adt  # noqa: E402
import kimports  # noqa: E402
import kextinject  # noqa: E402
import mkkext  # noqa: E402
import mksdroot  # noqa: E402
from make_fixtures import downstream, mainline  # noqa: E402

PAGE = 2048


def fake_shim(size=0x1000):
    k = bytearray(size)
    for i in range(8):
        struct.pack_into("<I", k, 4 * i, 0xE1A00000)
    struct.pack_into("<IIII", k, 0x24, 0x016F2818, 0, size, 0x04030201)
    k[0x34:0x3C] = b"SRNSHIM1"
    return bytes(k)


def fake_zimage(size, dtbs):
    k = bytearray(size)
    struct.pack_into("<III", k, 0x24, 0x016F2818, 0, size)
    return bytes(k) + b"".join(dtbs)


def qcdt(dtbs, version=3):
    words = {1: 5, 2: 6, 3: 10}[version]
    hdr_len = 12 + 4 * words * len(dtbs) + 4
    off = (hdr_len + PAGE - 1) // PAGE * PAGE
    table = struct.pack("<4sII", b"QCDT", version, len(dtbs))
    body = b""
    for i, d in enumerate(dtbs):
        size = (len(d) + PAGE - 1) // PAGE * PAGE
        if version == 3:
            ent = (206, 0x8 + i, 0, 0x10000, 0, 0, 0, 0, off, size)
        elif version == 2:
            ent = (206, 0x8 + i, 0, 0x10000, off, size)
        else:
            ent = (206, 0x8 + i, 0x10000, off, size)
        table += struct.pack(f"<{words}I", *ent)
        body += d + b"\0" * (size - len(d))
        off += size
    table += b"\0" * 4
    table += b"\0" * ((hdr_len + PAGE - 1) // PAGE * PAGE - len(table))
    return table + body


def _stock(kernel, ramdisk, dt=b"", cmdline=b"console=ttyHSL0 androidboot.hardware=qcom"):
    hdr = struct.pack(sb.HDR_FMT, b"ANDROID!", len(kernel), 0x80008000, len(ramdisk), 0x81000000,
                      0, 0x80F00000, 0x81E00000, PAGE, len(dt), 0, b"", cmdline, b"\0" * 32, b"")
    out = bytearray(hdr)
    out += b"\0" * (-len(out) % PAGE)
    for part in (kernel, ramdisk, dt):
        out += part + b"\0" * (-len(part) % PAGE)
    return bytes(out)


class PayloadTests(unittest.TestCase):
    def test_roundtrip(self):
        blob = mkpayload.build([("config", b"deadline=5\n", 0), ("kernelcache", b"\xfe\xed" * 1000, 3)])
        self.assertEqual(blob[:8], b"SRNPAYL1")
        self.assertEqual(struct.unpack_from("<I", blob, 16)[0], len(blob))
        ents = mkpayload.parse(blob)
        self.assertEqual([e[0] for e in ents], ["config", "kernelcache"])
        self.assertEqual(ents[1][1], b"\xfe\xed" * 1000)
        self.assertEqual(ents[1][2], 3)
        self.assertTrue(all(e[3] for e in ents))
        # Every entry starts 64-byte aligned (the XNU stage maps entries in place).
        for i in range(2):
            off = struct.unpack_from("<I", blob, 32 + 48 * i + 32)[0]
            self.assertEqual(off % 64, 0)

    def test_rejects(self):
        with self.assertRaises(ValueError):
            mkpayload.build([("a" * 33, b"", 0)])
        with self.assertRaises(ValueError):
            mkpayload.build([("x", b"", 0), ("x", b"", 0)])
        blob = bytearray(mkpayload.build([("x", b"abc", 0)]))
        blob[40] ^= 1
        with self.assertRaises(ValueError):
            mkpayload.parse(bytes(blob))

    def test_entry_crc_matches_zlib(self):
        blob = mkpayload.build([("x", b"hello", 0)])
        self.assertEqual(struct.unpack_from("<I", blob, 32 + 40)[0], zlib.crc32(b"hello"))


class BootImageTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.d = self.tmp.name
        self.shim = os.path.join(self.d, "shim.bin")
        self.payload = os.path.join(self.d, "payload.bin")
        with open(self.shim, "wb") as f:
            f.write(fake_shim())
        with open(self.payload, "wb") as f:
            f.write(mkpayload.build([("config", b"deadline=1\n", 0)]))

    def tearDown(self):
        self.tmp.cleanup()

    def pack(self, stock_blob, *extra):
        stock = os.path.join(self.d, "stock.img")
        out = os.path.join(self.d, "out.img")
        with open(stock, "wb") as f:
            f.write(stock_blob)
        with redirect_stdout(io.StringIO()), redirect_stderr(io.StringIO()):
            rc = sb.main(["pack", "--stock", stock, "--kernel", self.shim, "--ramdisk", self.payload,
                          "-o", out, *extra])
        self.assertEqual(rc, 0)
        return sb.BootImage(sb.read(out))

    def test_qcdt_is_kept(self):
        dt = qcdt([downstream(), mainline()])
        img = self.pack(_stock(fake_zimage(0x3000, []), b"\x1f\x8b" * 100, dt))
        self.assertEqual(img.dt, dt)
        self.assertEqual(img.kernel, fake_shim())
        self.assertEqual(img.ramdisk[:8], b"SRNPAYL1")
        self.assertEqual(img.kernel_addr, 0x80008000)
        self.assertEqual(img.ramdisk_addr, 0x82000000)   # what LK really uses
        self.assertEqual(img.tags_addr, 0x81E00000)
        self.assertEqual(img.page_size, PAGE)
        self.assertEqual(img.cmdline, b"console=ttyHSL0 androidboot.hardware=qcom")
        self.assertEqual(img.id, sb.image_id(img.kernel, img.ramdisk, b"", img.dt))
        ver, ents = sb.qcdt_entries(img.dt)
        self.assertEqual((ver, len(ents)), (3, 2))
        self.assertEqual(ents[1]["variant_id"], 9)

    def test_tags_moved_off_the_shim(self):
        # surnia's trees are ~0x2b800 bytes: at 0x80000100 they would cover 0x80008000.
        big = qcdt([downstream() + b"\0" * 0x2B000])
        blob = bytearray(_stock(fake_zimage(0x3000, []), b"rd", big))
        struct.pack_into("<I", blob, 8 + 4 * 6, 0x80000100)  # tags_addr, as on stock surnia
        self.assertEqual(self.pack(bytes(blob)).tags_addr, 0x81E00000)
        # A tree small enough to end below the shim is left where the stock image says.
        small = bytearray(_stock(fake_zimage(0x3000, []), b"rd", qcdt([downstream()])))
        struct.pack_into("<I", small, 8 + 4 * 6, 0x80000100)
        self.assertEqual(self.pack(bytes(small)).tags_addr, 0x80000100)

    def test_big_payload_goes_in_the_kernel_slot(self):
        # LK loads the ramdisk at 0x82000000 whatever the header says, and the
        # splash screen owns 0x83000000 up: 16 MiB fit there; one byte more and
        # the payload rides in the kernel slot at shim + 1 MiB instead.
        dt = qcdt([downstream()])
        stock = os.path.join(self.d, "stock.img")
        with open(stock, "wb") as f:
            f.write(_stock(fake_zimage(0x3000, []), b"rd", dt))
        big = os.path.join(self.d, "big.bin")
        out = os.path.join(self.d, "o.img")
        fits = mkpayload.build([("blob", b"\x5a" * (sb.PAYLOAD_END - sb.MSM8916_RAMDISK_ADDR - 0x100), 0)])
        with open(big, "wb") as f:
            f.write(fits)
        with redirect_stdout(io.StringIO()), redirect_stderr(io.StringIO()):
            self.assertEqual(sb.main(["pack", "--stock", stock, "--kernel", self.shim, "--ramdisk", big,
                                      "-o", out]), 0)
        img = sb.BootImage(sb.read(out))
        self.assertEqual(img.ramdisk_addr, sb.MSM8916_RAMDISK_ADDR)
        self.assertEqual(img.ramdisk, fits)

        too_big = mkpayload.build([("blob", b"\x5a" * (sb.PAYLOAD_END - sb.MSM8916_RAMDISK_ADDR), 0)])
        with open(big, "wb") as f:
            f.write(too_big)
        with redirect_stdout(io.StringIO()), redirect_stderr(io.StringIO()):
            self.assertEqual(sb.main(["pack", "--stock", stock, "--kernel", self.shim, "--ramdisk", big,
                                      "-o", out]), 0)
        img = sb.BootImage(sb.read(out))
        self.assertEqual(mkpayload.parse(img.ramdisk), [])              # empty: look in the kernel slot
        self.assertEqual(img.kernel[sb.PAYLOAD_KSLOT_OFFSET:], too_big)
        self.assertEqual(img.kernel[:len(sb.read(self.shim))], sb.read(self.shim))
        self.assertLessEqual(img.kernel_addr + len(img.kernel), img.tags_addr)

    def test_rootfs_is_appended_after_everything_lk_reads(self):
        # The root container goes past header/kernel/ramdisk/second/dt, 4 KiB
        # aligned, with the header's id so the shim can tell it is this image's.
        dt = qcdt([downstream()])
        stock = os.path.join(self.d, "stock.img")
        with open(stock, "wb") as f:
            f.write(_stock(fake_zimage(0x3000, []), b"rd", dt))
        rd = os.path.join(self.d, "rd.bin")
        with open(rd, "wb") as f:
            f.write(mkpayload.build([("config", b"xnu=1\n", 0)]))
        root = os.path.join(self.d, "root.pk")
        body = mkpayload.LZMA_MAGIC + struct.pack("<II", 1234, 0) + b"\x5d" + b"\0" * 300
        with open(root, "wb") as f:
            f.write(body)
        out = os.path.join(self.d, "o.img")
        with redirect_stdout(io.StringIO()), redirect_stderr(io.StringIO()):
            self.assertEqual(sb.main(["pack", "--stock", stock, "--kernel", self.shim, "--ramdisk", rd,
                                      "--rootfs", root, "-o", out]), 0)
        blob = sb.read(out)
        img = sb.BootImage(blob)
        off = sb.rootfs_offset(img)
        self.assertEqual(off % 0x1000, 0)
        p = img.page_size
        self.assertGreaterEqual(off, p + sum(sb.page_round(n, p) for n in
                                             (img.kernel_size, img.ramdisk_size, img.second_size, img.dt_size)))
        ents = {n: (d, fl) for n, d, fl, ok in mkpayload.parse(blob[off:])}
        self.assertEqual(ents["ramdisk"], (body, mkpayload.F_LZMA))
        self.assertEqual(ents["boot-id"][0], blob[sb.BOOT_ID_OFF:sb.BOOT_ID_OFF + 32])
        self.assertEqual(ents["boot-id"][0], sb.image_id(img.kernel, img.ramdisk, b"", img.dt))
        with redirect_stdout(io.StringIO()) as o:
            sb.main(["info", out])
        self.assertIn("lzma", o.getvalue())
        # Not an LZMA entry: refused.
        with open(root, "wb") as f:
            f.write(b"plain")
        with redirect_stdout(io.StringIO()), redirect_stderr(io.StringIO()):
            with self.assertRaises(SystemExit):
                sb.main(["pack", "--stock", stock, "--kernel", self.shim, "--ramdisk", rd, "--rootfs", root,
                         "-o", out])

    def test_rootfs_container_avoids_lk_holes(self):
        # LK reads a logo to download-buffer offset 0x8000000 after the
        # download (run 43); the stream is cut around such holes, and root-crcs
        # covers each MiB of the joined stream.
        import zlib
        rng = __import__("random").Random(43)
        root = mkpayload.LZMA_MAGIC + bytes(rng.getrandbits(8) for _ in range(0x2c0000))
        bid = b"i" * 32
        for base, holes, parts in ((0x1000, (), 1),
                                   (0x1000, ((0x100000, 0x140000),), 2),
                                   (0x1000, ((0x100000, 0x140000), (0x200000, 0x210000)), 3),
                                   (0x1000, ((0x400000, 0x500000),), 1)):
            c = sb.rootfs_container(base, root, bid, holes)
            count = struct.unpack_from("<I", c, 12)[0]
            table = [struct.unpack_from("<32sIIII", c, 32 + 48 * i) for i in range(count)]
            ents = {n.rstrip(b"\0").decode(): (off, size, fl) for n, off, size, crc, fl in table}
            names = ["ramdisk"] + [f"ramdisk.{k}" for k in range(1, parts)]
            self.assertEqual([n for n in ents if n.startswith("ramdisk")], names)
            self.assertNotIn(f"ramdisk.{parts}", ents)
            self.assertEqual(ents["ramdisk"][2], mkpayload.F_LZMA)
            joined = b"".join(c[ents[n][0]:ents[n][0] + ents[n][1]] for n in names)
            self.assertEqual(joined, root)
            for n, (off, size, _) in ents.items():
                if n.startswith("lk-hole"):
                    continue
                for hs, he in holes:
                    self.assertTrue(base + off + size <= hs or base + off >= he, (n, holes))
            off, size, _ = ents["root-crcs"]
            crcs = struct.unpack_from(f"<{size // 4}I", c, off)
            self.assertEqual(list(crcs), [zlib.crc32(root[i:i + 0x100000]) for i in range(0, len(root), 0x100000)])
            self.assertEqual(c[ents["boot-id"][0]:ents["boot-id"][0] + 32], bid)
        self.assertEqual(sb.LK_HOLES, ((0x08000000, 0x08400000),))

    def test_qcdt_versions_parse(self):
        for v in (1, 2, 3):
            ver, ents = sb.qcdt_entries(qcdt([downstream()], v))
            self.assertEqual((ver, ents[0]["platform_id"]), (v, 206))
            off, size = ents[0]["offset"], ents[0]["size"]
            self.assertEqual(qcdt([downstream()], v)[off:off + 4], b"\xd0\x0d\xfe\xed")
            self.assertGreaterEqual(size, len(downstream()))

    def test_appended_dtbs_move_behind_shim(self):
        dtbs = [downstream(), mainline()]
        img = self.pack(_stock(fake_zimage(0x5000, dtbs), b"rd"))
        self.assertEqual(img.dt_size, 0)
        end, found = sb.appended_dtbs(img.kernel)
        self.assertEqual(end, len(fake_shim()))  # where LK will look (offset at 0x2c)
        self.assertEqual(found, dtbs)

    def test_refuses_without_device_tree(self):
        stock = os.path.join(self.d, "stock.img")
        with open(stock, "wb") as f:
            f.write(_stock(fake_zimage(0x3000, []), b"rd"))
        with self.assertRaises(SystemExit), redirect_stdout(io.StringIO()):
            sb.main(["pack", "--stock", stock, "--kernel", self.shim, "--ramdisk", self.payload,
                     "-o", os.path.join(self.d, "o.img")])

    def test_refuses_non_shim_kernel(self):
        with open(self.shim, "wb") as f:
            f.write(fake_zimage(0x1000, []))
        stock = _stock(fake_zimage(0x3000, [downstream()]), b"rd")
        with self.assertRaises(SystemExit):
            self.pack(stock)

    def test_refuses_kernel_over_ramdisk(self):
        with open(self.shim, "wb") as f:
            f.write(fake_shim(0x1000))
        stock = _stock(fake_zimage(0x3000, [downstream()]), b"rd")
        with self.assertRaises(SystemExit):
            self.pack(stock, "--kernel-addr", "0x81FFF800")   # runs into LK's 0x82000000

    def test_info_runs(self):
        dt = qcdt([downstream()])
        p = os.path.join(self.d, "i.img")
        with open(p, "wb") as f:
            f.write(_stock(fake_shim(), mkpayload.build([("config", b"x=1\n", 0)]), dt))
        buf = io.StringIO()
        with redirect_stdout(buf):
            self.assertEqual(sb.main(["info", p, "--extract", os.path.join(self.d, "x")]), 0)
        text = buf.getvalue()
        self.assertIn("surnia shim", text)
        self.assertIn("QCDT v3: 1 device trees", text)
        self.assertIn("payload      config", text)
        self.assertTrue(os.path.exists(os.path.join(self.d, "x", "dt.img")))

    def test_rejects_garbage(self):
        with self.assertRaises(ValueError):
            sb.BootImage(b"NOTANDROID" + b"\0" * 4096)


class KernelToolTests(unittest.TestCase):
    @staticmethod
    def macho(text_words, vmaddr=0x80001000):
        """Minimal 32-bit Mach-O: header + one LC_SEGMENT (__TEXT) whose file data follows."""
        body = struct.pack(f"<{len(text_words)}I", *text_words)
        seg = struct.pack("<II16s8I", 1, 56, b"__TEXT", vmaddr, 0x1000, 28 + 56, len(body), 5, 5, 0, 0)
        hdr = struct.pack("<7I", 0xFEEDFACE, 12, 9, 2, 1, len(seg), 0)
        return hdr + seg + body

    def test_kpatch_applies_checked_words(self):
        k = self.macho([0xE1A00000, 0xEE1FBF10, 0xE1A00000])
        out = kpatch.apply(k, [(0x80001004, 0xEE1FBF10, 0xE320F000, "c15", 1)])
        self.assertEqual(struct.unpack_from("<3I", out, 84), (0xE1A00000, 0xE320F000, 0xE1A00000))

    def test_kpatch_refuses_mismatch_and_writes_nothing(self):
        k = self.macho([0xE1A00000, 0xE1A00000])
        patches = [(0x80001000, 0xE1A00000, 0xE320F000, "ok", 1),
                   (0x80001004, 0xEE1FBF10, 0xE320F000, "wrong build", 2)]
        with self.assertRaises(ValueError):
            kpatch.apply(k, patches)
        with self.assertRaises(ValueError):
            kpatch.apply(k, [(0x90000000, 0, 0, "outside", 3)])

    def test_repo_patch_list_parses(self):
        p = kpatch.load_patches(os.path.join(HERE, "..", "patches", "10B329-n94.kpatch"))
        self.assertTrue(p)
        # the kernel itself, or a built-in kext (__PRELINK_TEXT; the sandbox's evaluator, sbread.s)
        self.assertTrue(all(va % 4 == 0 and (0x80001000 <= va < 0x80340000 or 0x80394000 <= va < 0x80D24000) for va, *_ in p))

    def test_lzss_roundtrip_literals_and_matches(self):
        # flags 0b11 + 2 literals, then a back-reference (pos=N-F, len=3) into the ring
        data = bytes([0x03, ord("a"), ord("b"), 0xEE, 0xF0])
        # the match copies ring[N-F..] = "ab" and then the byte it just wrote: "aba"
        self.assertEqual(img3.lzss_decompress(data, 5), b"ababa")

    def test_complzss_checks_adler(self):
        payload = bytes([0xFF]) + b"abcdefgh"
        hdr = b"complzss" + struct.pack(">III", zlib.adler32(b"abcdefgh"), 8, len(payload))
        blob = hdr + bytes(0x180 - len(hdr)) + payload
        self.assertEqual(img3.uncomplzss(blob), b"abcdefgh")
        bad = hdr[:8] + struct.pack(">III", 1, 8, len(payload)) + blob[20:]
        with self.assertRaises(ValueError):
            img3.uncomplzss(bad)

    def test_img3_parse_and_kbag(self):
        def tag(magic, data):
            pad = (-len(data)) % 4
            return magic[::-1] + struct.pack("<II", 12 + len(data) + pad, len(data)) + data + bytes(pad)
        kb = struct.pack("<II", 1, 256) + bytes(range(16)) + bytes(range(32))
        body = tag(b"TYPE", b"lnrk") + tag(b"DATA", b"xyz") + tag(b"KBAG", kb)
        blob = b"3gmI" + struct.pack("<III", 20 + len(body), len(body), 0) + b"lnrk" + body
        ident, tags = img3.parse(blob)
        self.assertEqual(ident, "krnl")
        self.assertEqual([n for n, _ in tags], ["TYPE", "DATA", "KBAG"])
        self.assertEqual(img3.kbags(tags)[0][2], bytes(range(16)))
        self.assertEqual(img3.padded["DATA"], (b"xyz\0", 3))

    def test_adt_parse_and_placeholder(self):
        def prop(name, value, placeholder=False):
            n = name.encode().ljust(32, b"\0")
            ln = len(value) | (0x80000000 if placeholder else 0)
            return n + struct.pack("<I", ln) + value + bytes((-len(value)) % 4)
        child = struct.pack("<II", 2, 0) + prop("name", b"chosen\0") + prop("MemoryMapReserved-0", bytes(8), True)
        root = struct.pack("<II", 1, 1) + prop("name", b"device-tree\0") + child
        node, end = adt.parse(root)
        self.assertEqual(end, len(root))
        ch = adt.find(node, "/chosen")
        self.assertEqual(ch.name, "chosen")
        self.assertTrue(ch.props[1][2] & 0x80000000)
        self.assertEqual(ch.prop("MemoryMapReserved-0"), bytes(8))


def fake_kernel(xml, kext_va=0x80010000, room=0x3000, uuid=kextinject.KERNEL_UUID, syms=()):
    """A 32-bit Mach-O shaped like the N94 kernelcache: a __PRELINK_TEXT
    holding one kext's executable, __PRELINK_INFO,__info (the XML) at the
    end of the file, LC_UUID and an LC_SYMTAB."""
    text_off = 0x1000
    body = xml.encode() + b"\0"
    strtab = b"\0" + b"".join(n.encode() + b"\0" for n, _, _ in syms)
    nlist, sx = b"", 1
    for n, v, thumb in syms:
        nlist += struct.pack("<IBBHI", sx, 0x0F, 1, 8 if thumb else 0, v)
        sx += len(n) + 1
    sym_off = text_off + room                  # symbols before __info, which ends the file
    info_off = sym_off + len(nlist) + len(strtab)
    cmds = [
        struct.pack("<II16s8I", 1, 56, b"__PRELINK_TEXT", kext_va, room, text_off, room, 3, 3, 0, 0),
        struct.pack("<II16s8I", 1, 56 + 68, b"__PRELINK_INFO", 0x80100000, 0x10000, info_off, len(body), 3, 3, 1, 0)
        + struct.pack("<16s16s9I", b"__info", b"__PRELINK_INFO", 0x80100000, len(body), info_off, 0, 0, 0, 0, 0, 0),
        struct.pack("<II16s", 0x1B, 24, bytes.fromhex(uuid)),
        struct.pack("<6I", 2, 24, sym_off, len(syms), sym_off + len(nlist), len(strtab)),
    ]
    lc = b"".join(cmds)
    hdr = struct.pack("<7I", 0xFEEDFACE, 12, 9, 2, len(cmds), len(lc), 1)
    k = bytearray(hdr + lc)
    k += bytes(text_off - len(k))
    k += b"\xAA" * room
    k += nlist + strtab
    k += body
    return bytes(k)


OLD_KEXT = ('<dict><key>CFBundleIdentifier</key><string>com.apple.driver.AppleH4PCLCD</string>'
            '<key>IOKitPersonalities</key><dict><key>x</key><dict><key>IOClass</key><string>AppleCLCD</string>'
            '</dict></dict><key>_PrelinkExecutableLoadAddr</key><integer ID="7" size="64">0x80010000</integer>'
            '<key>_PrelinkExecutableSize</key><integer IDREF="3"/></dict>')
OTHER_KEXT = ('<dict><key>CFBundleIdentifier</key><string>com.apple.iokit.IOSurface</string>'
              '<key>_PrelinkExecutableSize</key><integer ID="3" size="64">0x3000</integer></dict>')


class KextToolTests(unittest.TestCase):
    FB = kextinject.KEXTS["msmfb"]

    def xml(self, *kexts):
        return "<dict><key>_PrelinkInfoDictionary</key><array>" + "".join(kexts) + "</array></dict>"

    def info(self, size=0x2000):
        return {"load_addr": 0x80010000, "size": size, "kmod_info": 0x80011000, "uuid": "00"}

    def test_inject_replaces_executable_and_entry(self):
        k = fake_kernel(self.xml(OTHER_KEXT, OLD_KEXT))
        img = b"\xFE\xED\xFA\xCE" + bytes(0x2000 - 4)
        out, load, room = kextinject.inject(k, img, self.info(), self.FB, "com.apple.driver.AppleH4PCLCD")
        self.assertEqual((load, room), (0x80010000, 0x3000))
        self.assertEqual(out[0x1000:0x3000], img)
        self.assertEqual(out[0x3000:0x4000], bytes(0x1000))        # rest of the old range zeroed
        m = kextinject.MachO(out)
        so = m.segs["__PRELINK_INFO"]["sects"]["__info"]
        _, size, off = struct.unpack_from("<III", out, so + 32)
        xml = out[off:off + size].rstrip(b"\0").decode()
        self.assertNotIn("AppleH4PCLCD", xml)
        self.assertIn(self.FB["bundle"], xml)
        self.assertIn('<key>_PrelinkKmodInfo</key><integer size="64">0x80011000</integer>', xml)
        self.assertEqual(xml.count("<key>IOClass</key><string>AppleCLCD</string>"), 1)
        self.assertEqual(xml.count("<key>IOClass</key><string>MSMSDHC</string>"), 2)
        for slot in (1, 2):
            self.assertIn('<key>msm-slot</key><integer size="32">0x%x</integer>' % slot, xml)
        self.assertIn("<key>com.apple.iokit.IOStorageFamily</key><string>1.8</string>", xml)
        self.assertIn("<key>com.apple.iokit.IOCryptoAcceleratorFamily</key><string>1.0</string>", xml)
        aes = xml[xml.index("<key>MSMSoftAES</key><dict>"):]
        aes = aes[:aes.index("</dict>")]
        self.assertIn("<key>IOClass</key><string>MSMSoftAES</string>", aes)
        self.assertIn("<key>IOResourceMatch</key><string>IOBSD</string>", aes)
        self.assertIn("<key>IOProviderClass</key><string>IOResources</string>", aes)
        from xml.dom import minidom
        minidom.parseString(xml)                                    # well-formed
        self.assertEqual(m.segs["__PRELINK_INFO"]["filesize"], size)
        self.assertTrue(xml.startswith("<dict>") and xml.endswith("</dict>"))

    def test_inject_entry_named_in_its_personality(self):
        # AppleVXE380's personality repeats the bundle's name inside the entry
        name = "<key>CFBundleIdentifier</key><string>com.apple.driver.AppleH4PCLCD</string>"
        inner = "<key>IOKitPersonalities</key><dict><key>x</key><dict>%s</dict></dict>" % name
        kext = OLD_KEXT.replace(name, name + inner, 1)
        self.assertEqual(kext.count(name), 2)
        k = fake_kernel(self.xml(OTHER_KEXT, kext))
        out, _, _ = kextinject.inject(k, bytes(0x2000), self.info(), self.FB, "com.apple.driver.AppleH4PCLCD")
        self.assertNotIn(b"AppleH4PCLCD", bytes(out))
        with self.assertRaises(SystemExit):        # two entries of that name
            kextinject.inject(fake_kernel(self.xml(OLD_KEXT, OLD_KEXT)), bytes(0x2000), self.info(), self.FB,
                              "com.apple.driver.AppleH4PCLCD")

    def test_inject_refusals(self):
        k = fake_kernel(self.xml(OTHER_KEXT, OLD_KEXT))
        rep = "com.apple.driver.AppleH4PCLCD"
        with self.assertRaises(SystemExit):        # too big
            kextinject.inject(k, bytes(0x4000), self.info(0x4000), self.FB, rep)
        with self.assertRaises(SystemExit):        # linked elsewhere
            kextinject.inject(k, bytes(0x2000), dict(self.info(), load_addr=0x80020000), self.FB, rep)
        with self.assertRaises(SystemExit):        # another kernel build
            kextinject.inject(fake_kernel(self.xml(OTHER_KEXT, OLD_KEXT), uuid="00" * 16),
                              bytes(0x2000), self.info(), self.FB, rep)
        with self.assertRaises(SystemExit):        # an ID the rest of the XML refers to
            shared = OLD_KEXT + '<dict><key>a</key><integer IDREF="7"/></dict>'
            kextinject.inject(fake_kernel(self.xml(OTHER_KEXT, shared)), bytes(0x2000), self.info(), self.FB, rep)
        with self.assertRaises(SystemExit):        # not there
            kextinject.inject(k, bytes(0x2000), self.info(), self.FB, "com.example.none")

    def test_kimports_reads_symtab_with_thumb_bit(self):
        k = fake_kernel(self.xml(OTHER_KEXT), syms=[("_IOLog", 0x8023eac8, True), ("_bzero", 0x80087fc0, False)])
        with tempfile.TemporaryDirectory() as d:
            p = os.path.join(d, "k")
            open(p, "wb").write(k)
            syms = kimports.kernel_symbols(p)
        self.assertEqual(syms["IOLog"], 0x8023eac9)
        self.assertEqual(syms["bzero"], 0x80087fc0)

    def test_built_kext_image(self):
        elf = os.path.join(HERE, "..", "out", "msmfb.elf")
        if not os.path.exists(elf):
            self.skipTest("make kext first")
        image, info = mkkext.build(mkkext.Elf(open(elf, "rb").read()))
        self.assertEqual(len(image), info["size"])
        self.assertEqual(info["load_addr"], 0x808da000)
        self.assertLessEqual(info["size"], 0xe000)
        self.assertEqual(struct.unpack_from("<7I", image, 0)[:4], (0xFEEDFACE, 12, 9, 11))
        k = info["kmod_info"] - info["load_addr"]
        self.assertEqual(image[k + 12:k + 12 + 64].split(b"\0")[0], self.FB["bundle"].encode())
        # address/size/hdr_size as kextcache sets them; the kernel reads the
        # kext's Mach-O header through address (run 53 faulted on 0)
        self.assertEqual(struct.unpack_from("<III", image, k + 0x94), (info["load_addr"], info["size"], 0))


class SdRootTests(unittest.TestCase):
    def test_image_layout(self):
        with tempfile.TemporaryDirectory() as d:
            src = os.path.join(d, "root.hfs")
            vol = bytearray(3 * 512 + 100)              # not a whole number of sectors
            vol[1024:1026] = b"H+"
            vol[-1] = 0x5A
            with open(src, "wb") as f:
                f.write(vol)
            out = os.path.join(d, "sd.img")
            n = mksdroot.build(src, out)
            self.assertEqual(n, 4)
            img = open(out, "rb").read()
        self.assertEqual(img[510:512], b"\x55\xaa")
        status, typ, lba, count = struct.unpack_from("<B3xB3xII", img, 446)
        self.assertEqual((status, typ, lba, count), (0, 0xAF, 2048, 4))
        self.assertEqual(img[462:510], bytes(48))       # entries 2-4 empty
        self.assertEqual(img[2048 * 512:2048 * 512 + len(vol)], bytes(vol))
        self.assertEqual(len(img), (2048 + 4) * 512)

    def test_refuses_non_hfs(self):
        with tempfile.TemporaryDirectory() as d:
            src = os.path.join(d, "x")
            with open(src, "wb") as f:
                f.write(bytes(4096))
            with self.assertRaises(SystemExit):
                mksdroot.build(src, os.path.join(d, "o"))


class HookTests(unittest.TestCase):
    """The kpatch file carries the words tools/hookasm.py makes from each hook source."""

    ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")

    @unittest.skipUnless(__import__("shutil").which("arm-none-eabi-as"), "no arm-none-eabi toolchain")
    def test_smp_hook_matches_kpatch(self):
        self.check("smp.s", "800839a0", 10)

    @unittest.skipUnless(__import__("shutil").which("arm-none-eabi-as"), "no arm-none-eabi toolchain")
    def test_poolmap_hook_matches_kpatch(self):
        self.check("poolmap.s", "80083aa0", 4)

    @unittest.skipUnless(__import__("shutil").which("arm-none-eabi-as"), "no arm-none-eabi toolchain")
    def test_lvlfix_hook_matches_kpatch(self):
        self.check("lvlfix.s", "80083c00", 10)

    def check(self, hook, base, least):
        import subprocess
        out = subprocess.run([sys.executable, "-I", os.path.join(self.ROOT, "tools", "hookasm.py"),
                              os.path.join(self.ROOT, "patches", "hooks", hook), base],
                             capture_output=True, text=True, check=True).stdout
        want = [tuple(l.split()[:3]) for l in out.splitlines() if l and not l.startswith("#")]
        self.assertGreater(len(want), least)
        have = set()
        for line in open(os.path.join(self.ROOT, "patches", "10B329-n94.kpatch")):
            f = line.split()
            if len(f) >= 3 and f[0].startswith("0x"):
                have.add((f[0], f[1], f[2]))
        for w in want:
            self.assertIn(w, have, "patches/10B329-n94.kpatch is out of date with patches/hooks/" + hook)


class CameraPictures(unittest.TestCase):
    def test_round_button_and_scaling(self):
        sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "tools"))
        import cameraui
        rows = [bytes([200 - y, 200 - y, 200 - y, 255]) * 98 for y in range(82)]
        w, out = cameraui.disc(98, rows, 168)
        self.assertEqual((w, len(out), len(out[0])), (168, 168, 168 * 4))
        self.assertEqual(out[0][3], 0)                      # clear corner
        self.assertEqual(out[84][4 * 84 + 3], 255)          # solid middle
        self.assertGreater(out[20][4 * 84], out[150][4 * 84])   # lighter above
        w, out = cameraui.scaled(98, rows, 4, 192)
        self.assertEqual((w, len(out), out[0][:4], out[191][:4]), (4, 192, rows[0][:4], rows[81][:4]))


class CachePatch(unittest.TestCase):
    """tools/cache_patch.py on a made-up file with Apple's bytes in the right places."""
    def setUp(self):
        import cache_patch
        self.t = cache_patch
        self.f = tempfile.NamedTemporaryFile()
        self.f.truncate(cache_patch.CACHE_SIZE)     # sparse
        for _, _, places in cache_patch.PATCHES.values():
            for at, apples, ours in places:
                self.assertEqual(len(apples), len(ours))
                self.f.seek(at)
                self.f.write(apples)
        self.f.flush()

    def tearDown(self):
        self.f.close()

    def run_it(self, op):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.t.main(['', self.f.name, op, 'photo'])
        return out.getvalue().split(': ', 1)[1].strip()

    def test_apply_from_the_older_version_and_back(self):
        at, _, ours = self.t.PATCHES['photo'][2][2]             # a card with only the first version's change
        self.f.seek(at)
        self.f.write(ours)
        self.f.flush()
        self.assertEqual(self.run_it('status'), 'photos need the JPEG chip (2 of 3 places)')
        self.assertEqual(self.run_it('apply'), 'photos are encoded in software (changed)')
        self.assertEqual(self.run_it('apply'), 'photos are encoded in software')
        self.assertEqual(self.run_it('revert'), 'photos need the JPEG chip (changed)')

    def test_one_wrong_place_writes_nothing(self):
        at = self.t.PATCHES['photo'][2][2][0]
        self.f.seek(at)
        self.f.write(b'x')
        self.f.flush()
        self.assertRaises(SystemExit, self.run_it, 'apply')
        first, apples, _ = self.t.PATCHES['photo'][2][0]
        self.f.seek(first)
        self.assertEqual(self.f.read(len(apples)), apples)

    def test_no_icloud_from_a_card_with_only_the_first_place(self):
        self.f.seek(0x51ed0c0)
        self.f.write(self.t.PATCHES['icloud'][2][0][2])
        self.f.flush()
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.t.main(['', self.f.name, 'apply', 'icloud'])
        self.assertIn('told there is no iCloud (changed)', out.getvalue())
        self.f.seek(0x51ed0c0)
        # Thumb: mov r0, r2; ldr r3, [r0, #12]; movs r1, #0; movs r2, #0; bx r3
        self.assertEqual(self.f.read(10), struct.pack('<5H', 0x4610, 0x68c3, 0x2100, 0x2200, 0x4718))
        self.f.seek(0x51ec960)                                  # movs r0, #0; bx lr
        self.assertEqual(self.f.read(4), struct.pack('<2H', 0x2000, 0x4770))


if __name__ == "__main__":
    unittest.main(verbosity=1)

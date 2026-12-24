#!/usr/bin/env python3
"""Put the MSM8916 kext (display, SD/eMMC, software AES) into the iOS 6.1.3 N94 kernelcache.

    kextinject.py KERNELCACHE KEXT.macho KEXT.json -o OUT [--kext msmfb|audio|io] [--replace BUNDLE_ID]

The kernelcache's __PRELINK_TEXT is full (its last kext ends at the
segment's end), so the kext takes the place of a prelinked kext that cannot
run on this hardware: by default com.apple.driver.AppleH4PCLCD (the A5's
CLCD controller driver; its device tree node is disabled by the shim and
nothing depends on it). Its executable range is overwritten with the new
kext (the rest zero-filled) and its entry in __PRELINK_INFO's XML is
replaced by the new kext's: bundle id, libraries, the load address, size
and kmod_info of the new image, and its IOKit personalities, all on
IOResources: AppleCLCD (the display; Apple's AppleCLCD-8940X personality
goes away with the old entry, so only the new class answers
IOServiceMatching("AppleCLCD")), MSMSDHC twice, for the eMMC
(msm-slot 1) and the microSD slot (msm-slot 2), and MSMSoftAES, the
software IOAESAccelerator, once the IOBSD resource exists
(IOAESAccelerator::start waits for it anyway: matching it earlier would
hold up the IOResources matching thread), and MSMTouch, the touchscreen.

--kext audio puts the second kext, org.surnia.driver.MSMAudio (kext/msmaudio,
the MSMAudio IOAudio2Device), in place of com.apple.driver.AppleD1881PMU (the
N94 PMU driver: its device tree node is disabled by the shim, and no kext
lists it as a library), with two personalities on IOResources: MSMAudio ("Codec") and MSMAudio-Voice.

--kext io puts the third, org.surnia.driver.MSMIO (kext/msmio: the sensors
and the vibrator), in place of com.apple.driver.AppleVXE380, the A5's video
encoder.

The kext's classes descend from IOMobileFramebuffer, IOBlockStorageDevice
and IOAESAccelerator, whose addresses inside kexts without symbol tables
hold for one kernel build only, so the kernel's LC_UUID is checked first.
"""
import argparse
import json
import re
import struct
import sys

KERNEL_UUID = "929b112256813185988e29e95b0ff170"  # iPhone4,1 10B329 kernelcache
KPI = [
    ("com.apple.kpi.bsd", "8.0"),
    ("com.apple.kpi.iokit", "8.0"),
    ("com.apple.kpi.libkern", "8.0"),
    ("com.apple.kpi.mach", "8.0"),
    ("com.apple.kpi.unsupported", "8.0"),
]

SD_SLOTS = [("MSMSDHC-eMMC", 1), ("MSMSDHC-SD", 2)]

# Each personality: (IOClass, IOMatchCategory, extra XML, IOResourceMatch).
KEXTS = {
    "msmfb": dict(
        bundle="org.surnia.driver.MSM8916",  # = MSMFB_BUNDLE_ID, kext/msmfb/msmfb.h
        executable="MSM8916",
        replace="com.apple.driver.AppleH4PCLCD",
        libraries=KPI + [
            ("com.apple.iokit.IOMobileGraphicsFamily", "1.0"),
            ("com.apple.iokit.IOSurface", "52.0"),
            ("com.apple.iokit.IOStorageFamily", "1.8"),
            ("com.apple.iokit.IOCryptoAcceleratorFamily", "1.0"),
        ],
        personalities=[("AppleCLCD", "AppleCLCD", "", "IOKit")] +
        [("MSMSDHC", name, '<key>msm-slot</key><integer size="32">0x%x</integer>' % slot, "IOKit")
         for name, slot in SD_SLOTS] +
        [("MSMSoftAES", "MSMSoftAES", "", "IOBSD"), ("MSMTouch", "MSMTouch", "", "IOKit")],
    ),
    "audio": dict(
        bundle="org.surnia.driver.MSMAudio",  # = MSMAUDIO_BUNDLE_ID, kext/msmaudio/msmaudio.h
        executable="MSMAudio",
        replace="com.apple.driver.AppleD1881PMU",
        libraries=KPI + [("com.apple.iokit.IOAudio2Family", "1.0")],
        # Two devices: "Codec", and "Voice" (the msm-voice property) for N94's routing.
        personalities=[("MSMAudio", "MSMAudio", "", "IOKit"),
                       ("MSMAudio", "MSMAudio-Voice", '<key>msm-voice</key><integer size="32">0x1</integer>', "IOKit"),
                       # The Adreno 306 (kext/msmaudio/gpusvc.c), sharing this kext's slot.
                       ("MSMGPU", "MSMGPU", "", "IOKit")],
    ),
    "io": dict(
        bundle="org.surnia.driver.MSMIO",  # = MSMIO_BUNDLE_ID, kext/msmio/msmio.h
        executable="MSMIO",
        replace="com.apple.driver.AppleVXE380",
        libraries=KPI + [("com.apple.iokit.IOHIDFamily", "1.4")],
        personalities=[("MSMSensor", "MSMSensor-" + name,
                        '<key>msm-sensor</key><integer size="32">0x%x</integer>' % kind, "IOKit")
                       for kind, name in ((1, "Accelerometer"), (2, "Light"), (3, "Proximity"))] +
        [("MSMVibrator", "MSMVibrator", "", "IOKit"),
         # Celestial's FigVideoCaptureDeviceFirmwareIsLoaded asks for the property
         ("AppleH2CamIn", "AppleH2CamIn", "<key>FirmwareLoaded</key><true/>", "IOKit")],
    ),
}


class MachO:
    def __init__(self, data):
        self.d = bytearray(data)
        magic, _, _, _, ncmds, _, _ = struct.unpack_from("<7I", self.d, 0)
        if magic != 0xFEEDFACE:
            raise SystemExit("kernelcache is not a 32-bit Mach-O (decrypt and decompress it first)")
        self.segs = {}
        self.uuid = None
        off = 28
        for _ in range(ncmds):
            cmd, size = struct.unpack_from("<II", self.d, off)
            if cmd == 0x1:
                name = self.d[off + 8:off + 24].rstrip(b"\0").decode()
                va, vs, fo, fs, _, _, ns, _ = struct.unpack_from("<8I", self.d, off + 24)
                sects = {}
                for k in range(ns):
                    so = off + 56 + 68 * k
                    sects[self.d[so:so + 16].rstrip(b"\0").decode()] = so
                self.segs[name] = dict(cmd=off, va=va, vmsize=vs, fileoff=fo, filesize=fs, sects=sects)
            elif cmd == 0x1B:
                self.uuid = bytes(self.d[off + 8:off + 24]).hex()
            off += size

    def file_offset(self, va, size):
        for s in self.segs.values():
            if s["va"] <= va and va + size <= s["va"] + s["filesize"]:
                return s["fileoff"] + va - s["va"]
        raise SystemExit("address %#x+%#x is not in the file" % (va, size))


def dict_span(xml, bundle_id):
    """Start and end of the kext's entry: the one <dict> that has bundle_id as
    its CFBundleIdentifier and says where the executable is. (A personality
    inside the entry can name the bundle too.)"""
    key = "<key>CFBundleIdentifier</key><string>%s</string>" % bundle_id
    spans = [enclosing_dict(xml, m.start()) for m in re.finditer(re.escape(key), xml)]
    spans = [s for s in spans if "<key>_PrelinkExecutableLoadAddr</key>" in xml[s[0]:s[1]]]
    if len(spans) != 1:
        raise SystemExit("bundle %s not found exactly once in __PRELINK_INFO" % bundle_id)
    return spans[0]


def enclosing_dict(xml, i):
    """Start and end of the innermost <dict> around position i."""
    depth = 0
    start = None
    for m in reversed(list(re.finditer(r"<dict[^>]*?/>|<dict[^>]*>|</dict>", xml[:i]))):
        t = m.group(0)
        if t.endswith("/>"):
            continue
        if t == "</dict>":
            depth += 1
        elif depth == 0:
            start = m.start()
            break
        else:
            depth -= 1
    depth = 0
    for m in re.finditer(r"<dict[^>]*?/>|<dict[^>]*>|</dict>", xml[start:]):
        t = m.group(0)
        if t.endswith("/>"):
            continue
        depth += 1 if t != "</dict>" else -1
        if depth == 0:
            return start, start + m.end()
    raise SystemExit("unbalanced <dict> in __PRELINK_INFO")


def int_value(span, key, xml):
    """An <integer> value in `span`, following IDREF="n" to its ID="n" in `xml`."""
    m = re.search(r"<key>%s</key><integer([^>]*?)(/>|>(0x[0-9a-fA-F]+|\d+)</integer>)" % key, span)
    if not m:
        raise SystemExit("old entry has no %s" % key)
    if m.group(3) is not None:
        return int(m.group(3), 0)
    ref = re.search(r'IDREF="(\d+)"', m.group(1))
    target = ref and re.search(r'<integer[^>]*\bID="%s"[^>]*>(0x[0-9a-fA-F]+|\d+)</integer>' % ref.group(1), xml)
    if not target:
        raise SystemExit("cannot resolve %s" % key)
    return int(target.group(1), 0)


def esc(s):
    return s.replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;")


def new_entry(info, k):
    def s(k, v):
        return "<key>%s</key><string>%s</string>" % (k, esc(v))

    def n(k, v):
        return '<key>%s</key><integer size="64">0x%x</integer>' % (k, v)

    def personality(cls, category, extra, resource):
        return ("<key>%s</key><dict>" % category + s("CFBundleIdentifier", k["bundle"]) +
                s("IOClass", cls) + s("IOProviderClass", "IOResources") +
                s("IOResourceMatch", resource) + s("IOMatchCategory", category) + extra + "</dict>")

    libs = "".join(s(name, v) for name, v in k["libraries"])
    personalities = "".join(personality(*p) for p in k["personalities"])
    exe = k["executable"]
    return ("<dict>" +
            s("CFBundleName", exe) + s("CFBundleIdentifier", k["bundle"]) +
            s("CFBundleExecutable", exe) + s("CFBundleVersion", "1.0.0") +
            s("CFBundleShortVersionString", "1.0.0") + s("CFBundlePackageType", "KEXT") +
            s("CFBundleInfoDictionaryVersion", "6.0") + s("CFBundleSignature", "????") +
            s("OSBundleCompatibleVersion", "1.0.0") +
            "<key>OSBundleLibraries</key><dict>" + libs + "</dict>" +
            "<key>IOKitPersonalities</key><dict>" + personalities + "</dict>" +
            s("_PrelinkBundlePath", "/System/Library/Extensions/%s.kext" % exe) +
            s("_PrelinkExecutableRelativePath", exe) +
            n("_PrelinkExecutableLoadAddr", info["load_addr"]) +
            n("_PrelinkExecutableSourceAddr", info["load_addr"]) +
            n("_PrelinkExecutableSize", info["size"]) +
            n("_PrelinkKmodInfo", info["kmod_info"]) +
            "</dict>")


def inject(kc, image, info, k, replace):
    m = MachO(kc)
    if m.uuid != KERNEL_UUID:
        raise SystemExit("kernel UUID %s is not 10B329 N94's (%s): the kext's addresses would be wrong"
                         % (m.uuid, KERNEL_UUID))
    info_seg = m.segs.get("__PRELINK_INFO")
    if not info_seg or "__info" not in info_seg["sects"]:
        raise SystemExit("no __PRELINK_INFO,__info")
    so = info_seg["sects"]["__info"]
    addr, size, offset = struct.unpack_from("<III", m.d, so + 32)
    raw = bytes(m.d[offset:offset + size])
    nul = raw.endswith(b"\0")
    xml = raw.rstrip(b"\0").decode("utf-8")

    start, end = dict_span(xml, replace)
    old = xml[start:end]
    ids = set(re.findall(r' ID="(\d+)"', old))
    refs = set(re.findall(r'IDREF="(\d+)"', xml[:start] + xml[end:]))
    if ids & refs:
        raise SystemExit("the old entry defines IDs used elsewhere: %s" % sorted(ids & refs))
    load = int_value(old, "_PrelinkExecutableLoadAddr", xml)
    room = int_value(old, "_PrelinkExecutableSize", xml)
    if info["load_addr"] != load:
        raise SystemExit("kext linked at %#x, the replaced executable is at %#x (link with KEXT_BASE=%#x)"
                         % (info["load_addr"], load, load))
    if len(image) != info["size"] or info["size"] > room:
        raise SystemExit("kext is %#x bytes, there is room for %#x" % (info["size"], room))

    fo = m.file_offset(load, room)
    m.d[fo:fo + room] = image + bytes(room - len(image))

    if ("<key>CFBundleIdentifier</key><string>%s</string>" % k["bundle"]) in xml:
        raise SystemExit("%s is in the kernelcache already" % k["bundle"])
    xml = xml[:start] + new_entry(info, k) + xml[end:]
    for cls in [p[0] for p in k["personalities"]]:
        others = re.findall(r"<key>IOClass</key><string>%s</string>" % cls, xml)
        if len(others) != sum(p[0] == cls for p in k["personalities"]):
            raise SystemExit("%d personalities name %s after the edit" % (len(others), cls))
    body = xml.encode("utf-8") + (b"\0" if nul else b"")
    if len(body) > info_seg["vmsize"] - (addr - info_seg["va"]):
        raise SystemExit("new __PRELINK_INFO does not fit its segment")
    if offset + size != len(m.d):
        # Room to grow: the zero padding between the section and the end of
        # the file (to the page), if no other segment's data lies there.
        tail = bytes(m.d[offset + size:])
        shared = any(seg is not info_seg and seg["filesize"] and seg["fileoff"] + seg["filesize"] > offset
                     for seg in m.segs.values())
        spare = 0 if shared or any(tail) else len(tail)
        if len(body) > size + spare:
            raise SystemExit("__PRELINK_INFO grew by %d bytes; %d are free after it"
                             % (len(body) - size, spare))
        body += bytes(max(size - len(body), 0))
        m.d[offset:offset + len(body)] = body
    else:
        m.d[offset:offset + size] = body
    struct.pack_into("<I", m.d, so + 36, len(body))
    seg_end = offset + len(body) - info_seg["fileoff"]
    struct.pack_into("<I", m.d, info_seg["cmd"] + 36, max(seg_end, 0))
    return bytes(m.d), load, room


def main(argv):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("kernelcache")
    ap.add_argument("kext")
    ap.add_argument("info")
    ap.add_argument("-o", "--out", required=True)
    ap.add_argument("--kext", dest="which", choices=sorted(KEXTS), default="msmfb")
    ap.add_argument("--replace")
    a = ap.parse_args(argv[1:])
    k = KEXTS[a.which]
    replace = a.replace or k["replace"]
    info = json.load(open(a.info))
    out, load, room = inject(open(a.kernelcache, "rb").read(), open(a.kext, "rb").read(), info, k, replace)
    open(a.out, "wb").write(out)
    print("kextinject: %s at %#x (%#x of %#x bytes, in place of %s) -> %s"
          % (k["bundle"], load, info["size"], room, replace, a.out))


if __name__ == "__main__":
    main(sys.argv)

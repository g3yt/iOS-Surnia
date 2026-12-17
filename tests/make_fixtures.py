#!/usr/bin/env python3
"""Writes the host-test fixtures into the directory given as argv[1].

The device trees imitate the two shapes the shim can meet on surnia:
  downstream.dtb  msm8916 3.10-style: carve-outs as children of /memory,
                  32-bit initrd cells, a /memreserve/ entry, the
                  cont_splash_mem region LK scans out from
  mainline.dtb    /reserved-memory with 64-bit cells, 64-bit initrd
"""
import os
import struct
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "tools"))
import mkpayload  # noqa: E402


def u32(*v):
    return b"".join(struct.pack(">I", x) for x in v)


def s(text):
    return text.encode() + b"\0"


class Node:
    def __init__(self, name, props=(), children=()):
        self.name = name
        self.props = list(props)
        self.children = list(children)


def build_dtb(root, rsv=()):
    strings = bytearray()
    offsets = {}

    def stroff(name):
        if name not in offsets:
            offsets[name] = len(strings)
            strings.extend(name.encode() + b"\0")
        return offsets[name]

    struct_blk = bytearray()

    def pad4():
        while len(struct_blk) % 4:
            struct_blk.append(0)

    def emit(node):
        struct_blk.extend(struct.pack(">I", 1))
        struct_blk.extend(node.name.encode() + b"\0")
        pad4()
        for name, value in node.props:
            struct_blk.extend(struct.pack(">III", 3, len(value), stroff(name)))
            struct_blk.extend(value)
            pad4()
        for c in node.children:
            emit(c)
        struct_blk.extend(struct.pack(">I", 2))

    emit(root)
    struct_blk.extend(struct.pack(">I", 9))

    rsvmap = b"".join(struct.pack(">QQ", a, sz) for a, sz in rsv) + b"\0" * 16
    off_rsv = 40
    off_struct = off_rsv + len(rsvmap)
    off_strings = off_struct + len(struct_blk)
    total = off_strings + len(strings)
    hdr = struct.pack(">10I", 0xD00DFEED, total, off_struct, off_strings, off_rsv, 17, 16, 0,
                      len(strings), len(struct_blk))
    return hdr + rsvmap + bytes(struct_blk) + bytes(strings)


def downstream():
    carve = lambda name, base, size, label, extra=(): Node(  # noqa: E731
        name, [("linux,reserve-contiguous-region", b""), ("reg", u32(0, base, 0, size)),
               ("label", s(label))] + list(extra))
    memory = Node("memory", [
        ("#address-cells", u32(2)), ("#size-cells", u32(2)),
        ("device_type", s("memory")),
        ("reg", u32(0, 0x80000000, 0, 0x40000000)),
    ], [
        carve("external_image__region@0", 0x86000000, 0x00800000, "external_image_mem"),
        carve("modem_adsp_region@0", 0x86800000, 0x05500000, "modem_adsp_mem"),
        carve("pheripheral_region@0", 0x8BD00000, 0x00600000, "peripheral_mem"),
        carve("splash_region@83000000", 0x83000000, 0x02000000, "cont_splash_mem"),
        carve("venus_region@0", 0x8C300000, 0x00400000, "venus_disabled",
              [("status", s("disabled"))]),
        carve("secure_region@0", 0x0, 0x02800000, "secure_mem"),
    ])
    chosen = Node("chosen", [
        ("bootargs", s("console=null androidboot.hardware=qcom androidboot.bootloader=0x80CF androidboot.serialno=ZY22TEST01 x.androidboot.serialno=no")),
        ("linux,initrd-start", u32(0x81000000)),
        ("linux,initrd-end", u32(0x81000400)),
    ])
    root = Node("", [
        ("#address-cells", u32(2)), ("#size-cells", u32(2)),
        ("model", s("Qualcomm Technologies, Inc. MSM 8916 surnia")),
        ("compatible", s("qcom,msm8916-surnia") + s("qcom,msm8916")),
        ("qcom,msm-id", u32(206, 0)),
        ("qcom,board-id", u32(0x46, 0x80A0)),
    ], [Node("cpus", [("#address-cells", u32(1))]), memory, chosen])
    return build_dtb(root, rsv=[(0x86300000, 0x00100000)])


def mainline():
    rmem = Node("reserved-memory", [("#address-cells", u32(2)), ("#size-cells", u32(2)),
                                    ("ranges", b"")], [
        Node("tz-apps@86000000", [("reg", u32(0, 0x86000000, 0, 0x300000)), ("no-map", b"")]),
        Node("smem@86300000", [("reg", u32(0, 0x86300000, 0, 0x100000)), ("no-map", b"")]),
        Node("mpss@86800000", [("reg", u32(0, 0x86800000, 0, 0x5500000)), ("no-map", b"")]),
    ])
    root = Node("", [
        ("#address-cells", u32(2)), ("#size-cells", u32(2)),
        ("model", s("Motorola Moto E 2015 LTE")),
        ("compatible", s("motorola,surnia") + s("qcom,msm8916")),
    ], [
        Node("memory@80000000", [("device_type", s("memory")), ("reg", u32(0, 0x80000000, 0, 0x40000000))]),
        rmem,
        Node("chosen", [("linux,initrd-start", u32(0, 0x81000000)), ("linux,initrd-end", u32(0, 0x81002000))]),
    ])
    return build_dtb(root)


def main():
    out = sys.argv[1]
    os.makedirs(out, exist_ok=True)
    files = {
        "downstream.dtb": downstream(),
        "mainline.dtb": mainline(),
        "payload.bin": mkpayload.build([
            ("config", b"# test\ndeadline=42\nvibrate=0 # quiet\n  prev_log_lines = 5\nbogus=1\nnoequals\n", 0),
            ("build-info", b"surnia shim test\n", 0),
        ]),
    }
    # Corrupt one byte inside the config entry's data: its CRC must then fail.
    ents = mkpayload.parse(files["payload.bin"])
    cfg_off = files["payload.bin"].index(ents[0][1])
    bad = bytearray(files["payload.bin"])
    bad[cfg_off] ^= 0x20
    files["payload-bad.bin"] = bytes(bad)
    for name, blob in files.items():
        with open(os.path.join(out, name), "wb") as f:
            f.write(blob)
    print(f"fixtures: {', '.join(sorted(files))} -> {out}")


if __name__ == "__main__":
    main()

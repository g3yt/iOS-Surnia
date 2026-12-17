#!/usr/bin/env python3
"""Apple flattened device tree (iOS 4-9, as in DeviceTree.*.img3 after decryption).

    adt.py dump FILE [--path /chosen] [--values]

Format (little endian), as read by xnu's pexpert/gen/device_tree.c:
  node:     u32 nprops, u32 nchildren, props..., children...
  property: char name[32], u32 length, value padded to 4 bytes.
            Bit 31 of length marks a placeholder iBoot replaces at boot
            (e.g. /chosen/memory-map "MemoryMapReserved-N" entries).
"""
import argparse
import struct
import sys

NAME_LEN = 32
PLACEHOLDER = 0x80000000


class Node:
    def __init__(self, props, children, offset):
        self.props = props          # [(name, value bytes, raw length, value offset)]
        self.children = children
        self.offset = offset

    @property
    def name(self):
        for n, v, _, _ in self.props:
            if n == "name":
                return v.split(b"\0")[0].decode("ascii", "replace")
        return "?"

    def prop(self, name):
        for n, v, _, _ in self.props:
            if n == name:
                return v
        return None


def parse(blob, off=0, depth=0):
    if depth > 64:
        raise ValueError("device tree too deep")
    start = off
    nprops, nchildren = struct.unpack_from("<II", blob, off)
    off += 8
    props = []
    for _ in range(nprops):
        name = blob[off:off + NAME_LEN].split(b"\0")[0].decode("ascii", "replace")
        raw = struct.unpack_from("<I", blob, off + NAME_LEN)[0]
        length = raw & ~PLACEHOLDER
        voff = off + NAME_LEN + 4
        if voff + length > len(blob):
            raise ValueError(f"property {name} at {off:#x} runs past the end")
        props.append((name, blob[voff:voff + length], raw, voff))
        off = voff + ((length + 3) & ~3)
    children = []
    for _ in range(nchildren):
        child, off = parse(blob, off, depth + 1)
        children.append(child)
    return Node(props, children, start), off


def find(root, path):
    node = root
    for part in [p for p in path.split("/") if p]:
        node = next((c for c in node.children if c.name == part), None)
        if node is None:
            return None
    return node


def show_value(v):
    if not v:
        return ""
    text = v.rstrip(b"\0")
    if text and all(32 <= c < 127 or c == 0 for c in text) and text[:1] != b"\0":
        return '"' + text.replace(b"\0", b'","').decode() + '"'
    if len(v) % 4 == 0 and len(v) <= 64:
        return "<" + " ".join(f"{w:#x}" for w in struct.unpack(f"<{len(v) // 4}I", v)) + ">"
    return v[:48].hex() + ("..." if len(v) > 48 else "")


def dump(node, path, values, out, depth=0):
    ind = "  " * depth
    out.write(f"{ind}{path or '/'}\n")
    if values:
        for n, v, raw, _ in node.props:
            mark = " [placeholder]" if raw & PLACEHOLDER else ""
            out.write(f"{ind}  {n} ({len(v)}){mark} = {show_value(v)}\n")
    for c in node.children:
        dump(c, f"{path}/{c.name}", values, out, depth + 1)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    d = sub.add_parser("dump")
    d.add_argument("file")
    d.add_argument("--path", default="/")
    d.add_argument("--values", action="store_true")
    args = ap.parse_args(argv)
    with open(args.file, "rb") as f:
        blob = f.read()
    root, end = parse(blob)
    node = find(root, args.path)
    if node is None:
        raise SystemExit(f"no node {args.path}")
    dump(node, args.path.rstrip("/"), args.values, sys.stdout)
    if end != len(blob):
        print(f"note: tree ends at {end:#x}, file is {len(blob):#x} bytes", file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())

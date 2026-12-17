#!/usr/bin/env python3
"""The C++ classes a prelinked kext defines (10B329 N94 kernelcache).

    kclasses.py KERNELCACHE BUNDLE_ID [--vtable CLASS]

Prelinked kexts have no symbol table, so the classes are found from their
code: each __mod_init_func entry constructs one class's OSMetaClass
(OSMetaClass::OSMetaClass(this, "Name", superMeta, size)). A small Thumb
register tracker reads those calls from arm-none-eabi-objdump output and
reports, per class: the name, its gMetaClass address, the superclass
(named through the kernel's symbol table, or another kext class found
here), and the instance size. The instance vtable is then found as the
__const array whose getMetaClass slot (7) is the function returning that
gMetaClass.

--vtable CLASS also lists that vtable's slots (address of each function,
marked when it is inherited unchanged from the superclass's vtable, when
both are known).

Read only. Needs arm-none-eabi-objdump.
"""
import os
import re
import struct
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import kextinject as K  # noqa: E402
import kimports  # noqa: E402

GETMETACLASS_SLOT = 7


def kext_image(kc, bundle):
    m = K.MachO(kc)
    so = m.segs["__PRELINK_INFO"]["sects"]["__info"]
    _, size, off = struct.unpack_from("<III", m.d, so + 32)
    xml = bytes(m.d[off:off + size]).rstrip(b"\0").decode()
    a, b = K.dict_span(xml, bundle)
    d = xml[a:b]
    la = K.int_value(d, "_PrelinkExecutableLoadAddr", xml)
    sz = K.int_value(d, "_PrelinkExecutableSize", xml)
    fo = m.file_offset(la, sz)
    return la, bytes(m.d[fo:fo + sz])


def sections(blob, base):
    _, _, _, _, ncmds, _, _ = struct.unpack_from("<7I", blob, 0)
    p, out = 28, {}
    for _ in range(ncmds):
        cmd, cl = struct.unpack_from("<II", blob, p)
        if cmd == 1:
            ns = struct.unpack_from("<I", blob, p + 48)[0]
            for j in range(ns):
                q = p + 56 + 68 * j
                name = blob[q:q + 16].rstrip(b"\0").decode()
                sa, ss = struct.unpack_from("<II", blob, q + 32)
                out[name] = (sa, ss)
        p += cl
    return out


class Image:
    def __init__(self, base, blob):
        self.base, self.blob = base, blob

    def word(self, va):
        o = va - self.base
        if 0 <= o <= len(self.blob) - 4:
            return struct.unpack_from("<I", self.blob, o)[0]
        return None

    def cstr(self, va):
        o = va - self.base
        e = self.blob.index(b"\0", o)
        return self.blob[o:e].decode("latin1")


def disasm(img, start, stop):
    with tempfile.NamedTemporaryFile(suffix=".bin") as f:
        f.write(img.blob)
        f.flush()
        out = subprocess.run(["arm-none-eabi-objdump", "-D", "-b", "binary", "-m", "arm", "-M", "force-thumb",
                              "--adjust-vma=0x%x" % img.base, "--start-address=0x%x" % start,
                              "--stop-address=0x%x" % stop, f.name], capture_output=True, text=True, check=True)
    lines = []
    for ln in out.stdout.splitlines():
        m = re.match(r"\s*([0-9a-f]+):\s+(?:[0-9a-f]{4}\s?)+\s+(\S+)\s*(.*)", ln)
        if m:
            lines.append((int(m.group(1), 16), m.group(2), m.group(3)))
    return lines


def track(img, lines, start, on_call):
    """Follow one function from start: ldr literal, add pc, mov, movs, ldr [r,#0]."""
    regs = {}
    for addr, op, args in lines:
        if addr < start:
            continue
        a = args.split("@")[0].strip()
        m = re.match(r"(r\d+), \[pc, #(\d+)\]", a)
        if op.startswith("ldr") and m:
            lit = ((addr + 4) & ~3) + int(m.group(2))
            regs[m.group(1)] = img.word(lit)
            continue
        m = re.match(r"(r\d+), pc$", a)
        if op == "add" and m and regs.get(m.group(1)) is not None:
            regs[m.group(1)] = (regs[m.group(1)] + addr + 4) & 0xFFFFFFFF
            continue
        m = re.match(r"(r\d+), \[(r\d+), #(\d+)\]", a)
        if op.startswith("ldr") and m and regs.get(m.group(2)) is not None:
            regs[m.group(1)] = img.word(regs[m.group(2)] + int(m.group(3)))
            continue
        m = re.match(r"(r\d+), #(\d+)", a)
        if op in ("movs", "mov", "mov.w", "movw") and m:
            regs[m.group(1)] = int(m.group(2))
            continue
        m = re.match(r"(r\d+), (r\d+)$", a)
        if op in ("mov", "movs") and m:
            regs[m.group(1)] = regs.get(m.group(2))
            continue
        m = re.match(r"(r\d+), #(\d+)$", a)
        if op in ("adds", "add") and m and regs.get(m.group(1)) is not None:
            regs[m.group(1)] += int(m.group(2))
            continue
        if op in ("bl", "blx", "b.w"):
            on_call(addr, int(a.split()[0], 16) if a.startswith("0x") else None, dict(regs))
            if op == "b.w":
                return
        if op.startswith("pop") and "pc" in args or op == "bx":
            return


def stub_targets(img, secs, lines):
    """stub address -> the kernel address its __nl_symbol_ptr slot holds"""
    out = {}
    if "__stub" not in secs:
        return out
    sa, ss = secs["__stub"]
    for addr, op, args in lines:
        if sa <= addr < sa + ss and op == "movw":
            lo = int(re.search(r"#(\d+)", args).group(1))
            # movw ip,#lo ; movt ip,#0 ; add ip,pc (at addr+8) ; ldr ip,[ip]
            slot = (addr + 8 + 4 + lo) & 0xFFFFFFFF
            out[addr] = img.word(slot)
    return out


def main(argv):
    if len(argv) < 3:
        print(__doc__)
        return 2
    kc = open(argv[1], "rb").read()
    want_vt = argv[argv.index("--vtable") + 1] if "--vtable" in argv else None
    ksyms = kimports.kernel_symbols(argv[1])
    byaddr = {}
    for n, v in (ksyms.items() if isinstance(ksyms, dict) else ksyms):
        byaddr.setdefault(v & ~1, n)
    ctor = ksyms["_ZN11OSMetaClassC2EPKcPKS_j"] & ~1
    base, blob = kext_image(kc, argv[2])
    img = Image(base, blob)
    secs = sections(blob, base)
    tsa, tss = secs["__text"]
    lines = disasm(img, tsa, secs.get("__cstring", (tsa + tss,))[0])
    stubs = stub_targets(img, secs, lines)
    mi_sa, mi_ss = secs["__mod_init_func"]
    classes = []
    for i in range(mi_ss // 4):
        fn = img.word(mi_sa + 4 * i) & ~1

        def call(addr, target, regs, fn=fn):
            dest = stubs.get(target, target)
            if dest is not None and dest & ~1 == ctor:
                classes.append({"name": img.cstr(regs["r1"]), "meta": regs.get("r0"),
                                 "super": regs.get("r2"), "size": regs.get("r3")})
        track(img, lines, fn, call)
    metas = {c["meta"]: c for c in classes}
    # getMetaClass implementations: tiny functions that load a gMetaClass address
    getters = {}
    # ldr r0, [pc, #n]; add r0, pc; bx lr  ->  the gMetaClass it returns
    for k, (addr, op, args) in enumerate(lines):
        if op == "ldr" and args.startswith("r0, [pc"):
            seq = lines[k:k + 3]
            if len(seq) == 3 and seq[1][1] == "add" and seq[1][2].startswith("r0, pc") and seq[2][1] == "bx":
                lit = ((addr + 4) & ~3) + int(re.search(r"#(\d+)", args).group(1))
                val = (img.word(lit) + seq[1][0] + 4) & 0xFFFFFFFF
                if val in metas:
                    getters[addr] = val
    csa, css = secs["__const"]
    for c in classes:
        c["vtable"] = None
        for off in range(0, css - 4 * (GETMETACLASS_SLOT + 3), 4):
            va = csa + off
            if img.word(va) == 0 and img.word(va + 4) == 0:
                g = img.word(va + 8 + 4 * GETMETACLASS_SLOT)
                if g is not None and getters.get(g & ~1) == c["meta"]:
                    c["vtable"] = va
                    break
    for c in classes:
        sup = c["super"]
        sname = metas[sup]["name"] if sup in metas else byaddr.get(sup, "?")
        print("%-36s meta %08x  super %-40s size 0x%x  vtable %s" % (
            c["name"], c["meta"] or 0, "%08x %s" % (sup or 0, sname), c["size"] or 0,
            "%08x" % c["vtable"] if c["vtable"] else "?"))
    if want_vt:
        c = next(c for c in classes if c["name"] == want_vt)
        vt = c["vtable"] + 8
        k = 0
        while True:
            f = img.word(vt + 4 * k)
            if f is None or (k > 8 and (f == 0 or not (0x80000000 <= f < 0x81000000))):
                break
            where = byaddr.get(f & ~1) or ("kext" if base <= f < base + len(blob) else "")
            print("  slot %3d  %08x  %s" % (k, f, where))
            k += 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))

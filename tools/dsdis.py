#!/usr/bin/env python3
"""Disassemble code in the iOS 6 dyld_shared_cache_armv7, with names.

  dsdis.py CACHE IMAGE [FUNC ...]       the named functions (symbol names or hex addresses)
  dsdis.py CACHE IMAGE --all            the image's whole __text
  dsdis.py CACHE IMAGE --callers NAME   functions of IMAGE that reference NAME (a symbol, string or address)

Labels: the image's exported and local symbols (the cache's local-symbols
region). Annotations: branch and call targets (through stubs to the bound
symbol), movw/movt(+add pc) addresses with the string, symbol or pointer
there. Thumb is assumed for odd symbol values and for 'T' functions;
everything here (OpenGLES, GLEngine, libGFXShared) is Thumb.

Needs capstone (out/gpu-venv: pip install capstone). Read-only.
"""
import struct
import sys

import capstone
from capstone import arm as A

sys.path.insert(0, __import__('os').path.dirname(__file__))
import dsc  # noqa: E402


class Names:
    def __init__(self, c):
        self.c = c
        self.by_addr = {}
        self.by_name = {}
        h = c.b
        self.ls = None
        if struct.unpack_from('<I', h, 0x48)[0]:
            ls = struct.unpack_from('<I', h, 0x48)[0]
            f = struct.unpack_from('<6I', h, ls)
            self.ls = dict(nlist=ls + f[0], count=f[1], strings=ls + f[2], entries=ls + f[4], nentries=f[5])

    def add(self, addr, name):
        self.by_addr.setdefault(addr & ~1, name)
        self.by_name.setdefault(name, addr)

    def load_image(self, va, locals_too=True):
        c = self.c
        for kind, value, name in c.symtab(va):
            if kind == 'ext' and value:
                self.add(value, name)
        if locals_too and self.ls:
            hdr = c.off(va)
            for i in range(self.ls['nentries']):
                off, start, n = struct.unpack_from('<3I', c.b, self.ls['entries'] + 12 * i)
                if off != hdr:
                    continue
                for j in range(start, start + n):
                    strx, ntype, sect, _d, value = struct.unpack_from('<IBBhI', c.b, self.ls['nlist'] + 12 * j)
                    if ntype & 0xe0 or not value:
                        continue
                    name = c.b[self.ls['strings'] + strx:c.b.index(b'\0', self.ls['strings'] + strx)].decode('latin1')
                    self.add(value, name)
                break

    def load_all_exports(self):
        for va, _p in self.c.images:
            try:
                for kind, value, name in self.c.symtab(va):
                    if kind == 'ext' and value:
                        self.by_addr.setdefault(value & ~1, name)
            except (StopIteration, ValueError, SystemExit):
                pass


def sections(c, va):
    out = {}
    for cmd, p, _size in c.macho(va):
        if cmd != 0x1:
            continue
        nsects = struct.unpack_from('<I', c.b, p + 48)[0]
        for i in range(nsects):
            s = p + 56 + 68 * i
            sect = c.b[s:s + 16].rstrip(b'\0').decode()
            seg = c.b[s + 16:s + 32].rstrip(b'\0').decode()
            addr, size = struct.unpack_from('<II', c.b, s + 32)
            out[(seg, sect)] = (addr, size)
    return out


class Dis:
    def __init__(self, cache, image):
        self.c = dsc.Cache(cache)
        self.va, self.path = self.c.find(image)
        self.n = Names(self.c)
        self.n.load_all_exports()
        self.n.load_image(self.va)
        self.sec = sections(self.c, self.va)
        self.md = capstone.Cs(capstone.CS_ARCH_ARM, capstone.CS_MODE_THUMB)
        self.md.detail = True
        self.md.skipdata = True
        self.funcs = sorted(a for a in self.n.by_addr if self.in_text(a))

    def in_text(self, a):
        t = self.sec.get(('__TEXT', '__text'))
        return t and t[0] <= a < t[0] + t[1]

    def u32(self, a):
        try:
            return struct.unpack_from('<I', self.c.b, self.c.off(a))[0]
        except (ValueError, struct.error):
            return None

    def cstr(self, a):
        try:
            o = self.c.off(a)
        except ValueError:
            return None
        e = self.c.b.find(b'\0', o, o + 200)
        s = self.c.b[o:e]
        if e > o and all(32 <= ch < 127 or ch in (9, 10) for ch in s):
            return s.decode()
        return None

    def stub_target(self, a):
        """A __picsymbolstub4/__symbolstub: the pointer it loads, as a name."""
        code = self.c.b[self.c.off(a):self.c.off(a) + 16]
        for mode in (capstone.CS_MODE_ARM, capstone.CS_MODE_THUMB):
            md = capstone.Cs(capstone.CS_ARCH_ARM, mode)
            ins = list(md.disasm(code, a))
            if len(ins) >= 2 and ins[0].mnemonic == 'ldr' and 'pc' in ins[0].op_str:
                if ins[1].mnemonic == 'add' and len(ins) >= 3:     # ldr ip,[pc,#x]; add ip,pc,ip; ldr pc,[ip]
                    lit = self.u32(a + 8 + int(ins[0].op_str.split('#')[1].rstrip(']'), 0)) if '#' in ins[0].op_str else None
                    if lit is not None:
                        ptr = (ins[1].address + 8 + lit) & 0xffffffff
                        tgt = self.u32(ptr)
                        return self.name(tgt) if tgt else None
                break
        return None

    def name(self, a, exact=False):
        if a is None:
            return None
        nm = self.n.by_addr.get(a & ~1)
        if nm:
            return nm
        if exact:
            return None
        st = self.sec.get(('__TEXT', '__picsymbolstub4')) or self.sec.get(('__TEXT', '__symbolstub1'))
        if st and st[0] <= a < st[0] + st[1]:
            t = self.stub_target(a)
            return ('stub:' + t) if t else None
        return None

    def describe(self, a):
        parts = ['%08x' % a]
        nm = self.name(a)
        if nm:
            parts.append(nm)
        s = self.cstr(a)
        if s:
            parts.append(repr(s))
        else:
            v = self.u32(a)
            if v is not None:
                vn = self.name(v, exact=True)
                if vn:
                    parts.append('-> ' + vn)
                else:
                    vs = self.cstr(v)
                    if vs:
                        parts.append('-> ' + repr(vs))
                    elif v:
                        parts.append('= %08x' % v)
        return ' '.join(parts)

    def func_range(self, a):
        a &= ~1
        nxt = next((f for f in self.funcs if f > a), a + 0x400)
        return a, min(nxt, a + 0x4000)

    def disasm(self, start, end):
        out = []
        regs = {}
        code = self.c.b[self.c.off(start):self.c.off(start) + (end - start)]
        for i in self.md.disasm(code, start):
            note = ''
            if i.id == 0:   # skipdata bytes: no operands
                out.append('  %08x  %-8s %-27s' % (i.address, i.mnemonic, i.op_str))
                continue
            ops = i.operands
            mn = i.mnemonic
            if mn.startswith('movw') and len(ops) == 2 and ops[1].type == A.ARM_OP_IMM:
                regs[ops[0].reg] = ops[1].imm & 0xffff
            elif mn.startswith('movt') and len(ops) == 2 and ops[0].reg in regs:
                regs[ops[0].reg] = (regs[ops[0].reg] & 0xffff) | ((ops[1].imm & 0xffff) << 16)
            elif mn == 'add' and len(ops) == 2 and ops[1].type == A.ARM_OP_REG and ops[1].reg == A.ARM_REG_PC \
                    and ops[0].reg in regs:
                addr = (regs.pop(ops[0].reg) + i.address + 4) & 0xffffffff
                note = self.describe(addr)
            elif mn in ('bl', 'blx', 'b', 'b.w') or (mn.startswith('b') and len(ops) == 1 and ops[0].type == A.ARM_OP_IMM
                                                   and mn not in ('bic', 'bfi', 'bfc')):
                if ops and ops[0].type == A.ARM_OP_IMM:
                    nm = self.name(ops[0].imm)
                    if nm:
                        note = nm
            elif mn.startswith('ldr') and len(ops) == 2 and ops[1].type == A.ARM_OP_MEM and ops[1].mem.base == A.ARM_REG_PC:
                lit = ((i.address + 4) & ~3) + ops[1].mem.disp
                note = self.describe(lit)
            for o in ops:
                if o.type == A.ARM_OP_REG and o.reg in regs and not mn.startswith(('movw', 'movt')):
                    pass
            lab = self.n.by_addr.get(i.address)
            if lab:
                out.append('%s:' % lab)
            out.append('  %08x  %-8s %-28s%s' % (i.address, mn, i.op_str, ('; ' + note) if note else ''))
        return out

    def resolve(self, s):
        if s in self.n.by_name:
            return self.n.by_name[s]
        if '_' + s in self.n.by_name:
            return self.n.by_name['_' + s]
        return int(s, 16)


def main(argv):
    if len(argv) < 3:
        raise SystemExit(__doc__)
    d = Dis(argv[1], argv[2])
    print('# %s @ %08x' % (d.path, d.va))
    if len(argv) > 3 and argv[3] == '--all':
        t = d.sec[('__TEXT', '__text')]
        print('\n'.join(d.disasm(t[0], t[0] + t[1])))
    elif len(argv) > 4 and argv[3] == '--callers':
        want = argv[4]
        t = d.sec[('__TEXT', '__text')]
        lines = d.disasm(t[0], t[0] + t[1])
        cur = None
        hits = []
        for ln in lines:
            if ln.endswith(':') and not ln.startswith(' '):
                cur = ln[:-1]
            elif want in ln:
                hits.append('%s: %s' % (cur, ln.strip()))
        print('\n'.join(hits))
    else:
        for f in argv[3:]:
            a, e = d.func_range(d.resolve(f))
            print('\n'.join(d.disasm(a, e)))
            print()


if __name__ == '__main__':
    main(sys.argv)

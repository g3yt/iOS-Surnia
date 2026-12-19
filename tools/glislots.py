#!/usr/bin/env python3
"""Derive gpu/gli/slots.txt from iOS 6's OpenGLES (GPU plan step 4).

    glislots.py CACHE > gpu/gli/slots.txt

Every gl* entry point OpenGLES exports reads the current context record
from the thread's slot 30 (TPIDRURO + 0x78), loads the GLIContext at +0x10
and jumps through the dispatch at +0x14: ldr rX, [ctx, #0x14 + 4n]. This
disassembles each one (capstone; out/gpu-venv) and prints "n glName".
"""
import struct
import sys

import capstone
from capstone import arm as A

sys.path.insert(0, __import__('os').path.dirname(__file__))
import dsc  # noqa: E402


def main(argv):
    if len(argv) != 2:
        raise SystemExit(__doc__)
    c = dsc.Cache(argv[1])
    va, _ = c.find('OpenGLES.framework/OpenGLES')
    md = capstone.Cs(capstone.CS_ARCH_ARM, capstone.CS_MODE_THUMB)
    md.detail = True
    res, bad = {}, []
    for kind, a, n in c.symtab(va):
        if kind != 'ext' or not n.startswith('_gl'):
            continue
        ctx, slot = set(), None
        for i in md.disasm(c.b[c.off(a & ~1):c.off(a & ~1) + 400], a & ~1):
            ops = i.operands
            if i.mnemonic.startswith('ldr') and len(ops) == 2 and ops[1].type == A.ARM_OP_MEM:
                m = ops[1].mem
                if m.disp == 0x78 and m.index == 0:
                    ctx.add(ops[0].reg)
                    continue
                if m.base in ctx and m.disp >= 0x14 and m.index == 0:
                    slot = (m.disp - 0x14) // 4
                    break
            if i.mnemonic in ('mov', 'mov.w') and len(ops) == 2 and ops[1].type == A.ARM_OP_REG and ops[1].reg in ctx:
                ctx.add(ops[0].reg)
        if slot is None:
            bad.append(n)
        else:
            res[n[1:]] = slot
    print('# iOS 6.1.3 (10B329) OpenGLES: dispatch slot of each exported gl* entry point.')
    print('# Slot n is at EAGLContext private + 0x14 + 4n; derived by tools/glislots.py from the shared cache.')
    for n, s in sorted(res.items(), key=lambda x: (x[1], x[0])):
        print(s, n)
    if bad:
        print('unresolved: ' + ' '.join(bad), file=sys.stderr)


if __name__ == '__main__':
    main(sys.argv)

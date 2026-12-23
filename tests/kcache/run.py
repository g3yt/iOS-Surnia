"""run.py KERNELCACHE: the kernel's own cache set-up (do_cacheid) and its "clean the
whole cache instead?" question, in an emulator with this phone's cache sizes.
It must never choose the whole cache: that misses the Cortex-A53's L2, and
makes two cores wait for each other. Needs the unicorn package."""
import struct
import sys

from unicorn import UC_ARCH_ARM, UC_HOOK_CODE, UC_MODE_ARM, Uc
from unicorn.arm_const import UC_ARM_REG_CPSR, UC_ARM_REG_LR, UC_ARM_REG_PC, UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_SP

DO_CACHEID, BULK, REC, STACK, END = 0x8007DC64, 0x8007C378, 0x80318010, 0x90000000, 0x91000000
CLIDR, L1, L2 = 0x0A200023, 0x700FE01A, 0x703FE07A         # Cortex-A53: 32 KB 4-way, 512 KB 16-way, 64-byte lines

d = open(sys.argv[1], 'rb').read()
uc = Uc(UC_ARCH_ARM, UC_MODE_ARM)
o = 28
pages = set()
segs = []
for _ in range(struct.unpack_from('<I', d, 16)[0]):
    c, z = struct.unpack_from('<II', d, o)
    if c == 1:
        segs.append(struct.unpack_from('<4I', d, o + 24))
        va, vs = segs[-1][:2]
        pages |= set(range(va & ~0xfff, va + vs, 0x1000))
    o += z
for p in sorted(pages):
    uc.mem_map(p, 0x1000)
for va, vs, fo, fs in segs:
    uc.mem_write(va, d[fo:fo + fs])
uc.mem_map(STACK, 0x10000)
uc.mem_map(END, 0x1000)
level = [0]


def code(u, pc, size, _):
    """The CP15 veneers and the final log call, answered here."""
    lr = u.reg_read(UC_ARM_REG_LR)
    if pc == 0x80086780:
        u.reg_write(UC_ARM_REG_R0, CLIDR)
    elif pc == 0x80086798:
        level[0] = u.reg_read(UC_ARM_REG_R0)
    elif pc == 0x80086788:
        u.reg_write(UC_ARM_REG_R0, L2 if level[0] else L1)
    elif pc != 0x8001FF10:
        return
    u.reg_write(UC_ARM_REG_CPSR, u.reg_read(UC_ARM_REG_CPSR) & ~0x20 | (lr & 1) << 5)
    u.reg_write(UC_ARM_REG_PC, lr)


uc.hook_add(UC_HOOK_CODE, code)


def call(fn, a=0, b=0):
    uc.reg_write(UC_ARM_REG_SP, STACK + 0x8000)
    uc.reg_write(UC_ARM_REG_LR, END)
    uc.reg_write(UC_ARM_REG_R0, a)
    uc.reg_write(UC_ARM_REG_R1, b)
    uc.emu_start(fn, END, count=10000)
    assert uc.reg_read(UC_ARM_REG_PC) == END, hex(uc.reg_read(UC_ARM_REG_PC))
    return uc.reg_read(UC_ARM_REG_R0)


call(DO_CACHEID)
# The readers go through 0x8007de5c, which returns REC + 4: their +36 and +40 are these.
print('limits: %#x (0: none), %#x' % struct.unpack('<2I', uc.mem_read(REC + 40, 8)))
bad = [(a, n) for a in (0, 1, 2, 3, 4, 5, 6, 7, 17, 18) for n in (0, 4096, 8192, 0x7f000, 0x80000, 0x2c6000, 0x10000000)
       if call(BULK | 1, a, n)]
print('whole cache chosen for (memory type, size):', bad or 'never')
sys.exit(bool(bad))

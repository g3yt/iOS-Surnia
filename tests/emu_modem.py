#!/usr/bin/env python3
"""emu_modem.py SHIM.elf IMAGE.img: the shim's modem start (shim/src/modem.c) in an emulator (needs
the unicorn package), on the firmware container of a real image, against a stand-in for the modem's
registers. Checks the order of the steps and that every byte of the firmware ends up in its place."""
import re
import struct
import subprocess
import sys

from unicorn import Uc, UC_ARCH_ARM, UC_HOOK_CODE, UC_HOOK_INTR, UC_HOOK_MEM_READ, UC_HOOK_MEM_WRITE, UC_MODE_ARM
from unicorn.arm_const import (UC_ARM_REG_LR, UC_ARM_REG_PC, UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3,
                               UC_ARM_REG_SP)

elf_path, img_path = sys.argv[1:3]
elf, img = open(elf_path, "rb").read(), open(img_path, "rb").read()
sym = {}
for line in subprocess.run(["arm-none-eabi-nm", elf_path], capture_output=True, text=True, check=True).stdout.splitlines():
    p = line.split()
    if len(p) == 3:
        sym.setdefault(p[2], int(p[0], 16))

tail = max(m.start() for m in re.finditer(b"SRNPAYL1", img))
uc = Uc(UC_ARCH_ARM, UC_MODE_ARM)
uc.mem_map(0x80000000, 0x40000000)
phoff, n = struct.unpack_from("<I", elf, 28)[0], struct.unpack_from("<H", elf, 44)[0]
for i in range(n):
    t, off, va, _, fs, _ = struct.unpack_from("<6I", elf, phoff + 32 * i)
    if t == 1:
        uc.mem_write(va, elf[off:off + fs])
uc.mem_write(0x90000000, img)
uc.mem_write(0x86800000, b"\xee" * 0x5500000)       # what the memory held before
regs, log, lines, now = {}, [], [], [0]
for base in (0x04080000, 0x04020000, 0x01800000):
    uc.mem_map(base, 0x80000 if base == 0x01800000 else 0x1000)


def mmio(uc, access, a, size, v, _):
    v &= 0xFFFFFFFF
    log.append((a, v))
    def status(x):
        uc.mem_write(0x0402000C, struct.pack("<I", x))
    if a == 0x04080014 and not v & 3:                # released from reset, and running
        uc.mem_write(0x04020004, struct.pack("<I", 1))
        status(1)
        got = uc.mem_read(struct.unpack("<I", uc.mem_read(0x04020000, 4))[0], len(files["mba.mbn"]))
        assert bytes(got) == files["mba.mbn"], "mba.mbn is not where the register says"
        uc.mem_write(0x86800000, b"\xdd" * 0x5500000)    # "scribbled"
    if a == 0x04020008 and v == 1:
        at = struct.unpack("<I", uc.mem_read(0x04020010, 4))[0]
        status(3 if bytes(uc.mem_read(at, len(files["modem.mdt"]))) == files["modem.mdt"] else 0xFFFFFFFE)
    if a == 0x04020018 and v:
        status(4)


def ret(v=0):
    uc.reg_write(UC_ARM_REG_R0, v)
    uc.reg_write(UC_ARM_REG_PC, uc.reg_read(UC_ARM_REG_LR))


def cstr(a):
    return bytes(uc.mem_read(a, 200)).split(b"\0")[0].decode("latin1")


def code(uc, a, size, _):
    if a in (sym["udelay"], sym["mdelay"]):
        now[0] += uc.reg_read(UC_ARM_REG_R0) * (1 if a == sym["udelay"] else 1000)
        ret()
    elif a == sym["timer_us"]:
        uc.reg_write(UC_ARM_REG_R1, 0)
        ret(now[0])
    elif a == sym["pil_call"]:
        log.append(("tz", tuple(uc.reg_read(r) for r in (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3))))
        ret()
    elif a == sym["klog"]:
        sp = uc.reg_read(UC_ARM_REG_SP)
        args = [uc.reg_read(UC_ARM_REG_R2), uc.reg_read(UC_ARM_REG_R3), *struct.unpack("<4I", uc.mem_read(sp, 16))]
        def one(m):
            v = args.pop(0)
            return cstr(v) if m.group(2) == "s" else m.group(0) % v
        lines.append(re.sub(r"%([0-9]*)([sxud])", one, cstr(uc.reg_read(UC_ARM_REG_R1))).strip())
        ret()


files = {}
count = struct.unpack_from("<I", img, tail + 12)[0]
for i in range(count):
    e = tail + 32 + 48 * i
    name = img[e:e + 32].split(b"\0")[0].decode()
    off, size = struct.unpack_from("<II", img, e + 32)
    files[name] = img[tail + off:tail + off + size]

for base, size in ((0x04080000, 0x1000), (0x04020000, 0x1000), (0x01800000, 0x80000)):
    uc.hook_add(UC_HOOK_MEM_WRITE, mmio, begin=base, end=base + size - 1)
for f in ("udelay", "mdelay", "timer_us", "pil_call", "klog"):
    uc.hook_add(UC_HOOK_CODE, code, begin=sym[f], end=sym[f])
pl = 0x81000000
uc.mem_write(pl, struct.pack("<3I", 0x90000000 + tail, len(img) - tail, count))


def call(f):
    uc.reg_write(UC_ARM_REG_SP, 0x81100000)
    uc.reg_write(UC_ARM_REG_R0, pl)
    uc.reg_write(UC_ARM_REG_LR, 0x81200000)
    uc.emu_start(sym[f], 0x81200000)
    return struct.unpack("<i", struct.pack("<I", uc.reg_read(UC_ARM_REG_R0)))[0]


quick = "--no-crc" in sys.argv                       # 47 MB, a byte at a time, takes the emulator minutes
if not quick:
    assert call("modem_check") == 0, lines
rc = call("modem_start")
print("\n".join("  " + x for x in lines))
assert rc == 0
assert struct.unpack("<I", uc.mem_read(0xBFFFFFB4, 4))[0] == 0x314D444D

mdt = files["modem.mdt"]
ph, n = struct.unpack_from("<I", mdt, 28)[0], struct.unpack_from("<H", mdt, 44)[0]
total = 0
for i in range(n):
    t, _, _, pa, fs, ms, fl, _ = struct.unpack_from("<8I", mdt, ph + 32 * i)
    if t != 1 or not ms:
        continue
    at, want = pa - 0xC0000000 + 0x86800000, files.get(f"modem.b{i:02}", b"")
    assert len(want) == fs and bytes(uc.mem_read(at, fs)) == want, f"segment {i}"
    assert not any(uc.mem_read(at + fs, ms - fs)), f"segment {i} is not zeroed behind its data"
    total += ms
rmb = [(a & 0xFF, v) for a, v in log if a != "tz" and a >> 12 == 0x4020]
assert rmb == [(0, 0x8F000000), (0x18, 0), (0x10, 0x8F100000), (8, 1), (0x14, 0x86800000), (8, 2), (0x18, total)], rmb
assert [v[2] for a, v in log if a == "tz"] == [1, 0]
print("  Q6:", " ".join(f"{a & 0xFF:02x}={v:x}" for a, v in log if a != "tz" and a >> 12 == 0x4080))
print(f"modem start: {len(files) - 1} files in place, order as expected")

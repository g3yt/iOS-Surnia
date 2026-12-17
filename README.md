# surnia: iOS 6 (32-bit XNU) on the Moto E 2015 LTE

Target: Motorola Moto E 2nd gen 4G (**surnia**), Snapdragon 410 (MSM8916),
4× Cortex-A53 in AArch32, 1 GiB RAM, 540×960 panel, Qualcomm LK bootloader.
No other variant.

The approach combines two reference ports:

- **OnePlus 2** ([Maziek123/ios-xnu-combo](https://github.com/Maziek123/ios-xnu-combo)):
  the Qualcomm boot path, LK → shim.
- **Galaxy S3** ([square3ang/m0xnu](https://github.com/square3ang/m0xnu)):
  the 32-bit kernel strategy, Apple's stock ARMv7 kernelcache plus a hardware
  shim.

The reasoning, the verified hardware facts and the milestone plan are in
[docs/ANALYSIS.md](docs/ANALYSIS.md).

## Status

| Milestone | State |
|---|---|
| M1 boot shim: LK handoff, device tree, memory map, MDP5 splash discovery, screen console, persistent RAM log, keys, vibrator, fault reports | **Works on hardware** (2026-12-13): screen console, colours, vibrator, persistent log across reboot, reboot to fastboot. Results: [docs/MILESTONE-1.md](docs/MILESTONE-1.md#results-on-hardware-2026-12-13-xt1529-8-gb-p3-bl-8020) |
| M2 XNU loader (iOS 6.1.3 kernelcache, Apple device tree, boot_args) | **Written and host-tested; not yet run on the phone.** Loads the patched kernel, fills the Apple device tree and boot_args, switches the panel to 32 bpp, and jumps. A post-mortem on the next boot shows what the kernel printed. [docs/MILESTONE-2.md](docs/MILESTONE-2.md) |
| M3–M6 platform patches, storage + launchd, display/input → SpringBoard, Adreno 306 GL | planned |

There is no UART. Logs come out through three channels: the screen, a
persistent RAM log that the next boot shows, and the PMIC vibrator for status
codes. Later milestones add a raw log region on the microSD card and USB.

## Quick start

```
make test                              # host tests: FDT, memory map, framebuffer, console,
                                       # plog, payload, MDP selection, boot image tools
make check                             # ARM binary checks (header, no FP/NEON, format lint)
make bootimg STOCK=stock-boot.img      # needs your phone's own boot.img
fastboot boot out/surnia-shim-boot.img # never `fastboot flash`
```

Needs: `arm-none-eabi-gcc` (Homebrew), clang, Python 3, `fastboot`.

## Layout

| Path | What |
|---|---|
| `shim/src/start.S` | Entry: zImage-compatible header, HYP→SVC, cache/MMU off, self-relocation, vectors |
| `shim/src/main.c` | Boot sequence, key loop, previous-log viewer, fault reporter |
| `shim/src/fdt.c` | Bounds-checked device tree reader (downstream `/memory` carve-outs and mainline `/reserved-memory`) |
| `shim/src/memmap.c` | RAM/busy ranges; largest contiguous free block (XNU's future `physBase/memSize`) |
| `shim/src/mdp.c`, `mdp_pick.c` | MDP5 register snapshot (gated on the MDSS clocks); choose the scanout LK left running |
| `shim/src/fb.c`, `console.c`, `font8x8.c` | Pixel formats decoded from the MDP unpack pattern; calibration band; text console |
| `shim/src/plog.c`, `log.c` | Two-slot persistent RAM log; log fan-out |
| `shim/src/spmi.c`, `pmic.c` | SPMI arbiter v2 (writes whitelisted to PON reset type and vibrator), keys, watchdog, reboot |
| `shim/src/payload.c` | Payload container in the ramdisk slot; shim config |
| `tools/surnia_bootimg.py` | `info` / `pack`: boot image built around the stock image's QCDT or appended DTBs |
| `tools/mkpayload.py` | Payload container builder |
| `tools/img3.py` | IMG3 info/decrypt (keys checked against the file's KBAG), LZSS with Adler-32 check |
| `tools/kpatch.py`, `patches/` | Checked kernel patch lists (each original word verified before writing) |
| `tools/adt.py` | Apple device tree dump |
| `shim/src/macho.c`, `adt.c`, `xnu_prep.c`, `xnu.c` | M2: Mach-O loader, Apple device tree editor, placement/boot_args/post-mortem, handover |
| `tools/host/xnuplan.c` | Runs the M2 planning code on the real kernel, Apple DT and LK DTB |
| `tools/host/dtinfo.c` | Runs the shim's own DT and memory-map code on real stock DTBs |
| `tests/` | Host tests (C, under ASan/UBSan), tool tests, binary checks, fixtures |

## Sources and licences

Register addresses and sequences were taken from mainline Linux device trees
and drivers, and from Qualcomm's downstream LK, as hardware documentation.
No code was copied from them. The 8×8 font follows the public-domain
font8x8_basic glyphs. No Apple, Motorola or Qualcomm binaries are in this
repository; the iOS IPSW and your phone's boot image stay on your machine.

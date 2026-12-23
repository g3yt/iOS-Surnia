# Milestone 2: load the iOS 6.1.3 kernel from the shim

Target: the shim loads the patched iPhone4,1 10B329 kernelcache and Apple
device tree from the payload, builds boot_args, and jumps to the kernel. The
kernel turns on its own MMU and gets as far as its video console ("-v" boot).
Success is checked without UART: see "Seeing what the kernel did" below.

Nothing from Apple is committed. `fw/` (gitignored) holds everything below.

## Preparing the inputs (host, done once)

```sh
# keys: ipsw.me v4 API / The Apple Wiki "BrightonMaps 10B329 (iPhone4,1)"
python3 -I tools/img3.py decrypt fw/ipsw/kernelcache.release.n94 \
    --keys fw/keys-iPhone4,1-10B329.json --decompress -o fw/n94/kernelcache.macho
python3 -I tools/img3.py decrypt fw/ipsw/Firmware/all_flash/all_flash.n94ap.production/DeviceTree.n94ap.img3 \
    --keys fw/keys-iPhone4,1-10B329.json -o fw/n94/DeviceTree.n94ap.bin
python3 -I tools/kpatch.py patches/10B329-n94.kpatch fw/n94/kernelcache.macho -o fw/n94/kernelcache.patched
```

Verified results:

- **kernelcache:** 14053376 bytes after LZSS, Adler-32 verified, KBAG matched. It is `Darwin Kernel Version 13.0.0 … xnu-2107.7.55.2.2~1/RELEASE_ARM_S5L8940X`, a Mach-O for arm_v7 with 321 prelinked kexts and 4072 exported symbols.
- **DeviceTree:** 78520 bytes, KBAG matched, 101 nodes.
- **IMG3 detail:** DATA is encrypted in whole AES blocks that run into the tag's padding. Decrypting only `data_len` bytes corrupts the last block, and LZSS then comes out 26 bytes short. `img3.py` decrypts the padded body.

## Kernel layout (from the Mach-O)

| segment | vmaddr | vmsize |
|---|---|---|
| __TEXT | 0x80001000 | 0x2cf000 |
| __DATA | 0x802d0000 | 0x6e000 |
| __KLD | 0x8033e000 | 0x2000 |
| __LINKEDIT | 0x80340000 | 0x53db4 |
| __PRELINK_TEXT | 0x80394000 | 0x990000 |
| __PRELINK_INFO | 0x80d24000 | 0x84000 |

The entry point (LC_UNIXTHREAD pc) is `0x800860c8`, in ARM mode. Kernel-wide, virtBase is `0x80000000`. Each segment is loaded at `physBase + (vmaddr - 0x80000000)`. The last segment ends at `0x80da8000`, so the image spans 0xda8000 bytes (about 13.7 MiB) from physBase.

## Entry contract (read from the disassembly of `_start`)

- **Entry state:** `r0` = *physical* address of boot_args; `r1` = 0 (cold boot; nonzero takes the warm or secondary path). SVC mode, MMU and caches off. The kernel masks IRQ/FIQ itself.
- **boot_args reads:** `+0x4` virtBase, `+0x8` physBase, `+0xC` memSize, `+0x10` topOfKernelData. The rest of the layout (iOS 4–6 ARM, Revision 1): `+0x0` u16 Revision, u16 Version; `+0x14` Boot_Video {baseAddr (physical), display, rowBytes, width, height, depth}; `+0x2C` machineType; `+0x30` deviceTreeP (*virtual*); `+0x34` deviceTreeLength; `+0x38` CommandLine[256]. TODO(M2): confirm the Version value the kernel accepts by tracing `PE_init_platform` (start from the xrefs to `_PE_parse_boot_argn`, `0x8027906c`).
- **Translation tables:** the kernel builds them at **topOfKernelData**. It zeroes 40 KiB there: an L1 table at +0, an L2 table at +0x8000 for a sub-1 MiB tail, and an L2 for the high vectors at +0x9000. TTBR0 = TTBR1 = top | 0x4A, and TTBCR = 2. topOfKernelData must therefore be 16 KiB aligned, with 40 KiB of free RAM above it.
- **Mappings:** the 1 MiB section holding the entry code is identity-mapped. Then `[virtBase, virtBase+memSize)` is mapped to `[physBase, …)` in 1 MiB sections, so physBase must be 1 MiB aligned. SCTLR is then set to M|C|Z|I|V(high vectors)|SW|U|XP, and CPACR enables cp10/cp11.
- **The kernel does not support holes in RAM:** memory from physBase to physBase+memSize must belong to it entirely.

### Surnia-specific constraint: identity map vs. kernel window

On iPhone, DRAM is at `0x40000000` and the kernel window at `0x80000000`, so they never overlap. Surnia's DRAM starts at `0x80000000`. If the entry code's physical section lies inside `[0x80000000, 0x80000000+memSize)`, the linear mapping overwrites the identity entry. The next instruction fetch after the MMU turns on then reads the wrong physical page. Therefore:

    physBase >= 0x80000000 + memSize        (or physBase == virtBase, not possible here)

Free RAM, read from surnia's stock device trees with `out/dtinfo` (the shim's own parser), where LK fills `/memory` at boot:

| range | size | memSize allowed |
|---|---|---|
| 0x8C300000–0xAEF00000 | 556 MiB | ≤ 195 MiB (window would hit the entry) |
| 0xAF100000–0xBFF00000 | 270 MiB | **270 MiB** (whole range) |

On hardware, LK reports RAM as two touching 512 MiB banks (0x80000000, 0xA0000000). The shim merges them, so the table above holds. The shim is entered in SVC mode, as the kernel requires (see the M1 results).

The M2 choice is physBase = `0xAF100000`, memSize = `0x10E00000`. This sits below the persistent log at `0xBFF00000`. 270 MiB is more than the iPhone 3GS (256 MiB) ran iOS 6 with. (Since 2026-12-23: 510 MiB from 0xA0000000, docs/FULL-IOS.md "Twice the memory".)

## Cortex-A9 → Cortex-A53 incompatibilities found so far

| address | what | status |
|---|---|---|
| 0x8008636c–7c | ACTLR read-modify-write (A9 SMP/FW bits) | NOP'd (patch list) |
| 0x80086384–a0 | A9 power control `c15,c0,0` / diagnostic `c15,c0,1` | NOP'd: UNDEFINED on A53, before the MMU is on |
| 0x80086330 | D-cache clean by set/way with A9 geometry (32 B lines, 256 sets) | harmless on A53: it covers its 64 B / 128-set L1 twice. L2 is not cleaned, but the kernel writes tables with the D-cache off |
| SCTLR bit 10 (SW) | SWP enable; RES0 on ARMv8 | written but ignored. No ARM-mode SWP found (the 289 raw matches are Thumb-2 false positives) |
| 0x8007d9f8 / 0x8007da00 | `c15,c0,1` bit clear (CPU power-down path) | TODO(M3) |
| 0x80091e1c–0x80091f10 | `c15,c12,0–3` save/restore (A9 performance block) | TODO(M3) |
| 0x80a8b694, 0x80b5d694 | `c15,c2,4` in two prelinked kexts | TODO(M3): identify the kexts; likely the other SoCs' platform kexts, never matched |

## Apple device tree: what the loader must fill (iBoot's job)

These come from `tools/adt.py dump fw/n94/DeviceTree.n94ap.bin --values`:

- **`/chosen/memory-map`:** 16 placeholder properties `MemoryMapReserved-0..15` (8 bytes each). The loader renames them in place to `Kernel-__TEXT`, `Kernel-__DATA`, …, `DeviceTree`, `BootArgs`, and fills in {paddr, size}.
- **`/cpus/cpu0`:** `timebase-frequency` = 19200000 (the A53 architected timer, CNTFRQ). `clock-frequency`, `bus-frequency`, `peripheral-frequency` and `fixed-frequency` are 0 in the image and need values.
- **`/chosen`:** `debug-enabled`, `board-id`, `chip-id`, `unique-chip-id`, `die-id`, `random-seed` and `firmware-version` are all zero. Write non-secret constants. `random-seed` must come from real entropy, such as CNTVCT jitter plus the PMIC.
- The DT is passed by virtual address (`deviceTreeP = va(phys)`) and placed after the kernel, below topOfKernelData.

## Seeing what the kernel did (no UART)

1. **Video console:** set boot-args `-v` and Boot_Video = a 32 bpp buffer the shim programs into an MDP pipe (XRGB8888, 540×960). XNU's video console then draws the kernel log on screen once `PE_init_platform(TRUE)` runs.
2. **Post-mortem:** before jumping, the shim arms the APSS watchdog. If the kernel hangs, the watchdog resets the phone, and DRAM is retained. The next shim boot scans the old kernel window for XNU's `msgbuf` (magic `0x063061`) and shows the kernel's own printf output from the previous boot on screen. It then stores a copy in the persistent log.

## Implementation

| Piece | Where | Tested |
|---|---|---|
| Mach-O segments + LC_UNIXTHREAD entry | `shim/src/macho.c` | host (synthetic + malformed), and the real kernelcache via `out/xnuplan` |
| Apple DT editor: find, set, rename, placeholder bit | `shim/src/adt.c` | host; on the real DeviceTree via `xnuplan`, cross-checked with `tools/adt.py` |
| Placement (identity-map rule), boot_args, DT fixups | `shim/src/xnu_prep.c` | host. `xnuplan` on the real inputs gives physBase 0xAF100000, memSize 270 MiB, top 0xAFEC0000, deviceTreeP 0x80DA8000, 0 failed edits |
| Post-mortem: L1 marker check, msgbuf recovery | `shim/src/xnu_prep.c` | host (ring wrap, decoy headers) |
| Copy to RAM, XRGB8888 switch, watchdog, GIC off, timers off, jump | `shim/src/xnu.c`, `xnu_jump` in `start.S` | builds and disassembles as intended. **Not yet run on the phone** |

Run `make xnuplan && out/xnuplan fw/n94/kernelcache.patched fw/n94/DeviceTree.n94ap.bin fw/stock-boot/dtbs/0231000.dtb`
to see the plan the shim will compute on the phone.

### What the shim does with a kernel in the payload

1. **Normal shim start:** report, display and previous log, as in M1.
2. **Post-mortem:** if the last boot handed over to the kernel, it shows whether `_start` ran. The 16 KiB at topOfKernelData was filled with `0xA5A5A5A5` before the jump; the kernel replaces it with its L1 table. It then shows the kernel's msgbuf text (the kernel's own printf output, including any panic). In that case there is **no** automatic jump: hold Power to boot the kernel again.
3. **Countdown:** otherwise there is a `xnu_wait` countdown (5 s) in the status line. Any key cancels it; holding Power later boots the kernel.
4. **Loading:** the shim copies the segments, the device tree and boot_args. It moves the panel to a 32 bpp buffer at 0x83400000 (inside the cont_splash carve-out). The calibration bars are redrawn, so the screen should look the same.
5. **Handover:** it writes the kernel-run record (last 4 KiB of the persistent RAM region), arms the watchdog (`watchdog`, 30 s), switches the PMIC to warm reset, quiesces the GIC and the timers, buzzes twice, and jumps.

## Test procedure

```sh
make xnu-inputs IPSW=~/Downloads/iPhone4,1_6.1.3_10B329_Restore.ipsw KEYS=fw/keys-iPhone4,1-10B329.json
make bootimg STOCK=<stock boot.img> KERNEL=fw/n94/kernelcache.patched DEVTREE=fw/n94/DeviceTree.n94ap.bin
fastboot boot out/surnia-shim-boot.img
```

The image is about 18 MiB. Nothing is flashed.

1. **Watch the jump:** let the countdown run out. You should feel two short buzzes, which means it is jumping to the kernel. Film the screen from that point on.
2. **What can happen next:**
   - **Text appears on screen:** that is XNU's verbose console. This is the M2 goal.
   - **The screen freezes on the shim's last lines:** the kernel is running or stuck without drawing. After about 30 s the watchdog resets the phone, which should come back in fastboot (the shim's restart cookie).
   - **Nothing resets after a minute:** the watchdog did not bite. Hold Power for about 10 s, then get back to fastboot (Power + Vol−).
   - **The phone boots Android instead of fastboot:** the post-mortem is lost, because Android reuses that RAM. Please report it.
3. **Read the post-mortem:** `fastboot boot out/surnia-shim-boot.img` again. The shim shows "== kernel run from boot #N ==" with the L1 result and the recovered kernel log. Film or photograph it; tapping Power on the next boot pages through the full log.

Vibration codes added by M2: **2 short** = handing over to the kernel. **3 long** after "loading iOS kernel" = the kernel could not be placed or loaded (the reason is on screen).

### Expected first result

The kernel's own entry code should run: L1 sections should show in the post-mortem. Beyond that, the kernel's platform code still expects the S5L8940X:

- the AIC interrupt controller and timers under `/arm-io` (ranges 0x30000000–0x40000000)
- the CPU1 start path
- the c15 accesses listed above

Expect the first run to fault or hang there. The msgbuf should name where, and that is milestone 3's starting point.

## Hardware runs

**Run 1 (2026-12-13, shim m2-20261213-0116).** The loader worked up to the copy:

- The merged RAM banks gave "free 8c300000+22c00000 556M".
- All 4 payload entries passed CRC, and the countdown ran.
- The shim printed "kernel: entry 800860c8 vm 80001000-80da8000", "phys af100000 mem 270M" and "entry af1860c8 top afec0000", matching `xnuplan` exactly.

The shim then took a **data abort at 0x8001087c** with DFSR 0x801 (alignment fault, write) and DFAR 0xafea7d8d. `__PRELINK_INFO`'s file data is 0x83d8d bytes, so its zero fill started at an odd address, and `fill_phys` stored words there. With the MMU off, every data access is Strongly-ordered, so unaligned word accesses fault. The kernel never ran.

Fix:
- `k_copy32` / `k_fill32` (shim/src/lib.c) do unaligned heads and tails in bytes.
- In host builds they check every word access themselves, because UBSan skips volatile accesses.
- A mutation test confirmed the new tests fail on the old code.

**Run 2 (shim m2-20261213-0124).** The whole loader ran on hardware:

- "6 segments copied in 583ms" (14 MB, MMU off).
- "fb XRGB8888 @83400000": the colour bars survived the pipe switch.
- "devicetree: 0 edits failed", "bootargs \"-v\"", "watchdog resets in 30s", "jumping to af1860c8".

Then nothing changed on screen and **the watchdog never reset the phone**. The user had to force a power-off (Power + Vol+), which also cleared DRAM, so no post-mortem was possible. Unknown: whether the hang was in the last handoff steps (GIC, cache clean by set/way) or in the kernel.

Changes for run 3:
- **Power-key warm reset.** At start the shim logs Motorola's KPDPWR S2 setting, then programs holding Power for 6.72 s + 2 s as a PMIC **warm** reset. The PMIC does this by itself, so it works with the CPU or the bus hung. DRAM is kept, and LK goes to fastboot through the shim's IMEM cookie.
- **Handoff breadcrumbs.** The record's `step` field is written after each handoff step, and by `xnu_jump` after the cache clean. The post-mortem prints "handoff reached: …".
- **Watchdog self-test image** (`out/surnia-wdt-test.img`, `payload/config-wdt-test`). It arms the watchdog for 10 s and spins, the way a hung kernel would. The next boot says whether it bit.

**Run 3a: watchdog self-test (`out/surnia-wdt-test.img`, wdt_test=10).** The phone froze at the bite and did not reset. The shim's own "did NOT bite" fallback (at 25 s, driven by the arch timer) never printed, so the CPU itself stopped executing: the bite or bark is taken by the secure side, which does not reset or return. Holding Power alone for ~9 s (the shim's PMIC KPDPWR S2 warm reset) brought the phone back to fastboot.

Consequences:
- The default `watchdog` is now **0**. A bite would freeze a kernel that is still running.
- Recovery after a kernel hang is the power-key warm reset. It keeps DRAM, so the next shim boot can still run the post-mortem.

**Run 4 (shim m2-20261213-0136, watchdog off).** The kernel hung again with nothing on screen. The power-key warm reset worked, and the post-mortem on the next boot read:

- `pwr reset was s1 14 s2 7 type 8 en 80`: Motorola's own KPDPWR S2 was 6.72 s + 2 s with type 8 (DVDD hard reset in qpnp-power-on.h, which clears DRAM). The shim now sets type 1 (warm).
- `handoff reached: in kernel (6/6)`: the shim finished its part.
- `L1: 271 sections 1 tables`: exactly what `_start` writes with the MMU off (1 identity section, 270 RAM sections and the 0xFFF00000 vector-page table). So `_start` ran at least to 0x800862d4.
- `msgbuf af3e8ef8: 0/4096 bytes`. This is not conclusive: once the MMU is on, the kernel's stores sit in the write-back data cache, and a warm reset discards them.

Static reading of `arm_init` (0x802b7768) found the A9-only `mrc/mcr p15,0,c15,c0,1` at 0x8007d9f8, in the function `arm_init` calls unconditionally at 0x802b7a20. That function runs before `PE_init_platform(TRUE)` brings up the console, and the access is skipped only with the boot-arg `pld=0`. On the A53 it is UNDEFINED: an undefined-instruction exception, then a panic with no console. Patched to NOPs in 10B329-n94.kpatch.

To see past the MMU-on point, there is now a **debug kernel** (`patches/10B329-n94-uncached.kpatch`, `out/surnia-kdebug.img`):
- `_start`'s templates map RAM Normal Non-cacheable and non-shareable, with non-cacheable table walks. Every store lands in DRAM.
- The post-mortem compares `__DATA` in RAM with the kernel file (`xnu_pm_diff`). It reports:
  - changed words and pages;
  - the stack area (the longest zero run in the file's `__DATA`: 0x802d2824–0x802da1d0, holding the boot stack at 0x802d7000 and the exception stacks) and its deepest write;
  - the code pointers stored there, lowest address first;
  - any new readable text (panic strings, log buffers).

**Run 5 (debug kernel, `out/surnia-kdebug.img`).** No change on screen after 2 minutes. After the power-key reset, the post-mortem read:
- `__DATA: 515 words changed, 12 pages`, deepest stack write 0x802d66e8, 79 code pointers (73 on stacks);
- new text at 0x8031e920: **`panic(cpu 0 caller 0x802794df): pe_identify_machine: Epoch Mismatch`**, followed by the kernel's "Debugger message: panic", "OS version: Not set yet" and "Kernel version: Darwin Kernel Version 13.0.0: Wed Feb 13 21:37:19 PST 2013; root:xnu-2107.7.55.2.2~1/RELEASE_ARM_S5L8940X".

So the kernel's code ran past the MMU switch, through `arm_init`, into `PE_init_platform(FALSE)`. `pe_identify_machine` (0x802794c0) does `ldrh r0,[boot_args,#2]; cmp r0,#18` and panics otherwise; the shim was passing Version 2. It now passes 18 (`XNU_BOOTARGS_EPOCH`). The uncached debug kernel plus `xnu_pm_diff` is how this was found: the panic text only reached DRAM because of the non-cacheable mapping.

**Run 6 (debug kernel, boot_args Version 18).** The epoch check passed. The kernel then took an abort:
- **`panic(cpu 0 caller 0x8008aff0): "sleh_abort at interrupt context"`**. `sleh_abort` (0x8008af8c) panics when `ml_at_interrupt_context()` is true.
- `__DATA: 569 words changed, 17 pages`, deepest stack write 0x802d6a44, 72 code pointers (61 on stacks).
- Also new: the kernel UUID 929B1122-5681-3185-988E-29E95B0FF170.

The deepest stack entries are the panic/printf machinery, and the 32-entry list did not reach the abort frame. The post-mortem now finds the kernel's 0x170-byte exception frames by their signature (saved sp == frame + 0x170, valid cpsr mode) and prints them last:
- pc, lr, FAR, FSR, cpsr, r0–r12;
- the code pointers just above each frame (the interrupted call chain).
The pointer list is cut to 16 entries.

**Run 7 (debug kernel, exception-frame decoder).** The frame at 0x802d6dd0 read:
- pc 0x8027ac58, lr 0x8027ab68, cpsr 0x600000d3 (ARM, SVC);
- **FSR 0xc06**: write, FS 0b10110 = asynchronous external abort, so FAR 0x7be99c8e is not valid;
- r0 0x405, r1 0xc0000000, r4 = r6 = 0x8031d5a0.

0x8027ac14 is the Samsung UART init behind `serial_init` (0x8027a8cc, called by `PE_init_kprintf` at 0x8027a79c). It mapped `/arm-io/uart0`'s reg at 0xc0000000 and wrote ULCON = 3 and UCON = 0x405. Nothing on MSM8916 decodes that physical address, so the write got a bus error.

Fix (kpatch): `serial_init` always takes its existing "no SoC base" exit (0x8027a9a0 `beq` → `b`). It returns 0, and `PE_init_kprintf` falls back to the console. Removing the uart nodes would instead reach `strcmp(NULL, …)` at 0x8027aadc, because `serial_init` has no not-found exit.

The remaining S5L8940X hardware (AIC, timers, the IOKit drivers under /arm-io) is expected to fail the same way. That is M3.

**Run 8 (debug kernel, serial_init patched).** The kernel got past `PE_init_kprintf`. Two exception frames:
- **Oldest:** pc 0x8027a2da (Thumb), lr 0x800778db, **FAR 0xc0000000, FSR 0x007** (translation fault, read). The chain runs through `arm_init` (0x802b7a14).
- **Nested:** pc 0x8027a4f0, FSR 0x807 (write) to the same 0xc0000000, from the panic path.

0x8027a22c, called from `arm_init` at 0x802b7a10, looks up **`/pram`**, maps its `reg` with `ml_io_map` and reads the header magic. N94's tree ships `/pram reg = <0 0>` for iBoot to fill in. `ml_io_map(0, 0)` hands back 0xc0000000 with nothing mapped, so the read faults. The panic path then writes its log into pram and faults again.

Fix: `xnu_plan` reserves 1 MiB of panic RAM at the top of the chosen range. That puts it outside the kernel's memory (memSize 269 MiB) and directly below the shim's log: 0xBFE00000 on surnia. `xnu_fix_dt` writes it into `/pram reg`, and staging zeroes it. The record (version 2) carries its location, and the post-mortem prints any text the kernel left there. The kernel maps pram uncached, so this should work with the normal (cached) kernel too.

**Run 9 (/pram reserved; normal cached kernel, judging by the post-mortem).** **The kernel's own video console drew on the Moto E's screen** (photo IMG_8295):
- `panic(cpu 0 caller 0x8008aff0): "sleh_abort at interrupt context"`, "Debugger message: panic", "OS version: Not set yet", the Darwin 13.0.0 / xnu-2107.7.55.2.2~1 version, "iBoot version:", "secure boot?: NO", "Paniclog version: 1";
- then the same again from a nested abort, "Dumping thread state and stacks", and **"panic: We are hanging here..."**.

The post-mortem showed only 329 changed words, no frames, and an empty pram. That is what the cached kernel leaves (its stack and panic buffer never left the cache), so the abort location is still unknown.

Two facts from the disassembly:
- `ml_at_interrupt_context()` (0x80086c7c) is "sp within cpu_data->intstack_top - 16 KiB". `arm_init` runs on that stack, so every early abort produces this short panic without registers.
- The pram setup (0x8027a22c) handles a zeroed region: it writes a new header, and the 'OOPS' check fails cleanly.

The shim now prints the kernel's payload CRC before staging (normal c11d1da4, debug ce8c1728), so a video shows which image ran.

**Run 10 (debug kernel, crc ce8c1728).** The post-mortem was identical to run 9: 329 words changed, deepest stack write 0x802d6dbc, no panic text in `__DATA`, no frames on the boot stacks, nothing in pram. So run 9 was the debug kernel too. The kernel printed its panic on screen, but neither the panic text nor the fault frame was where runs 6–8 had them.

`PESavePanicInfo` (0x8027a49c) copies the log into pram as plain text after an 'OOPS' header, so the empty pram means it never got that far, or the data was lost. The likely reason is that the kernel now runs further, on stacks and buffers it allocated itself, outside `__DATA`.

Changes:
- `xnu_stage` zeroes the kernel's whole memory before copying (RAM survives warm resets, so this keeps earlier runs out of the search).
- The post-mortem searches all of the kernel's RAM (`xnu_pm_scan`) for exception frames (same 0x170 signature) and for "panic(" text at any byte alignment. It also reports pram's raw state: bytes set, first offset, and the header words.

**Run 11 (debug kernel, cold power-on then one warm reset).** The same panic appeared on the kernel console, and "269M zeroed in 1166ms". The video ended while the whole-RAM search was still running. That search used `ld_le32` (four uncached byte loads per word) twice per word, roughly 540 M bus accesses. It now does one aligned word load per word: the word is tested as a frame's saved-sp slot (`v == va + 0x13C`), and only words containing a 'p' get the byte-wise "panic(" check. The status bar shows the search's progress.

**Run 12 (debug kernel).** The whole-RAM search took 9254 ms and found 0 frames and 1 "panic(" text. That text was the kernel's own format string at 0x80287af2 ("panic(cpu %d caller 0x%lx):"), loaded unchanged from the file; the search now skips matches that equal the kernel file's bytes. pram had 1827 bytes set, header `4f4f5053 90be5493 3d3bb0f0 75e18d46`. So `PESavePanicInfo` did write the log: 'OOPS', a checksum, then the text packed with XNU's `packA` (8 characters in 7 bytes; the first 7 bytes decode to "panic(cp"). The post-mortem now unpacks it (`xnu_unpack7`), prints its key lines (panic, backtrace, pc/lr), and a Power tap opens it in the pager.

**Run 13.** The pager showed the decoded log (PANIC 1/1), but only through "Paniclog version: 1", about 250 of the roughly 2,000 characters that 1827 packed bytes hold. The decoder had stopped at the first NUL. It now decodes up to the last nonzero byte (`xnu_unpack7_all`), marks each NUL run with "~~", reports the offset of the first NUL, and adds 128 raw bytes from that point to the pager in case the data after it isn't packed text.

**Run 14.** The fully decoded pram holds only the panic header (packed text ends at +0x104). Later pram regions are other binary records, not log text, so the backtrace isn't there. The whole-RAM search again found no exception frame. A likely reason: the uncached patch covers only the boot-time section map, so stacks the kernel allocates later are cacheable and their dirty lines are lost at the warm reset.

So the kernel now reports the fault itself. At 0x8008afe0, sleh_abort's "at interrupt context" panic branches to 9 instructions in the zero padding at 0x802b4df0. They call panic("sleh_abort pc %x far %x fsr %x lr %x") with values from the saved state (r5) and FSR (r8). This is in the main patch list, so both kernels have it.

**Run 15 (debug kernel, crc 49c5a622 = zlib crc32 of the file).** The fault report printed "sleh_abort pc 80087968 far 73e99c8e fsr c06 lr 8008afd4". FSR 0xc06 means status 0x16, an asynchronous external abort, on a write. 0x80087964 is `cpsie a; bx lr`, called by sleh_abort itself at 0x8008afd0. So a fault entered sleh_abort, sleh_abort unmasked async aborts, and an external abort that was already pending fired inside the handler. FAR is not valid for this type. The pending abort comes from an earlier write to a physical address that MSM8916 doesn't decode, most likely an S5L8940X peripheral mapped from the device tree.

Changes: the debug kernel NOPs that call, so the report shows the fault that entered sleh_abort, and the report now adds the fault's cpsr and the abort type.

**Run 16 (debug kernel, async aborts kept masked inside sleh_abort).** The report: "sleh_abort pc 80087cbc far 73e99c8e fsr c06 lr 8007dab8 cpsr 200000d3 type 4". That is the async external abort itself, now reported first. It was taken in SVC mode with A unmasked (the first thread's CPSR leaves A clear), at the first `ldm` of `bcopy` (0x80087c60), called from 0x8007dab4.

That caller is the sleep/CPU-start setup function (0x8007d8e0, the one holding the A9 c15 access patched at 0x8007d9f8). It runs `io = ml_io_map(kvtophys(gPhysBase), 0x1000)`, saves `io` at 0x80327e20, then `bcopy(0x80082000, io, 0x90)`: the S5L8940X reset stub copied to the bottom of DRAM. (0x80328e7c is gPhysBase: `bcopy_phys` subtracts it when turning a PA into a VA. 0x8007a13c is kvtophys: ATS1CPR, then a pmap walk.) On the iPhone VA == PA == 0x80000000, so this is DRAM base. Here gPhysBase is 0xAF100000, which as a VA is likely unmapped, so kvtophys probably returns 0 and the stub would be written to PA 0. But the abort was taken before the copy's first store, so the bad write may be earlier.

The fault report now adds the fault's r0, r1 and sp, plus the PAs that r0 and sp translate to (ATS1CPR/PAR; bit 0 set = no mapping). For this fault, r0 is bcopy's destination.

**Run 17 (debug kernel).** The report: "abort pc 80087cbc far 73e19c8e fsr c06 lr 8007dab8 cpsr 200000d3 r0 c02fb040 (pa 290) r1 80082040 sp 802d6f38 (pa af3d62d4)". bcopy's destination translates to physical page 0 (PAR 0x290, bit 0 clear). Both pointers had advanced by 0x40, so 64 bytes had been stored to PA 0 when the abort was taken at the loop head. Confirmed: kvtophys(gPhysBase) = 0, and the reset stub was written to PA 0.

Fix (main list): NOP the kvtophys call at 0x8007da80, so the stub goes to gPhysBase itself, the page below the image, as on the iPhone where VA == PA there. CPU1 start and wake through the MSM8916 secure monitor are TODO(M3).

**Run 18 (debug kernel, crc c7ef1c67).** The reset-stub fault is gone. The next report: "abort pc 80086b20 far 73e9bc8e fsr c06 lr 80279cfb cpsr 600000f3 r0 0 (pa b) r1 802ec818 sp 802d6f3c". It's an async external abort, taken in ml_init_timebase (0x80086afc) right after the PE timer setup (0x80279c66) had stored to the S5L8940X timer block at [0x8033d950]+0x2014/0x2010/0x2018. That setup runs when arm-io is "s5l894Xx-io". The ops table it registers (0x802ec818) reads and writes the same block.

Fix (main list): the timebase now uses the A53 virtual generic timer. get_timebase is CNTVCT plus the per-CPU offset, get/set_decrementer use CNTV_TVAL, and init sets CNTV_TVAL = 0x7fffffff and CNTV_CTL = ENABLE|IMASK, with the three S5L stores removed. The decrementer interrupt stays masked until there's a GIC driver (M3). Expect the first timed wait to hang rather than panic.

**Run 19 (debug kernel, crc 7322163d).** Past the timer setup and into VM/zone initialisation: the post-mortem found "vm page queue local" in `__DATA`. The panic: "a freed zone element has been modified: expected 0x81160118 but found 0, bits changed 0x81160118, at offset 0 of 140 in zone: zones". A free element's next pointer read back as 0.

The debug kernel maps the boot sections (all kernel RAM) Normal Non-cacheable, but pmap's own later mappings of the same pages (copy windows, pmap_zero_page, kmem) are cacheable. Mismatched-attribute aliases aren't coherent, so a write through one can be missed by a read through the other. The normal kernel (crc d21beeb5) has every fix except the uncached patches, so run 20 uses it to tell a debug-only artifact from a real fault.

**Run 20 (normal kernel, crc d21beeb5).** "lck_mtx_lock(): mutex (0x81160b88): 0x00000000". The normal kernel shows the same symptom as the debug kernel: zone-of-zones memory around 0x8116xxxx reads back as 0, i.e. the shim's zero-fill. So it is not a debug-kernel artefact. Ruled out:
- the shim's hand-off: the D-cache stays off in the shim, and the clean+invalidate is CLIDR-driven over all levels;
- the kernel's cache code: its pure set/way invalidate (0x80086054) is only on the secondary-CPU/resume entries 0x80086000/0x80086010; there's no DCIMVAC in the core kernel.

arm_vm_init (0x8007eba4) treats topOfKernelData as physical and copies the boot L1 from top to top+0x4000. Its globals: gVirtBase 0x80328e44, gPhysBase 0x80328e7c, mem_size 0x80328e84/88.

New tool: config `peek=`/`peek2..4` (hex). For each VA, the post-mortem walks both L1s (top and top+0x4000), dumps 32 bytes at the mapped PA, and dumps the linear PA (va - virtBase + physBase). If they differ, or DRAM holds data the kernel read as 0, there's a mapping or VA/PA mix-up. The debug image carries peeks for 0x81160b80, 0x81160100 and 0x81160000 (payload/config-peek).

**Run 21 (debug kernel, peeks).** "lck_mtx_lock(): mutex (0x81160F5C): 0x00000000". The peek output was mostly hidden behind the kernel's panic text, but the visible parts show that both L1 tables (top and top+0x4000) map 0x8116xxxx as a Normal-NC section (l1e 0xB020141x) to linear PA 0xB0260000, and that DRAM there is all zero. The mapping is right, and in the debug kernel writes through it go straight to DRAM. So either the kernel zeroed this memory after initialising it (memory handed out twice, or an overrun), or the writes went somewhere else.

New config `fill=` (default 0): the word the shim fills kernel RAM with before loading. `_start` clears its own 40 KB page-table area (0x800861e4), and segments plus their BSS tails are copied over the fill. Run 22 uses out/surnia-fill.img: the normal kernel with fill=0x5a5a5a5a. A panic showing 0x5a5a5a5a means the writes never landed; 0 means the kernel zeroed the memory.

**Run 22 (normal kernel + fill=0x5a5a5a5a, after a cold power-on).** No panic appeared: the screen stayed at the shim's "jumping to af1860c8". So the pattern changes behaviour before the kernel's console is up. Something in early boot reads memory the kernel never wrote and depends on it being zero. That fits run 21 (zone memory reading back as the shim's fill value). The pager's last page lost its title line to a trailing-newline scroll; fixed.

**Run 22, post-mortem (video).** The fill run got further than any run so far. Its msgbuf (605 bytes) ends with corecrypto.kext started and all of its FIPS self-tests passed, then a silent hang (no interrupt controller yet, so likely waiting for an interrupt). Peeks: 0x81160b80 holds b5 0 0 0 / 22 0 0 0, an initialised zone record: count, free_elements, then lck_mtx at +8 with type 0x22 at +0x10. 0x81160f40.. is still 5a5a5a5a (never written). Run 21's bad mutex 0x81160f5c is exactly 7 records (7 x 140) past 0x81160b88. So the failing locks are zone records (zone_zone elements, 140 bytes) that are locked while uninitialised or wiped.

Static checks: arm_vm_init puts first-free at top+0xA000 (after the 40 KB boot tables), pre-builds L2 tables for VA 0xC0000000 (fb size + 8 MB), and pmap_bootstrap (0x80077ad8) puts the pv tables there and sets avail_start after them; virtual_space_start = gVirtBase + 1 GB. All consistent with the shim's layout, so the early allocator is not the cause. 0x8116xxxx are free-list pages used through the linear map.

Diagnostic patch (main list, now 101): lck_mtx_lock's type-check panic (0x800813b0) now prints "mtx <mutex> <word0> <type> <caller> <caller's caller> <next>". Kernel crc 6f1e3491. Run 23: out/surnia-zones.img (normal kernel, zero fill, peeks 0x81160000/0x81160b00/0x81160b80/0x81160f40).

**Run 23 (zones image, zero fill).** No panic. Same end as run 22: msgbuf ends after corecrypto's FIPS self-tests, then a silent hang. So the lock panic of runs 19–21 is intermittent, not fill-dependent (probable trigger: the shim's per-boot random seed). The zone records at 0x81160b80 were intact. The hang is the expected M3 wall: nothing delivers timer interrupts.

## M3 step 1: timer interrupt through the QGIC2 (kernel crc 83cdc4e1)

- iPhone design (10B329): the tick arrives as an FIQ (cpu_data+0x80 handler, 0x80087b0c for S5L: ack, DEC = -1, fleh_dec). IRQs go to fleh_irq (0x800849f8), which calls the per-CPU handler at cpu_data+0xc0 (installed by the AIC driver). fleh_decirq (0x80084c44) is the "decrementer via IRQ" variant: it calls 0x80089a5c.
- On MSM8916 in the non-secure world, FIQ belongs to TrustZone, so the tick has to be an IRQ. Stock DT: QGIC2 at 0x0b000000/0x0b002000, armv7-timer PPIs 2,3,4,1, so the virtual timer is ID 20 (not 27).
- Patches (main list, 147): gic_init (0x802b4f04, Thumb), called from the PE timer init, maps the GIC (ml_io_map) into 0x8033d950 and r5, enables ID 20, GICD and GICC, and unmasks CNTV. gic_irq (0x802b4ea0, ARM) replaces fleh_irq's `blx r5`: ID 20 → TVAL out, EOI, tail-call 0x80089a5c; spurious → return; anything else → ICENABLER + EOI.
- Image: out/surnia-gic.img. Success = the msgbuf/screen goes past "corecrypto ... FIPS POST passed!".

**Run 24 (gic image, crc 83cdc4e1).** Unchanged: msgbuf 605 bytes, ends after corecrypto. Either no timer IRQ arrives or the kernel is stuck elsewhere. gic_irq/gic_init now keep statistics in one cache line at 0x802d1f00 (an unused gap in __DATA), cleaned to DRAM: IRQ counts, last IAR, last interrupted pc/lr/cpsr, and the GIC/timer readbacks after gic_init. Run 25: out/surnia-gic.img with peeks 0x802d1f00/0x802d1f20.

**Run 25 (crc 7930df91): the timer interrupt works.** Stats: 0x4157 IRQs, all timers (last IAR 0x14). Readbacks: GICD_CTLR 1, GICC_CTLR 1, ISENABLER0 0x00100000, GICD_TYPER 0x468, CNTV_CTL 1. The last interrupted state was pc 0x8001d956, cpsr 0x40000033 (SVC, Thumb, IRQs on): a busy kernel thread, not the idle loop. The msgbuf still ends after corecrypto, so something loops with interrupts enabled. The GIC code moved to the vector page's padding (0x80083200, gic_init 0x8008332c) and now also records an 8-frame r7 backtrace of the interrupted code and a ring of its last 8 pcs (stats at 0x802d1f00-0x802d1f7f). Run 26: out/surnia-gic.img, kernel crc 35b0b1ad, peeks 0x802d1f00/20/40/60.

**Run 26 (crc 35b0b1ad): the busy loop is IODTNVRAM.** Stats: 0x2991 timer IRQs. Interrupted pc 0x8008805c (ARM, cpsr 0x20000013), sp 0xcc00bdcc. Backtrace: 0x8022e129, 0x80265ba5 (in 0x80265a78), 0x802659fd, 0x80265977, 0x802639d9, 0x80263883, 0x80262813 (IOPlatformExpert::start: "IOPlatformInterruptController", "Platform Memory Ranges"). The pc ring is in strncmp/bcopy/zalloc/zfree. 0x80265a78 is IODTNVRAM::initNVRAMImage: it walks /chosen/nvram-proxy-data partitions with `offset += u16[offset+2] * 16` while offset < 8192. The N94 tree ships 8 KiB of zeros (iBoot normally fills it), so the length is 0 and the loop never ends, allocating OSNumbers on every pass.

Fix (shim, xnu_nvram_image): fill nvram-proxy-data with a valid image, as iBoot does. A "common" partition (0x70, OF variables, empty) in the first half and free space ("wwwwwwwwwwww", 0x7f) in the rest, with CHRP header checksums. Host test walks it the kernel's way (1315 checks). Checked on the real tree with xnuplan: 0 failed edits. Run 27: out/surnia-gic.img (same kernel, new shim).

**Run 27 (NVRAM image): past IODTNVRAM, into IOKit matching.** The panic: "kernel abort type 4: fault_type=0x1, fault_addr=0xcdac5004", pc 0x80b06be0, lr 0x80b0636f, fsr 0x8 (synchronous external abort on a read), 82 threads. pc is AppleSamsungPKE (+0x1be0, loaded at 0x80b05000), which matched /arm-io/pke ("pke-1,samsung") and read the S5L public-key engine's registers. That block does not exist on MSM8916.

Fix (shim, xnu_disable_iphone_devices, after xnu_fix_dt): the device-tree equivalent of status = "disabled" for every node a 10B329 kext can match. The list comes from __PRELINK_INFO IONameMatch against the N94 tree's compatible and name values. 63 nodes have "compatible" renamed to "compatible~". 10 nodes that match by name have the name's first byte set to '~' (cdma, iap, bluetooth, hsic-baseband, wlan, buttons, baseband, sacm, and scaler and backlight, which match both ways). Only "/" (AppleARM) and "/arm-io" (AppleS5L8940XIO) can still match by name. Checked on the real tree with xnuplan: 73 disabled, 0 missing, and a re-run of the match analysis finds only those two. Not covered: the 27 kexts that use IOPropertyMatch. Run 28: out/surnia-gic.img.

**Run 28 (73 nodes disabled): AppleSamsungPKE is gone. Now an imprecise write abort.** The panic: "kernel abort type 4: fault_type=0x3", fsr 0xc06 (asynchronous external abort, write), far 0x73e9bc8c (meaningless for an async abort), pc 0x80087968, 82 threads. Backtrace: 0x8008b5f4 → 0x800848bc ×2 (abort entry) → 0x80248327, the return address of `driver->start(provider)` at 0x80248324 in IOService::startCandidate. A posted write from some driver's start() reached hardware that is missing on MSM8916. The backtrace cannot say which driver. GIC stats: only 0x28 timer IRQs, so the panic came early in matching.

Two gaps were found in the run-27 list:
- IOKit's name match also compares **device_type**. Seven name-disabled nodes still matched that way (cdma, bluetooth, hsic-baseband, wlan, buttons, baseband, backlight).
- **/cpus/cpu1** (device_type "cpu") matched AppleARMCPU, which would start the second core the S5L way.

Also, N94 has two /arm-io/scaler nodes, and a path lookup found only the first.

Fixes:
- The by-name pass now marks name and device_type, and renames compatible, on every node at the path.
- cpu1 loses its device_type. TODO(M3): start CPU1 through the secure monitor (PSCI CPU_ON).
- 75 nodes are disabled in all. A re-run of the match analysis (compatible, name and device_type) on the edited real tree leaves only "/" (AppleARMPE), /cpus/cpu0 (AppleARMCPU) and /arm-io (AppleS5L8940XIO).
- Kernel patch start_hook (0x800833b0, called in place of `ldr.w r0,[fp]` at 0x80248318) records each driver start at 0x802d1f80: count, driver vtable, provider vtable, driver, and a ring of the last 8 driver vtables. If an abort happens again, the vtable names the kext.

223 kernel patches. Run 29: out/surnia-gic.img (peeks at 0x802d1f80/0x802d1fa0/0x802d1f00/0x802d1f40).

**Run 29 (75 nodes disabled, start_hook): no panic, the kernel goes idle.** The kernel log ends with "Couldn't alloc class 'AppleRawIOAddressSpace'" and "AppleARMPE::getGMTTimeOfDay can not provide time of day RTC did not show up". That line comes after IOKitInitializeTime's 30 s wait for IORTC (the RTC lives in the disabled D1881 PMU), in bsd_init. The GIC stats show 0x2cf timer IRQs. The interrupted pc is 0x80087120 (machine_idle's `cpsie if; bx lr`), lr 0x80025505, in the idle thread (fn 0x80025438, "sched_startup"). Every thread is blocked. start_hook: 0x25 driver starts. The last vtables are in AppleMobileFileIntegrity, AppleUSBHSIC, IOMobileGraphicsFamily, AppleAC3Passthrough, IOP_s5l8940xae2_firmware and AppleBasebandUSB (the last driver; its provider vtable is in kernel __DATA, probably IOResources). The kext is found by the greatest load address at or below the vtable; kext data follows its text. Next expected step: IOFindBSDRoot ("Waiting on %s" / "Still waiting for root device"), which has not printed yet. Run 30 waits 3 minutes to see whether it does.

**Run 30 (same image, 3 min wait): confirmed, the kernel is waiting for its root device.** The kernel log ends with IOFindBSDRoot's matching dict "…IOProviderClass…IOMedia…Content…Apple_HFS…", the "Waiting on %s" line, then "com.apple.AppleFS…". There is nothing left for the kernel to do alone: **milestone, XNU boots to the root-device wait on surnia.**

**M3 step 2: RAM disk root.** The restore ramdisk (048-2516-005.dmg, IMG3 type rdsk, key from the keys JSON) decrypts to a 9.5 MiB HFS+ volume (fw/n94/ramdisk.hfs; `make xnu-inputs` now produces it). Changes:
- Planner: xnu_plan places the RAM disk after the device tree, page aligned, with boot_args after it and topOfKernelData above. It is announced as /chosen/memory-map "RAMDisk" <phys size>. IOFindBSDRoot (strings "rd", "rootdev", "RAMDisk", "BSD root: %s, major %d, minor %d") makes it md0, and boot-arg rd=md0 roots from it.
- Shim: copies the payload's "ramdisk" entry.
- Boot image: the 24 MB payload no longer fits between 0x81000000 and LK's DTB at 0x81E00000. surnia_bootimg.py now moves a payload that doesn't fit to 0x8C400000 (free DDR between peripheral_mem and LK at 0x8F600000; room for 50 MB).
- payload/config-rd: bootargs "rd=md0 -v".
- Real layout (xnuplan): rd 0xafebc000+0x97e000, args 0xb083c000, top 0xb0840000.
- Tests: 1332 host checks, 20 tool tests.

Run 31: out/surnia-rd.img.

**Run 31 (RAM disk, rd=md0): the payload at 0x8C400000 loads, and the kernel runs through bsd_init to IOFindBSDRoot, then panics.** Backtrace: panic ← 0x8026f0af IOFindBSDRoot (fn 0x8026ee64) ← 0x802b9db7 bsd_init ← 0x800271e9. 27 threads. The panic is the `mdevlookup(0) < 0` branch (0x8026f06c → 0x8026f0aa): rd=md0 was parsed, but md0 does not exist. Before that, IOFindBSDRoot reads /chosen/memory-map "RAMDisk" (getProperty via vtable +0x88) and calls mdevadd(-1, ptovirt(base)>>12, size>>12, 0) at 0x8026f016. mdevadd (0x800958ac) fails silently when bdevsw_add, cdevsw_add or devfs_make_node (0x800ca68c) fails. Nothing in the log says which of those failed, or whether the property was found at all. Run 32 peeks mdev[0] (0x80329004, 36-byte entries; flags +0xc bit 0) and the md majors (0x802db370/0x802db374, initially -1 in the file).

**Run 32 (peeks only): no panic. The kernel log ends at the RTC line and the CPU is idle (pc 0x80087120), as in run 29.** mdev[] is all zero and the md majors are still -1, but IOFindBSDRoot ("Waiting on" in run 30, the panic in run 31) had evidently not run yet, so this settles nothing. Something between the calendar setup and the root search takes a variable time. Kernel patch: two probes, hook1 (0x800833f0) at getProperty("RAMDisk") 0x8026eff2 and hook2 (0x8008341a) at the mdevadd call 0x8026f016, recording at 0x802d1fc0. 247 patches. Run 33: out/surnia-rd.img, waiting 3 minutes.

**Run 33 (probes): IOFindBSDRoot ran once. fromPath("/chosen/memory-map") found the entry, but getProperty("RAMDisk") returned 0**, so mdevadd never ran (record 00000001 00000000 …, "RDHK"; majors still -1). It panicked as in run 31. The tree the shim hands over does contain RAMDisk = <0xafebc000 0x97e000> (length 8, no placeholder bit; checked on the xnuplan output).
- Nothing else in the kernel names "RAMDisk": the only reference is at 0x8026efe4.
- IODTFreeLoaderInfo (0x8023fad4: ml_static_mfree, then memory-map->removeProperty) is called only from 0x8022420c, for Kernel-__HEADER/__SYMTAB/__KLD/__LINKEDIT.
- IODeviceTreeAlloc (0x8023f470) frees and removes only "DeviceTree".
Run 34 widens the probe: getProperty of BootArgs, Kernel-__TEXT and DeviceTree on the same entry, to tell "this property is missing" from "the entry is empty or a different one". 269 patches.

**Run 34: only RAMDisk is missing.** On the same /chosen/memory-map registry entry, getProperty gave:
- BootArgs = 0x811967a0 and Kernel-__TEXT = 0x81196820: present.
- DeviceTree = 0: removed by IODeviceTreeAlloc, as expected.
- RAMDisk = 0.

The registry builder (0x8023f90c, using DTIterateProperties 0x80278fdc and DTGetProperty 0x80278f50) copies every property with no filter. The whole kernelcache, kexts included, names "RAMDisk" only at 0x8026efe4. mdevadd's only caller is IOFindBSDRoot: xnu's "mdN=base.size" boot-arg in mdevinit is compiled out. **Root cause still unknown** (wrong, see run 35: the kernel dropped nothing). TODO: find what drops RAMDisk. Candidates: a removal by OSSymbol through some iteration over the memory-map dictionary, or the entry being replaced; a watch on the entry's property table would show when.

Workaround, run 35:
- hook1 keeps the property when present. Otherwise it builds the same <base, size> OSData from boot-args rd-base=/rd-size= (PE_parse_boot_argn 0x8027906c, OSData::withBytes 0x80222710).
- The shim appends both to the command line whenever a RAM disk is planned, only if they fit whole.
- The patch sites at Thumb halfword offsets are now written as aligned word pairs (test_repo_patch_list_parses).

270 patches, kernel crc 04850053.

**Run 35: same panic, and the fallback found no rd-base either (record +0x1c = 0). The kernel was never at fault: the shim never planned a RAM disk.** The shim's own screen under the panic shows `top afec0000`, the layout without a RAM disk (with one it is `b0840000`), and its boot log shows why:

    initrd 82000000-836f9000
    payload: 5 entries
     ramdisk          9953280 crc BAD

- LK loads the ramdisk slot at **0x82000000 whatever the header says** (CAF LK's forced ramdisk address). The image asked for 0x8C400000, which LK ignored.
- The 23 MiB payload therefore ran from 0x82000000 to 0x836f9000, across `cont_splash_mem` (0x83000000+0x1400000). The framebuffer is at 0x83200000 (`RGB0 83200000` in the MDP line), so drawing the screen overwrote the tail of the payload: the RAM disk.
- With a bad CRC the shim dropped the entry, planned no RAM disk and wrote no RAMDisk. Runs 31 to 35 then debugged the kernel for a fault that was in the shim's input. Runs 33 and 34 found RAMDisk absent from the registry because it was never in the device tree. The other properties were there because the shim wrote them.
- Lesson: read the shim's own log (payload CRCs, the `top` line) before probing the kernel.

Fix:
- The image builder knows LK's real address. A payload that would reach 0x83000000 goes in the **kernel slot** at shim + 1 MiB (0x80108000; LK copies the whole slot to 0x80008000, and the space runs to its device tree at 0x81E00000). An empty container (no entries) goes in the ramdisk slot, and an empty initrd container tells the shim to read the kernel-slot one (`PAYLOAD_KSLOT_OFFSET`).
- The kernel and RAM disk are LZSS-compressed in the payload (`out/lzss`, Apple's complzss parameters, flag `PAYLOAD_F_LZSS`): kernel 14053376 → 7751871 bytes, RAM disk 9953280 → 9485841 (it is mostly HFS-compressed already). The host tool decodes its output again before writing, and `img3.lzss_decompress` agrees. The shim expands both entries after building the memory map, into the largest free range (0x8C300000, outside XNU's 0xAF100000 region), checks the size and the CRC of the uncompressed data, and marks the range busy.
- The rd-base fallback in hook1 stays (harmless, and a second route if the property ever goes missing). The probes stay until the RAM disk is seen to mount.

Run 36: out/surnia-rd.img (22988800 bytes). Expected on the shim screen: `payload in the kernel slot at 80108000+1084140`, `kernel: 7751871 -> 14053376 bytes at 8c300000`, `ramdisk: 9485841 -> 9953280 …`, then `top b0840000`.

**Run 36: the RAM disk reaches the kernel and md0 is configured.** Shim: kernel 7751871 → 14053376 bytes at 0x8c300000 in 5214 ms, RAM disk 9485841 → 9953280 at 0x8d100000 in 3593 ms, `top b0840000`, `ramdisk afebc000+97e000`. Kernel record at 0x802d1fc0: hook1 ran once and RAMDisk = 0x81af67a0 (found). mdevadd returned 0x03000000, i.e. dev (3,0). Base page 0x80dbc and 0x97e pages are right, and the fallback was unused. mdev[0] (0x80329004): flags 1 (configured), 512-byte sectors, bdev 0x03000000. No panic; the CPU is idle (pc 0x80087120) after 3978 timer IRQs.

The kernel log still ends at the RTC line, without "BSD root: md0, major 3, minor 0". IOFindBSDRoot logs that line right after a successful mdevlookup(0), and IOLog (0x8023eac8) writes the message buffer before the console. Nothing between hook2 and that IOLog can block. The likelier explanation: **holding Power resets warm without writing back the D-cache**, so the last log lines never reached DRAM. The hook records survive only because each hook cleans its own line. Run 30's "Waiting on" turned up only after minutes, presumably once eviction had pushed it out.

Fix: msgflush (kernel patch, 0x800834a0). On every timer tick gic_irq branches through it: it cleans msgbufp's header and text (DCCMVAC) to DRAM, then continues to the decrementer handler. 301 patches, kernel crc 6bb7a5b9. Run 37: out/surnia-rd.img.

**Run 37 (msgflush): the log now reaches DRAM, which confirms the cache explanation.** After the RTC line the kernel log continues:

    BSD root: md0, major 3, minor 0
    com.apple.AppleFSCompressionTypeZlib kmod start
    virtual bool AppleMobileFileIntegrity::start(IOService *): built Mar  9 2013 07:21:56
    com.apple.AppleFSCompressionTypeZlib load succeeded
    L2TP domain init
    L2TP domain init complete
    PPTP domain init

No panic. The CPU is idle (pc 0x80087120) after 0x8cd timer IRQs (a shorter wait than run 36). The kernel took md0 as root. Whether the mount and launchd followed is unknown: a successful mount logs nothing, and userland console output goes to the video console, not msgbuf.

Probe for run 38: inithook (0x80083520) wraps load_init_program's execve call (0x801d3f9a → execve 0x801d3d68). Fields at 0x802d1fc0: +0x20 calls, +0x24 result, +0x28 "INIT", +0x2c timer ticks. peek2 = 0x802d1fe0. 317 patches, kernel crc 2c762310. The display shows the kernel's framebuffer from the jump on, so filming the live screen during the wait shows the verbose console and any userland console output.

**Run 38 (inithook): launchd's execve was never called** (0x802d1fe0 all zero). No panic, idle after 0x963 timer IRQs. The live screen stayed blank after "jumping to af1860c8": the kernel's video console draws nothing, even with -v (separate issue, TODO(M3): find why PE video console output does not appear). The log now also shows `AppleARMPE::setGMTTimeOfDay … RTC did not show up` next to "BSD root: md0". I believe this is the calendar being set from the root volume's timestamp during the HFS mount.

bsd_init after the root lookup (0x802b9db2 → 0x802b9f16) is: the mountroot loop (vfs_mountroot 0x800a8724; an error loops back to setconf, and hook1 ran once), IOSecureBSDRoot 0x8026f644, VFS_ROOT 0x800bafd8 (panics if no root vnode), vnode_ref/put, devfs mount 0x800cbed0, 0x802ba644, then bsd_utaskbootstrap inlined: cloneproc 0x801d7074, proc_find(1) 0x801d872c, …, act_set_astbsd. The init thread's bsd_ast calls load_init_program at 0x801c1476.

Probe for run 39: 16 breadcrumbs (0x80083560-0x800837a0) on those calls. Fields at 0x802d1ff0: +0 latest call's lr, +4 mask of crumbs reached (bit k = crumb k, listed in the patch file). It is visible in the second line of peek2 (0x802d1fe0). 484 patches, kernel crc 907f0bc9.

**Run 39 (breadcrumbs): root is mounted, and bsd_init hangs in IOSecureBSDRoot.** At 0x802d1ff0: latest lr 0x802b9df5 (the call at 0x802b9df0), mask 3: vfs_mountroot returned and IOSecureBSDRoot never did.

- IOSecureBSDRoot (0x8026f644) is xnu's: wait for getPlatform(), then `pe->callPlatformFunction("SecureRootName", false, rootName, 0, 0, 0)`, then mdevremoveall() on kIOReturnNotPrivileged.
- AppleARMPE's handler (AppleARMPlatform, real VA 0x803c753a; file-VA 0x8038753a): if a stored root prefix ([this+0x9c], from the root node's `secure-root-prefix`, "md" on N94) is set, it compares it with the root name. It then sets [this+0x96], wakes, and sleeps until [this+0x97] is set.
- [this+0x97] is set by the "SecureRoot" side: a driver calls "SecureRoot", waits on +0x96, gets "SecureRootCallBack" with the result, then sets +0x97. That driver is IOCryptoAcceleratorFamily's IOAESAccelerator, which strings show also uses "aesdev" and the UID. The AES engine node is disabled (no such hardware on surnia), so nothing answers and IOSecureBSDRoot sleeps forever.
- Tool note: dis.sh, mxref.py and lxref.py map VA = file offset + 0x80001000, which is right only for __TEXT/__DATA. __PRELINK_TEXT is VA 0x80394000 at file offset 0x353000, so its real VA is the tools' VA + 0x40000.

Fix: xnu_disable_iphone_devices renames `/` `secure-root-prefix` to `secure-root-prefix~`. "SecureRootName" then returns 0 at once, and md0 stays the root. On the N94 tree: 76 changes, 0 not found. Run 40: out/surnia-rd.img, same peeks. Expected: crumbs past 1 (mask up to 0x3fff in bsd_init, bit 15 at load_init_program), and inithook +0x20 = 1, +0x24 = execve's result.

**Run 40 (no secure-root-prefix): launchd runs as pid 1.** The panic log lists `Task 0xc07ef968: 335 pages, 3 threads: pid 1: launchd`, with a user backtrace in dyld (pc 0x2fe42d94). Then a kernel panic, caused by our own probe: "kernel abort type 4: fault_type=0x1, fault_addr=0x2ff8cdc0", pc 0x800832fc, inside gic_irq's r7 backtrace walk. A timer IRQ taken in user mode made it follow launchd's frame pointer (0x2ff8cdbc, within [sp, sp+16K) of the user sp) and read user memory from the IRQ path.

Fix: usrskip (0x800837a0). 0x800832c0 now branches to it; it loads r7 as before, but uses 0 when the interrupted CPSR mode is USR, so the walk is skipped. 490 patches, kernel crc 2ed8ad7a. **Milestone: XNU → userspace → launchd.** Run 41: out/surnia-rd.img.

**Run 41 (usrskip): launchd runs; about 90 s in something reboots, and the restart times out.** Records: inithook 1 call, execve result 0, "INIT", tick 0x21c; crumbs mask 0xffff (all 16), last lr 0x801c147b (load_init_program). The panic ("panic", caller 0x80017d65) comes from a thread_call (0x8002fefd) running 0x80263274, PEHaltRestart's 30 s timeout. PEHaltRestart (0x802631fc) arms it, notifies drivers and calls AppleARMPE's haltRestart, which cannot reset surnia (iPhone reset hardware). Tasks: kernel_task and pid 1 launchd only (88 pages, 3 threads). Calendar 0x5a s.

The console was blank during the run because the shim passed Video.v_display = 1 (graphics). xnu's console then stays silent until a panic switches it to text: the panic was drawn on screen.

Run 42:
- rbhook (0x800837c0) wraps boot() in the reboot syscall (sysent 0x802f00b8 entry 55, 0x801e7b1c; call at 0x801e7b98). Record at 0x802d1e80: calls, opt, pid, ticks, then the 48-byte command.
- New shim config key video_display (default 1); config-rd sets 0, to see the verbose log and /dev/console output live.
- Peeks: 0x802d1e80, 0x802d1fe0, 0x802d1ea0, 0x802d1f00.
- 507 patches, kernel crc a873c392.
- TODO(M3): AppleARMPE::haltRestart has no way to reset surnia. A real restart needs MSM8916's PS_HOLD/PMIC reset, done by a driver or patch.

**Run 42 (text console): userland output is visible.** With Video.v_display = 0, the verbose kernel log and /dev/console output are drawn live. The restore RAM disk's restored_external runs and prints:

    *** Verbose boot, will log to /dev/console. ***
    entering set_boot_stage / unable to find registry entry for boot stage, skipping
    display-scale = 0 / display-rotation = 0
    unable to find image directory for scale 0: No such file or directory
    unable to get display service
    No watchdog timer found
    unable to find valid configuration for this device
    restored_external: enable_usb_connections failed
    restored exited with status 0x100 - rebooting
    No IOFlashController instance found
    waiting for matching IOKit service: {IOResourceMatch = "IONVRAM", IOProviderClass = "IOResources"}  (repeated)
    unable to set restored-exit-status
    executing /sbin/reboot … launchd: shutdown … About to call: reboot(RB_AUTOBOOT).

Then the PEHaltRestart 30 s timeout panics, as in run 41.

The restore RAM disk cannot go further on surnia. It exists to be driven over USB by iTunes and needs iPhone hardware: USB device mode, flash, display service, watchdog. Its job here is done: **XNU → userspace → launchd → a real iOS daemon runs and talks to IOKit.**

Gaps it shows (all M3):
- No "IONVRAM" resource: it is published only when an IONVRAMController registers. IODTNVRAM exists but has no backing store.
- No display service: there is no IOMobileFramebuffer for MDP.
- No watchdog driver.
- No USB device controller (enable_usb_connections).
- No reset: AppleARMPE::haltRestart cannot restart surnia.

## The real root filesystem (run 43 onward)

The restore RAM disk ends in `restored_external` (run 42), so the next root is the IPSW's own system image, `048-2613-005.dmg`.

**Building it** (`tools/build_rootfs.sh IPSW KEYS fw/rootfs`, macOS, no root needed):
1. `out/vfdecrypt` decrypts the `encrcdsa` v2 image with its 36-byte key: AES-128-CBC per 512-byte chunk, IV = HMAC-SHA1(key2, chunk no.).
2. `tools/rootfs_trim.sh` removes data off the Lock Screen path: preinstalled assets, apps (Setup and Preferences stay), non-Latin fonts, keyboards, speech, Siri, wallpapers, baseband updates. 1.2 GB becomes 452 MB. Every binary, and the 233 MB dyld shared cache, stays.
3. The tree is copied with `ditto` into a fresh case-sensitive HFS+ image of 530 MiB (36 MB free). HFS compression is kept for its 25,058 compressed files. The original volume can't shrink because its data spans all 1.2 GB.
4. `tools/hfs_perms.py` writes Apple's owner, group and mode back into the new catalog by path, hard links included. ditto, run as a normal user, makes everything ours, and launchd skips LaunchDaemon plists not owned by root. Checked across 42,511 paths against the original.
5. `/etc/fstab` becomes `/dev/md0 / hfs rw 0 1`.

**Getting it onto the phone.** LK's fastboot buffer is 0x90000000, at most 0x10000000 (`fastboot_init(target_get_scratch_address(), target_get_max_flash_size())` in aboot). As LZSS the image is 340 MB, as gzip 274 MB, and as LZMA (`xz --format=lzma -9e`) 233 MB.
- `tools/host/lzmapack` checks the stream with the shim's own decoder (`shim/src/lzma.c`, written from the LZMA specification), then adds a size and CRC header.
- `surnia_bootimg.py pack --rootfs` appends it in its own container after everything LK reads, together with the header's SHA-1 id. RAM keeps old downloads, and the shim only takes a container carrying the id of the image it booted from.
- The boot image is 256.8 MB.

**Memory.** The kernel window is 0x8C300000–0xBFE00000, 827 MiB:
- 0x8C300000: kernel, device tree, then the root (0x8D0BC000–0xAE2BC000), all in the low free range.
- The carve-outs tzlog/wdog_cpuctx/memreserve (0xAEFF1000–0xAF080000) are below topOfKernelData. The kernel maps them but never allocates or writes them.
- 0xAF080000 onward: boot_args, tables and ~270 MiB free memory, as in every earlier run.

This needed two things:
- **Identity map moved** (kernel patch). With physBase 0x8C300000, `_start`'s identity section (VA 0x8C300000) lies inside the window, and the linear loop overwrote it.
  - **identlate** writes that entry after all other table stores.
  - **idfix** runs first at the kernel's virtual addresses, in place of `arm_init`. It writes the window entry back (0x9861140e) and records `IDFX` at 0x802d1e60. This is needed because `arm_vm_init` only clears the identity range outside the window.
  - The shim plans a split window only if it sees the patched `_start` (`xnu_identity_late`). It refuses a layout whose boot_args or tables would sit behind the aliased section.
- **The D-cache for the decode.** The shim runs uncached. The decode runs under a temporary identity map (`shim/src/mmu.c`):
  - RAM is write-back cached;
  - the framebuffer and the persistent log are uncached;
  - fully reserved sections are unmapped, so not even speculation reaches the modem/TZ memory;
  - partly reserved sections are mapped as device memory.

  The LZMA stream first moves from the download buffer (inside the low range) to just below /pram. It is then decoded in place and its CRC checked. The kernel is copied, and the rest is cleared. Then `mmu_off` cleans everything to DRAM.

### Run 43: LK's logo lands in the download buffer

The shim found the container and planned the split window (`phys 8c300000 mem 827M`). It then decoded for 31.9 s and stopped with `corrupt data` at about 240 MiB of output. 240 MiB of output corresponds to download-buffer address 0x98000000, the 128 MiB mark.
- aboot's logo routine (0x8f63774c) reads the logo entry it draws to `scratch + 128 MiB` (helper 0x8f645780, i.e. 0x98000000).
- On `fastboot boot` of an unlocked phone it draws the unlocked warning *after* the download. That's at most 0.15 MiB (`logo_unlocked`) out of the 4 MiB logo partition.
- Images below 128 MiB never reached that address.

Changes:
- **Packer:** `surnia_bootimg.py` lays the stream out around `LK_HOLES` (0x98000000–0x98400000, the whole partition's worth) as `ramdisk` + `lk-hole.0` (zeros) + `ramdisk.1`. It adds `root-crcs`, a crc32 per MiB of the joined stream.
- **Shim:** joins the parts while moving them, then checks each MiB before decoding. If any write remains unknown, the screen names the damaged download-buffer range rather than failing deep in the decoder.
- **crc32:** now uses a table when the D-cache is on. The bit-wise loop cost ~30 cycles a byte, about 14 s of run 43's 32 s.

### Run 44: the real iOS userspace runs

The per-MiB check passed (3.1 s for moving and checking 233 MiB), and the decode finished in about 70 s. The kernel then mounted the real system: `BSD root: md0, major 3, minor 0`.

launchd started in verbose mode:
- fsck_hfs found the volume busy (`Error 16`), as expected for a mounted root, and launchd mounted it `/dev/md0 on / (hfs, local, noatime)`.
- The FIPS user-space integrity and POST checks passed.
- Sandboxed daemons started, among them CommCenter, mediaserverd, mobileassetd, lapd, ptpd and BTServer.

About 7 s later keybagd printed `FATAL KEYBAG ERROR: kb_load` / `REBOOTING INTO RECOVERY MODE.`:
- keybagd asks AppleKeyStore (selector 0xE) for the system bag and gets `kIOReturnNotFound`, so it loads `/private/var/keybags/systembag.kb`. Restore creates that file; we have none, so keybagd takes its fatal path ("tears in rain").
- launchd then stopped all ~50 jobs and called reboot. That hit the known `PEHaltRestart` timeout panic ("We are hanging here...").

surnia can't hold a correct system bag: it has no UID AES engine and no effaceable storage. `tools/build_rootfs.sh` therefore removes keybagd's job, with TODO(keystore) giving the real fix. The root volume has no content protection, so files don't need class keys.

### Run 45: past keybagd, userspace stays up

With keybagd's job removed, launchd continued: apsd started, and launchd kept going. No panic or reboot came in several minutes. The console stops after the last sandbox-profile line (~60 s after `BSD root`) because verbose launchd prints only job events. The daemons log through syslogd into its in-RAM store.

Next: `/etc/syslog.conf` (`*.* /dev/console`) makes syslogd's BSD output module copy every message to the screen. This should show what backboardd and SpringBoard are waiting on; the display service is the likely candidate (no IOMobileFramebuffer yet).

### Runs 46-47: syslogd prints nothing on the console

Both runs looked the same as run 45. My first reading of syslogd was wrong: `-bsd_out` sets the word at 0x133fc, which is initialised to 1. The BSD output module was always on, so adding the argument changed nothing, and it has been reverted. `klog_in` (0x13400) is also on by default. A working syslogd would therefore have copied the kernel's later lines (the sandbox `Builtin profile` messages) to the console a second time, and it didn't. Either syslogd delivers nothing, or it is stuck early; launchd logged no crashes.

So the jobs the Lock Screen depends on write directly to the screen instead:
- `build_rootfs.sh` gives com.apple.backboardd and com.apple.SpringBoard `StandardOutPath`/`StandardErrorPath` `/dev/console`.
- It also sets `CFLOG_FORCE_STDERR=1`; that string is in the shared cache's CoreFoundation, so NSLog/CFLog copy their messages to stderr.
- Both jobs run as `mobile`, and launchd opens the paths after switching user. `/dev/console` is 0622.
- SpringBoard has `RunAtLoad` false: backboardd brings it up.

### Run 48: still silent; process list in the post-mortem

backboardd and SpringBoard with stdout/stderr on `/dev/console` and `CFLOG_FORCE_STDERR=1`: nothing new appeared. Rather than keep guessing at logging, the shim's post-mortem (the boot after a warm reset, RAM kept) now lists the previous kernel's processes:
- `macho_symbol` finds `_kernproc` (0x8033abb8) in the kernelcache's LC_SYMTAB.
- `xnu_pm_procs` walks allproc backwards from it through the kernel's own page tables (`xnu_pm_read32`, runtime L1 first). It uses the struct proc offsets read from proc_pid/proc_find/proc_name: pid +8, task +0xc, ppid +0x14, p_stat +0x48, p_comm +0x170.
- The list shows whether backboardd is alive and whether SpringBoard was ever started.
- config-root's four peeks are gone to leave room on screen.

### Run 49: process list empty, msgbuf not found

The post-mortem after the warm reset showed `0 processes (kernproc 8033abb8), list unreadable` and `no msgbuf found`, while __DATA had 27,922 changed words reach DRAM. Both reads assumed things that don't hold:
- The process reader always walked page tables. It tried `top + 0x4000` first, where any word that only looks like a table entry gives a wrong value without failing. Kernel-image addresses (kernproc, msgbuf header) are in the linear map, which needs no tables.
- The msgbuf search accepted only a buffer in the linear map. A kmem-allocated one is not.

Now:
- `xnu_pm_read32` uses the linear map when it can.
- Otherwise it walks the kernel L1 that `xnu_pm_find_l1` locates by content: 16 KiB-aligned, linear sections for virt_base and virt_base + 1 MiB, most kernel-half entries.
- The msgbuf text is read through it word by word.
- The screen prints the L1 found and kernproc's value.

### Run 50: the RAM after a warm reset is stale

The new reader found the kernel's live L1 (`af088000: 860 entries`, 2 tables like it), but `kernproc` read as 0. The __DATA comparison gave exactly the same 27,922 changed words as run 49. DRAM therefore held only early boot state: a warm reset discards the caches, and a mostly idle system never evicts its hot lines. Kernel patch "idle cache clean" (patches/hooks/idleclean.s, 0x80083900): machine_idle's `bl` to the wfi helper (0x8007cb30) first cleans every data-cache level by set/way (DCCSW, clean only), so DRAM is current whenever a CPU idles. Kernel crc 653fa81e.

### Run 51: no change from the idle clean; a live monitor instead

With the idle cache clean in place, run 51's post-mortem was the same as run 50's: `kernproc = 00000000`, 27,922 changed __DATA words. Either the idle path runs too rarely, or the hang isn't idle. Either way, reading RAM after a warm reset has given the same picture four runs in a row, so the work moved inside iOS. The patch stays: it is harmless, and it helps whenever a CPU does idle.

**surniamon** (mon/, `make mon`): our own static armv7 Mach-O, with no dyld or libSystem. It makes system calls through its own gates (mon/sys.S); numbers, argument counts and register use were checked against 10B329's sysent table (0x802f00b8) and its libsystem_kernel stubs. launchd starts it at load (org.surnia.mon, `RunAtLoad`, `LaunchOnlyOnce`), with stdout on /dev/console. Run 45 showed that userspace console writes reach the screen (launchd's "Verbose boot, will log to /dev/console", fsck_hfs). Rounds come at about 15 s, 60 s and 120 s after boot, then every 2 minutes. In each round:

- **Process table** (proc_info). Lists pid, name, threads, CPU time and CPU since the last round, two processes per line. N marks a new process, R one with running threads, Z a zombie. A `gone:` line lists processes that vanished.
- **Crash reports** that appeared in ReportCrash's directories.
- **Threads, from round 2 on.** One stackshot (stack_snapshot, system call 365) covers backboardd, SpringBoard ("not running" if absent), and up to three processes that used 0.5 s or more of CPU. Each gets a page, 6 s apart. Per thread the page shows:
  - state, priority and CPU time;
  - the kernel continuation or top kernel frames, named from /usr/share/surniamon/kernel.syms (fw/n94/kernel.syms);
  - the user call chain, named from the dyld shared cache's exported and local symbols, or as exe+offset from the task's load list.
- **Round 1 is the process table alone.** If the stackshot's debugger trap (`udf #254` in stack_snapshot2, 0x801c4bc4) ever takes the kernel down, that table is already on the screen.
- **Stackshot layout.** It was checked against kdp_stackshot (0x80009700–0x80009cc0) and machine_trace_thread (0x80090c0c):
  - 66-byte task records (magic 0xdecafbad), followed by 20-byte load-info records;
  - 65-byte thread records (0xfeedface), followed by (pc, fp) frame pairs;
  - user frames start with (pc, sp), then (lr, r7).
- **Unsigned code.** There is no code signature, so the boot-args are now `amfi_get_out_of_my_way=1 cs_enforcement_disable=1`. AMFI's init reads both when PE_i_can_has_debugger, which the shim's /chosen/debug-enabled makes true, and logs "... disabled by boot-arg".
- **Install.** The root filesystem gets the monitor in tools/build_rootfs.sh step 8 (tools/rootfs_add_mon.sh): binary, plist and kernel symbols, set root:wheel with `hfs_perms.py --set`.
- **Tests.** tests/host/test_mon.c covers the parser and symbolizer, and checks the real cache when given its path. tests/host/mon_render.c runs mon/main.c itself on the host against scripted system calls and checks the report's pieces and its 66-column width.

### Run 52: the monitor works; the boot waits, it doesn't spin

surniamon ran: banner, symbols loaded (shared cache 233M, 574 images, local symbols; 3493 kernel symbols), stackshots in every round from round 2 on, and the debugger trap caused no trouble. What it showed:

- **About 55 processes up**, among them launchd, configd, CommCenter, lockdownd (20), backboardd (12), SpringBoard (70), mediaserverd, installd and itunesstored. Everything waits. kernel_task's CPU grows by about the elapsed time per round, which is the idle thread, so nothing spins.
- **SpringBoard waits on backboardd.** Its main thread is in mach_msg < _BKSDisplayStart < BKSDisplayServicesStart < SpringBoard's own startup. It is waiting for backboardd's display services.
- **backboardd waits on lockdownd.** Its main thread is in recv < lockconn_receive_message < send_get_value < lockdown_copy_value. The caller (backboardd 0x25104) asks for `lockdown_copy_value(conn, "com.apple.mobile.demo", "EnableTetheredDisplayPortMode")`, a demo-unit setting read before the display is set up. lockdownd accepted the connection but never answered.
- **Crash loops.** locationd dies about every 15 s (relaunched with a new pid each time). An assistantd report and ReportCrash's own Panics and Baseband directories are present too.
- **Clock.** The uptime read 0 in every header: gettimeofday (116) fills in the time only when its tp argument isn't NULL, and the gate passed NULL. The real-time clock starts at 0, so crash reports are named 1969-12-31-16xxxx (PST).
- **Stale monitor.** The table and crash lines came from the build before the crash-directory fix ("ary/Logs/..."). The image had been packed from a root filesystem that still held the older binary.

Changes:
- gettimeofday passes its buffer.
- The schedule counts from the monitor's start.
- lockdownd is watched too.
- Stackshots from round 1.
- A main-threads page: one line per process with its first thread's chain; processes idle in a run loop or with only dispatch threads share one line each.
- Crash reports are counted per process, and the first report of each is summarized: exception type and codes, dyld's or the app's message, and the top of the crashed thread.
- Kernel names are given only within 4 KiB of an exported symbol (hex otherwise): "kdp_set_ip_and_mac_addresses+5084" was a wrong name.
- `make bootimg ROOTFS=...` now reinstalls the monitor whenever it, its plist or the kernel symbols change (out/rootfs-mon.stamp).

### Run 53: the display driver (msmfb)

iOS 6's QuartzCore draws every frame on the CPU when there is no PowerVR driver (CA::OGL::SWContext), into IOSurfaces, and hands them to the display service: `IOServiceMatching("AppleCLCD")`, through IOMobileFramebuffer.framework's user client. So the GPU part needs no GPU driver. The display part is a new kext, kext/msmfb, which provides AppleCLCD (a subclass of IOMobileFramebuffer, so libMobileGestalt's `IOServiceMatching("IOMobileFramebuffer")` finds it too) on the MSM8916 MDP5 pipe that LK lights.

- **What it does.**
  - Reports a 640×960 display (iPhone 4S points).
  - Copies each swapped surface (`SwapEnd`, a 216-byte record; layer 0, or the lowest layer set) into one of two 3 MiB flip buffers after the console buffer.
  - Points the MDP pipe at that buffer, which shows a 540-wide window 48 pixels in.
  - Sends QuartzCore its vsync callbacks (frame count, time, period) every 16.7 ms while any client has them on. Those drive its rendering.
  - `/vram` (IOSurface's memory) now starts after the flip buffers: 10 MiB, to the end of cont_splash.
- **How it gets in.**
  - The kernelcache's prelinked area is full, so the kext takes the place of AppleH4PCLCD (the A5's CLCD driver; its device is disabled, and nothing depends on it).
  - tools/kextinject.py overwrites that kext's executable and its PRELINK_INFO entry, after checking the kernel UUID.
  - Kernel imports come from the kernel's own symbol table (tools/kimports.py). tools/mkkext.py packs the linked ELF as a prelinked kext Mach-O.
  - `make kext` writes fw/n94/kernelcache.display.
- **Boot it.**
  ```
  make bootimg STOCK=<stock boot.img> KERNEL=fw/n94/kernelcache.display DEVTREE=fw/n94/DeviceTree.n94ap.bin ROOTFS=fw/rootfs/root.hfs CONFIG=payload/config-root IMG=out/surnia-root.img
  fastboot boot out/surnia-root.img
  ```
  Boot-arg `msmfb=0` turns the driver off (the console stays up).
- **What to look for.**
  - A kernel log line like `msmfb: RGB0 540x960 at 83200000 (video mode), display 640x960, flip buffers 83400000 83700000, vsync ...`. The console stops changing at the first swap, because the panel then shows QuartzCore's frames.
  - backboardd still waits on lockdownd (run 52), and nothing swaps until it gets past that. If the screen stays on the console, the monitor's main-threads page shows where backboardd is.
- **Left out (TODO in kext/msmfb/fb.c):**
  - Overlay layers 1 and 2.
  - Scaled layers.
  - Vsync from the MDP interrupt rather than a timer.
  - Panel power-off.

#### Run 53, continued: the eMMC and microSD driver (MSMSDHC)

The same kext (now bundle org.surnia.driver.MSM8916) also drives both SD controllers as IOBlockStorageDevices, so IOStorageFamily publishes real disks: IOMedia, the partitions (GPT on the eMMC, MBR or GPT on a card) and /dev/diskN.

- **Files.**
  - kext/msmfb/sdhc.c: the host and card driver. It does the sdhci-msm v4 bring-up (GCC block reset, iface and core clocks, vendor-spec power-on value, HC_MODE, power-request acks), then SD init (CMD0, CMD8, ACMD41, CMD2/3/9/7, 4-bit) or eMMC init (CMD1, EXT_CSD, 8-bit with a read-back check). Transfers are polled PIO at 25 MHz, up to 128 blocks per command, with Auto-CMD12.
  - kext/msmfb/sdcore.c: the hardware-free parts (command encoding, CSD/CID/EXT_CSD, clock and LDO tables), host-tested by tests/host/test_sdcore.c.
  - kext/msmfb/sdblk.c: the IOBlockStorageDevice subclass.
  - kext/msmfb/iomap.c: the register windows shared by display and storage.
- **The IOBlockStorageDevice slot map.** IOStorageFamily is stripped, so the slot map was read from its code and from DiskImages' subclass.
  - The metaclass is at 0x805a21e8 and the vtable at 0x8059fa70 (Makefile KEXT_EXTRA). doAsyncReadWrite is slot 230, the reporting methods are 213–226, and the older doAsyncReadWrite forms are 206/227.
  - If a slot this map treats as implemented is still the pure virtual, the storage class turns itself off and logs `msmsd: ... slot N is pure here`. The display keeps working.
- **Personalities.** MSMSDHC-eMMC (msm-slot 1) and MSMSDHC-SD (msm-slot 2) on IOResources. Each instance starts a worker thread that brings up its slot and, only if that works, calls registerService. All I/O runs on that thread through a 64 KiB bounce buffer.
- **The eMMC is read-only.**
  - The driver reports it write-protected, refuses writes at queue time, and sdhc_write refuses slot 1.
  - The only eMMC state it changes is the volatile bus width.
  - If the card is not on the user-area partition (PARTITION_CONFIG & 7), it is left alone.
- **SD card power.** L11 (card) and L12 (I/O) are set to 2.95 V through SPMI, but only after their TYPE/SUBTYPE are checked. If the arbiter says APPS doesn't own them, the log says `cannot set ... SD power needs an RPM request`.
  - TODO: the RPM SMD request (resource ldoa 11/12, keys swen and uv).
  - The card-detect GPIO is 25, active low.
- **Boot-arg** `msmsd=<mask>`: bit 0 is the eMMC, bit 1 the SD card (default 3). `msmsd=0` turns storage off.
- **Log lines.** With the default image (out/surnia-root.img, RAM-disk root) expect:
  - `msmsd1: eMMC: MCI version ...`
  - `msmsd1: eMMC <name> rev x.y, mid .., NNNN MiB, 8-bit, 25000 kHz`
  - The same for msmsd2 if a card is in.

  Failures say which step failed: clocks, power request, CMD1/ACMD41 busy, identification, or `no card in the microSD slot`.
- **Root on the microSD card (optional).**
  - `tools/sdroot.sh fw/rootfs/root.hfs out/sdroot.img` makes a card image: an MBR with one type-0xAF partition at 1 MiB, holding a copy of the root whose fstab says `/dev/disk0s1`. IOFDiskPartitionScheme's Content Table maps 0xAF to Apple_HFS, and macOS reads the image the same way.
  - Write it to a card with `sudo dd if=out/sdroot.img of=/dev/rdiskN bs=4m` (check N with `diskutil list` first: it overwrites the whole card).
  - Then build the boot image without ROOTFS:
    ```
    make bootimg STOCK=<stock boot.img> KERNEL=fw/n94/kernelcache.display DEVTREE=fw/n94/DeviceTree.n94ap.bin CONFIG=payload/config-sd IMG=out/surnia-sd.img
    ```
    The image is 12 MB instead of 250 MB, and there is no 530 MiB RAM disk taking up memory.
  - payload/config-sd has no `rd=`, so IOFindBSDRoot waits for the first Apple_HFS media. It uses `msmsd=2`, so the eMMC isn't touched.
- **Left out (TODO in kext/msmfb/sdhc.c):**
  - ADMA2.
  - High speed (50 MHz).
  - SD power through the RPM.
  - Hot-plug.

**Run 53 on hardware (IMG_8386): the kext faulted while loading.**
- The panic came right after corecrypto's FIPS POST: `kernel abort type 4 ... fault_addr=0x10`, pc 0x80235852 in getsectdatafromheader, called from OSKext::jettisonLinkeditSegment. The path to it was IOService::probeCandidates → IOCatalogue::isModuleLoaded → OSKext load, so the AppleCLCD/MSMSDHC personalities had matched.
- Cause: the kernel takes a prelinked kext's Mach-O header from `kmod_info->address`. kextcache fills that field (and `size`) at prelink time, but mkkext left them 0.
- Fix: tools/mkkext.py now writes address = load address, size = executable size, hdr_size = 0, the same values as Apple's prelinked kexts (e.g. AppleARMPlatform). The built-image test checks this.
- OSRuntimeInitializeCPP finds `__mod_init_func` through the same field, so the classes could not have registered either. Kernel crc 3e531f5e.

### Run 54: iOS boots from the microSD card (IMG_8388)

out/surnia-sd.img with the card written by tools/sdroot.sh. **The kext loads, the display driver starts, and the root is the microSD card.**
- `msmfb: RGB0 540x960 at 83400000 (video mode), display 640x960, flip buffers 83600000 83900000, vsync INTF1 frame counter`.
- `msmsd2: L11 (card): on, 2950000 uV` and `L12 (I/O): on, 2950000 uV`: both were already on at boot, so no PMIC write was needed. Then `SD: MCI version 1000002e, SDHCI version 2e02, caps 302dc8b2` and `SD SM32G rev 8.0, mid 03, 30436 MiB, 4-bit, 25000 kHz`.
- `Got boot device = IOService:/IOResources/MSMSDHC/IOBlockStorageDriver/SD SM32G Media/IOFDiskPartitionScheme/Untitled 1@1`, `BSD root: disk0s1`.
- fsck_hfs then checked /dev/rdisk0s1 and repaired the directory count macOS had changed by adding .fseventsd. So writes work too. `/dev/disk0s1 on / (hfs, local, noatime)`, and launchd, surniamon and ~55 daemons are up.
- `msmsd: slot 1 off` appears several times: IOKit retries the eMMC personality whenever IOResources is re-registered. This is harmless.

**The Lock Screen blocker, found.** The chain:
- SpringBoard waits in BKSDisplayServicesStart on backboardd.
- backboardd waits on lockdownd.
- lockdownd's main thread is in Security.framework's ServerCommandSendReceive, waiting on securityd.
- securityd, installd and imagent are in uninterruptible IOConnectCallMethod calls into AppleKeyStore.

AppleKeyStore (0x80b2c000) calls `IOService::waitForService(serviceMatching("IOAESAccelerator"), NULL)` at 0x80b2d502: no timeout. It then casts the result to IOAESAccelerator, because it needs the UID key to wrap class keys. The A5 AES engine's node is disabled, so the wait never ends. ("keybagd has not registered (yet)" at 0x80b2dde2 is only a log line.)

Next: an IOAESAccelerator subclass in the kext that does AES in software with a per-device stand-in for the UID key. This is the TODO(keystore) in tools/build_rootfs.sh.

### Run 55 (prepared): a software IOAESAccelerator for AppleKeyStore

The user approved a software stand-in for the UID key, since nothing on this phone is meant to be secret. **MSMSoftAES** (kext/msmfb/aesdev.c, AES core in kext/msmfb/aes.c) is an IOAESAccelerator subclass that does AES-CBC in software.

**The interface**, read from IOCryptoAcceleratorFamily 1.0.1 (0x804ce000), AppleCDMA's CDMAAES (0x80859000) and AppleKeyStore (10B329 N94):
- **Vtable slots.** IOAESAccelerator's are 206–216, after IOService's 206 (offset = slot × 4 from the vptr).
  - 208: `performAES(plainMD, cipherMD, length, iv, op, key, plainOff, cipherOff, completion, param)`.
    - It checks the length is a multiple of 16, at most 512 KiB, the key size, and buffer alignment against this+0x70.
    - It fills an IOAESAcceleratorCommand from its pool and runs slot 214 (submit) in the command gate.
  - 214, submit: a synchronous request no longer than this+0x6c goes to slot 212 (the "fast path"). If 212 returns kIOReturnNotAligned, or the request is async or too long, it is queued: 215 starts a quantum through 210, which must end in 211 (quantumDone); synchronous callers then sleep on the gate.
  - 209: "is key N available". AppleKeyStore asks about 2001 (UID+); the default answer is no.
  - 206 returns "AES-CBC". 213 disables a key (default: nothing). 114 getWorkLoop makes the family's own workloop.
- **Command layout** (0x48 bytes): +0x10 plaintext MD, +0x14 ciphertext MD, +0x18 length, +0x1c IV pointer, +0x20 op, +0x24 key info, +0x28/+0x2c the two offsets, +0x30 max quantum, +0x34 done, +0x38 this quantum, +0x3c status, +0x40/+0x44 completion.
- **Ops.** 0 and 2 encrypt, 1 and 3 decrypt. 0 and 1 also write the last ciphertext block back to the caller's IV; CDMAAES reads it back with readBytes, after the quantum for 0 and before it for 1.
- **Key info.** +0 is bits (128/192/256), +4 is up to 32 key bytes, +0x24 is the key id: 0 means the key bytes, 2000 is the UID, 2001 is UID+ (CDMA slot 15), 1000–1006 are GID and similar, 3000 is the "scrambler".
- **Derived keys (start).** IOAESAccelerator::start (slot 88, 0x804cf64d) derives keys 2100–2999 from a table the subclass sets at this+0x60: entries of {id, base key, 16-byte seed}, count at +0x64 if the provider has no "SecureRoot" platform function, else +0x68. Each seed is encrypted with its base key, and the results become plain 128-bit keys.
- **Rest of start.** It sets the "CrashReporter-ID" property to SHA-1(AES_UID(/chosen unique-chip-id)). It then waits for the IOBSD resource, makes /dev/aes_0, and registers the service.

**MSMSoftAES:**
- **Overrides.** Slot 212 runs the whole request. Slot 210 runs one quantum and then calls 211.
- **Fields.** this+0x6c = 512 KiB, so every synchronous request takes 212 (none can reach the queue and sleep after an already-delivered wakeup), and this+0x70 = 1.
- **Data path.** Data moves through a 4 KiB buffer with readBytes/writeBytes. Everything runs in the command gate, so one buffer and one key schedule serve all requests. Both are wiped after each request.
- **Keys.**
  - Key id 0: the caller's key.
  - Key id 2000: the stand-in UID. It is AES-256-ECB, under the fixed key "surnia: stand-in for the AES UID", of two blocks holding /chosen unique-chip-id. It is pinned by tests/host/test_aes.c, because changing it would orphan existing keybags.
  - Everything else: kIOReturnUnsupported.
- **Derived-key seeds.** For ids 0x835, 0x899, 0x89a and 0x89b, the seeds are this port's own ("surnia key 0835" etc.), not Apple's.
- **Matching.** It matches IOResources with IOResourceMatch **IOBSD**. IOAESAccelerator::start waits for IOBSD anyway, so matching earlier would hold up the IOResources matching thread, and with it MSMSDHC.
- **Not secret.** The shim sets /chosen unique-chip-id to FNV-1a-64 of LK's `androidboot.serialno=`, read from the whole FDT bootargs property. The UID is therefore unique per phone but computable by anyone who knows the serial. If there is no serial, the shim says so on screen, the kext logs it, and the id stays 0.
- **Kernelcache.** The kext is now 0xc000 bytes (the slot is 0xe000). Its __PRELINK_INFO entry is 300 bytes longer than AppleH4PCLCD's, so kextinject now lets the section grow into the zero padding before the end of the file (627 bytes, inside the segment's vmsize), as long as no other segment's data is there.
- **Also fixed.** kern.h had kIOReturnNotWritable as 0xe00002e2 (kIOReturnNotPermitted); it is 0xe00002cf.
- **Tests.** test_aes covers FIPS-197 C.1–C.3, SP 800-38A F.2 CBC for 128/192/256 (checked against openssl), chaining across calls, in-place operation, random round trips and the UID derivation: 161 checks. test_host checks the serial parsing and unique-chip-id. test_tools checks the personality and the IOCryptoAcceleratorFamily library.

**What to look for on the phone** (kernel crc 862d03ca, out/surnia-sd.img, same SD card):
- On the shim screen before the jump: `unique-chip-id XXXXXXXXXXXXXXXX (from the serial)`.
- In the kernel log: `MSMSoftAES: software AES-CBC; stand-in UID key from unique-chip-id (not secret)`.
- Then AppleKeyStore's wait ends, securityd/lockdownd/backboardd should get past their waits, and SpringBoard should reach BKSDisplayServicesStart's return. keybagd was removed from the root (TODO(keystore) in tools/build_rootfs.sh), so "keybagd has not registered (yet)" will still be logged. Whether AppleKeyStore needs it to create the system keybag is the next thing to see.

**Run 55 on hardware (IMG_8397).**
- **First try: `msmsd2: microSD card not available`.** A warm reset leaves the card powered in whatever state the last boot left it. Reseating the card fixed it. (A power cycle from the kext was tried next, in run 56, and is not possible: see there.)
- **Second try: boots as in run 54.** `MSMSoftAES: software AES-CBC; stand-in UID key from unique-chip-id (not secret)` appears. But securityd, installd and imagent are still in uninterruptible `io_connect_method`, so lockdownd, backboardd and SpringBoard wait as before.
- **The next wait: effaceable storage.** AppleKeyStore at 0x80b2dbe4: `waitForService(serviceMatching("AppleEffaceableStorage"), NULL)`, again with no timeout. The effaceable area is the NAND region that holds the key wrapping the keybags; surnia has no NAND. Just before the wait (0x80b2db96), AppleKeyStore checks `IODeviceTree:/defaults` for a `no-effaceable-storage` property. If it is present (only its presence is checked), it logs "disabling use of effaceable storage, using fake key" and uses a zero key instead of waiting.
- **Fix in the shim.** `xnu_no_effaceable_storage` renames /defaults `kern.hibernation_min_processes` (a sysctl default for hibernation, unused on iOS) to `no-effaceable-storage`. ADT properties cannot be added, only renamed. It is host-tested.
- Kernel crc cf30ac16.

**Run 56 (IMG_8400): the card stuck again after a warm reset.**
- Log: `msmsd2: SD select failed (00000002)`, then `L11 (card): cannot switch it off (not owner)`, then `microSD card not available`.
- **Error 2 means no command-complete.** It is the driver's E_NOCMPL: CMD9 or CMD7 got no command-complete and no error interrupt for 1 s. CMD0/8/ACMD41/CMD2/CMD3 had worked just before, so the card answers but is left in an odd state by the previous boot. A power cycle clears that (reseating the card did).
- **No power cycle from this CPU.** The SPMI arbiter refuses the apps processor's writes to L11's enable register: the RPM owns L11/L12. The power-cycle code is removed again.
- **TODO(sd-power), in sdblk.c:** switch the card off and on through an RPM SMD request.
- **Until then.** The worker retries the whole bring-up 3 times, 250 ms apart. CMD9 and CMD7 failures are now logged separately, with the RCA and, for CMD7, the present-state register. Reseating the card after a warm reset always works.
- The effaceable-storage fix (/defaults no-effaceable-storage) has not run yet: this boot stopped before the root was found.

**Run 57 (IMG_8401): SD retries work; AppleKeyStore still holds securityd.**
- **SD.** After the warm reset the card first answered `SD card did not leave busy (ACMD41 OCR 00ff8000, CMD8 ok)`. `retry 1 of 3` brought it up (SM32G, 4-bit, 25 MHz), and the root mounted.
- **Userland as in run 55.** securityd (24), installd (40) and imagent (51) are in U `io_connect_method`. lockdownd is in ServerCommandSendReceive, backboardd in lockdown_copy_value, SpringBoard in BKSDisplayServicesStart.
- **No `AppleKeyStore: disabling use of effaceable storage` line.** The rename itself works: `xnuplan` now applies it to the real DeviceTree.n94ap.bin, and /defaults gets `no-effaceable-storage`. So AppleKeyStore never reached its effaceable-key loader. Both of its waits turn out to be lazy, made on first use by the user client, not in start:
  - 0x80b2d4e0 waits for IOAESAccelerator, then asks slot 209 about UID+ and runs a self-test;
  - 0x80b2db44 loads the effaceable key, with the lck_rw at +0xa8 held exclusively.
  - Where securityd blocks is therefore still unknown: one of these two waits, or that lock.
- **IOAESAccelerator::start, read in full.** IOResources answers `callPlatformFunction("SecureRoot")` with kIOReturnUnsupported, so start derives the seed keys (0x804cfa48: four seeds with stride 24, then CrashReporter-ID from /chosen unique-chip-id). Each goes through performAES and then submit. A synchronous request no longer than +0x6c takes the fast path (slot 212); 0xe00002d0 from it means "queue it". Then start waits for IOBSD, calls cdevsw_add and devfs_make_node "aes_0", sets IOUserClientClass, and calls registerService. MSMSoftAES fits all of this.
- **Run 58 probes (boot image only).** MSMSoftAES now logs:
  - `registered (/dev/aes_0)` when base start returns;
  - `a client found the service` on the first slot-209 question, which AppleKeyStore asks as soon as its waitForService returns;
  - its first 16 requests (key id, bits, op, length, result).
- **The monitor (on the card, optional).** It now watches securityd instead of lockdownd. For a thread in U state it prints the rest of the kernel chain; kext frames show as hex, to look up in the kernelcache.

**Run 58 (IMG_8402): the AES service is up, but AppleKeyStore never gets it.**
- **On screen:** `MSMSoftAES: #1`…`#5 key 2000 (128 bits) op 0, 16 bytes: 0` (start's seed keys and CrashReporter-ID), then `MSMSoftAES: registered (/dev/aes_0)`. After the root mounted, `#6 key 0 (128 bits) op 0, 16 bytes: 0` appeared during the FIPS user-space check, from /dev/aes_0 or its user client.
- **Never on screen:** `a client found the service`. So AppleKeyStore's `waitForService(serviceMatching("IOAESAccelerator"))` (0x80b2d502) did not return. If its user client reached the lazy getter at all, it is blocked there. securityd, installd and imagent are as before.
- **No other driver matches this service.** The prelinked personalities that would be tried on it (IOProviderClass IOService) all need an IONameMatch. Yet waitForService returns only once IOKit's matching has finished with the service (kIOServiceMatchedState), and that runs on the config threads after registerService.
- **Run 59 probe.** For 90 s, a thread logs the service's state bits, its busy count, the registry root's busy count, and whether `copyMatchingService` by class finds it. It logs only on change.
- Kernel crc 45f93a46.

**Run 59 (IMG_8403): the AES service is matched; AppleKeyStore just never asks for it.**
- **Watcher output:** `0s: state 1e, busy 0, root busy 2, lookup finds it`, then `1s: … root busy 1 …`, and no change after that for 90 s.
- **What it means.** The service is registered, matched and first-published within a second of start, well before the root mounts. Any later `waitForService(IOAESAccelerator)` would return at once. So AppleKeyStore's AES getter (0x80b2d4e0) is never reached, and securityd's uninterruptible `io_connect_method` is blocked on something else.
- **One service in the registry stays busy for good** (root busy 1).
- **Run 60 probes.**
  - **Busy list (boot image).** At 10 s and 60 s, while the root is busy, MSMSoftAES lists the busy services (depth, name, class, busy count). Busy counts add up toward the root, so the deepest entry listed is the stuck one.
  - **Monitor update without rewriting the card.** `tools/sd_update_mon.sh` copies the new surniamon onto a card macOS has mounted: it watches securityd and prints full kernel chains for U threads.
- Kernel crc 429def76.

**Run 60 (IMG_8408): what securityd waits for — a system key bag.**
- **Busy services** (10 s and 60 s, unchanged):
  - `2 N94AP IOPlatformExpertDevice 1`
  - `3 AppleARMPE AppleARMPE 2`
  - `4 cpu0 IOPlatformDevice 1`
  - `4 arm-io IOPlatformDevice 1`
  - The matching of cpu0 and arm-io never finishes, so a driver's probe or start on each still runs. Not what securityd waits on; to look at later.
- **securityd, with the updated monitor (kernel chain of its U thread):**
  - `MKBGetDeviceLockState < AppleKeyStoreGetDeviceLockState < IOConnectCallMethod < io_connect_method`
  - `IOCommandGate::runAction < 80b2f91f < 80b2f339 < 80b2ec51 < IOEventSource::sleepGate < IORecursiveLockSleep < lck_mtx_sleep`
  - Selector 17 (device lock state, 0x80b2f310) first calls 0x80b2ec3c: `while (!(keystore[+0xb8] & 1)) commandSleep()`.
- **The ready flag (+0xb8) is set only when a system bag is set:** selector 5, "set system bag" (handle in, at 0x80b2f1a0), or 0x80b2e41c. Selectors 8, 9, 17, 18 and 21/22 wait for it; 2, 3, 5 and 6 do not.
  - On an iPhone, keybagd sets the bag at boot from /private/var/keybags/systembag.kb, which restore wrote.
  - keybagd decrypts that file's outer layer itself (CommonCrypto), with a key from effaceable storage.
  - surnia has neither the file nor effaceable storage, and keybagd is removed (run 44: it reboots to recovery without the bag).
- **mobile_obliterator** creates the bag with `MKBKeyBagCreateSystem(NULL, "/private/var")`, but only after wiping /private/var.
- **MobileKeyBag's own calls (shared cache):**

  | Address | Call | Selector |
  |---|---|---|
  | 0x355385b0 | create | 2 (flags 0, passcode struct) → handle |
  | 0x35538208 | copy | 3 (handle → bytes, 32 KiB buffer) |
  | 0x35538628 | load | 6 (bytes → handle) |
  | 0x35538370 | set system | 5 |

  Every client may set the system bag here: `booted from secure root: give device keybag access to everyone` sets the client's +0x83 flag.
- **Fix: /usr/libexec/surnia_keybag** (keybag/), launchd job org.surnia.keybag (RunAtLoad, LaunchOnlyOnce).
  - If /private/var/keybags/surnia-systembag.raw exists, it loads that and sets it as the system bag.
  - Otherwise, or if the load fails, it creates a bag with no passcode, sets it, copies it out and saves it, writing it beside the old file and renaming it over.
  - The saved bag is the kernel's own, with its class keys wrapped by AppleKeyStore with the UID key (MSMSoftAES's stand-in, the same each boot), so the next boot gets the same keys.
  - It is a dyld-loaded Mach-O built by the Mac's clang and ld64 against text stubs (keybag/*.tbd). All 18 imports were checked against the 10B329 shared cache.
- **Install.** tools/rootfs_add_mon.sh puts it into root images. tools/sd_update.sh (replacing sd_update_mon.sh) puts it on a mounted card: as root, with ownership on, files root:wheel.

**Run 61 (IMG_8411): the system bag unblocks userland; the first frames are swapped.**
- `surnia_keybag: new system bag set, but not saved (e00002f0)`, after `AppleKeyStore:cp_key_store_action(1)` twice. Selector 3 (copy) after selector 5 (set) answers kIOReturnNotFound: once set, the handle no longer names the bag. MKBKeyBagCreateSystem saves before it sets. Fixed: create, copy, set, save.
- securityd finished its work and exited (launch on demand). backboardd got past lockdownd and swapped frames.
- `msmfb: overlay layers left out (base, mask) (0, 2)`, then `msmfb: surface format is not 4-byte BGRA/ARGB (format, bytes per element) (1111970369, 1)`: the surface is 'BGRA', but its IOSurfaceBytesPerElement (+0x6c, verified in IOSurface::init 0x808bc17a) is 1.
  - IOSurface's own default for 'BGRA' is 4 (0x808bc29c), so the client set 1.
  - fb_plan_copy now goes by the format, and checks bytes per row ≥ width × 4 instead (new FB_PLAN_PITCH). It logs the first frame's geometry once (`msmfb: first frame: …`).
- The console then went black with the backlight on, at about 190 s. Swaps were reaching the display, but every frame was refused.

**Run 62 (IMG_8413, with its post-mortem IMG_8414): iOS's frames are on screen, and they are black.**
- `surnia_keybag: new system bag set and saved (1280 bytes)`.
- At about 137 s the console gave way to a black screen with the backlight on.
- The post-mortem (Power-key warm reset, then the shim's recovered msgbuf) shows:
  - `msmfb: first frame: surface 3, 640x960, 2560 bytes/row, 1 bytes/element, length 2457600`, with no error after it;
  - `overlay layers left out (base, mask) (0, 2)`;
  - a process list with SpringBoard alive, plus DataMigrator, lockbot, librarian, accounts, assetsd, lsd, tccd, distnoted and a relaunched securityd. So userland went well past the first frame.
- **Change:** swaps are now composited. The bottom layer is copied; the layers above it are blended over it (premultiplied source-over, fb_blend_row, host-tested; BGRA/ARGB byte order handled). Each layer slot is logged once: `msmfb: layer N: surface, size, format, destination, lit/sampled pixels`. This tells us which layer carries the picture if the screen stays black.
- **m0xnu comparison** (tools/xnushim/disp.c): it scans out only the first non-null surface of the swap, with no blending, and renders through Mesa/Lima. Its mkxnu.py notes the same AppleKeyStore selector 17 deadlock (MKBGetDeviceLockState), which it short-circuits in the kernel.

**Run 63 (IMG_8415, post-mortem IMG_8416): both layers of the first frame are black.**
- `msmfb: layer 0: surface 3 640x960 'BGRA' 2560 bytes/row, to 640x960 at 0,0; 0 of 300 sampled pixels lit`, and the same for layer 1 (surface 1).
- Only each layer's first swap was logged, so this does not say whether later frames have content.
- **Suspect:** IOSurface keeps the client's IOSurfaceCacheMode at +0x88 (IOSurface::init 0x808bc560). A write-combined surface is written by user space around the data cache, so readBytes (a cached view) can return stale lines, such as the zeros from allocation.
- **Changes:**
  - Surfaces with a cache mode are read through `IOMemoryDescriptor::map(cache mode)`.
  - Each layer is logged at its swaps 1, 60, 600 and 3600, with the cache mode.
- Kernel crc 9282a1b2.
- **Result (user report): the Apple logo is on screen.** iOS's own frames now show. The cached reads of uncached surfaces were what kept the screen black. The logo is drawn by backboardd until SpringBoard's first frame.
- **Result (user report, 2026-12-14): past the Apple logo, iOS's UI is on screen.** The first time iOS 6 has reached SpringBoard's own UI on surnia.

**Run 63b (IMG_8420, photos IMG_8419/8421/8422): "slide to set up", then a loop.**
- The activation Lock Screen ("iPhone", "slide to set up") is drawn correctly. The slider's knob shows a blank box where the arrow should be, then the screen goes black, and the Apple logo comes back. This repeats.
- **Crash reports on the card** (/var/mobile/Library/Logs/CrashReporter; shared cache slide 0xfc7000):
  - SpringBoard, SIGABRT: IMCore → `ABAddressBookCreateWithOptions` → `ABCDBContextCreateWithPathAndAddressBook` → `CPSqliteConnectionBeginTransactionType` → `CPSqliteStatementPerform` → AppSupport's error handler → integrity check → "%s passed the integrity check, but we exited anyways" → abort.
  - calaccessd, SIGABRT on the same path from `CalDatabaseCreateWithOptionsAndDatabaseDirectory`. voiced: SIGSEGV (not looked at).
- CPSqlite aborts on SQLITE_IOERR, SQLITE_CORRUPT and SQLITE_NOTADB (handler 0x33c1dc24, mask 0x04000c00). Its messages go to syslog, and nothing reached the card's log store.
- AddressBook.sqlitedb and its -shm are 0 bytes. Every other database iOS created on the card (sms.db, TCC.db, keychain-2.db …) is fine, so SQLite, WAL and locks work.
- **Cause:** AddressBook and Calendar are opened with `SQLITE_OPEN_FILEPROTECTION_*`. Apple's SQLite reads the file's class (fcntl 63) and sets the wanted one (fcntl 64); a failed set fails the open of the database (libsqlite3 0x39083afc) and of its -shm (0x3909583e, SQLITE_IOERR unless errno is EPERM). The kernel's `cp_vnode_setclass` (0x801b71b4) and `cp_vnode_getclass` (0x801b70e4) return EPERM on a mount without MNT_CPROTECT (0x80), which is what the SD root volume is.
- **Change:** kernel patch 0x801b7248: setclass on an unprotected mount returns 0 (the class has no effect there). TODO(cp) in the patch file covers real content protection.
- Kernel crc 121eef3c. The card is unchanged.

**Run 64 (kernel crc 121eef3c): further, still looping.**
- AddressBook and Calendar databases are now written (Calendar.sqlitedb 380 KiB, AddressBook WAL 286 KiB). No new CPSqlite abort.
- /var/logs/CrashReporter (root-only) holds six `SpringBoard-*.plist` stackshots, all `0xbe18d1ee`, "mediaserverd: RPCTimeout message received to terminate [0] with reason 'InitializeSystemSoundPorts'". There is also `Setup-*.plist`, `0x8badf00d` "com.apple.purplebuddy failed to launch in time".
- SpringBoard's main thread: `AudioServicesAddSystemSoundCompletion` → pthread_mutex_lock.
- mediaserverd: main thread `FigMediaServerStart` → `FigMovieStartServing` → `FigPlayerCMSessionOneTimeInitialization` (pthread_once) → mutex wait. A queue thread in `AudioObjectSetPropertyData` → VirtualAudio.plugin (0x17e5000) → mutex wait. A VirtualAudio thread idles in its run loop. VirtualAudio is the HAL plugin for the 4S audio hardware (IOAudio2 engines, Songbird DSP, ANC); this port has none.
- m0xnu (iOS 9, Exynos) keeps mediaserverd and VirtualAudio. It adds a native IOAudio2Device for its WM1811 codec (tools/xnushim/audio.c).
- **Change:** VirtualAudio.plugin is moved to /Library/Audio/Plug-Ins/HAL.surnia-off (build_rootfs.sh, sd_update.sh), so mediaserverd starts with no audio devices. TODO(audio): an MSM8916 IOAudio2Device.

### Touchscreen, step 1: the kernel driver (kext/msmfb/ts.c, tscore.c)

**Hardware** (stock DT 0231000.dtb):
- Synaptics RMI4 ("synaptics,synaptics_dsx_i2c") at I2C 0x20 on BLSP1 QUP2 (0x78b6000, GIC SPI 96, 400 kHz).
- SDA/SCL on GPIO 6/7 (function 3). Reset on GPIO 20, attention on GPIO 21, both active low.
- VDD from PM8916 L16, 3.1 V.

**MSMTouch** is an IOService on IOResources. Its bring-up thread:
- Turns L16 on over SPMI (whitelisted like L11/L12).
- Votes the BLSP1 AHB clock and runs QUP2's I2C core from the 19.2 MHz XO.
- Sets the pins, then pulses reset.
- Drives the QUP polled with v1 tags, as mainline i2c-qup does.
- Scans the PDT, finds F01 and F12 (register descriptors; max x/y from control 8, fingers from data 1) or the older F11.
- Sets F01 "configured" and enables the 2D sensor's interrupt bits.

After bring-up it polls the attention line. On each report it reads F01's interrupt status, then the finger data. Contact-count changes go to the log: the first 64, then every 256th.

**Delivery to iOS follows m0xnu (iOS 9):** a user client and a daemon dispatching IOHIDEvent digitizer events. That is step 2 (TODO in ts.c).

**Size:** the kext's class vtables are now allocated at load (kmod_vt_alloc). The kext fills its 0xe000-byte slot exactly, so step 2 needs more room; the next saving is fb.c's 2.5 KiB `layer_row` buffer.

Kernel crc 1bd68f19.

### Run 65: kernel log on the card

Run 65 used the kernel with the touch driver (crc 1bd68f19) and the card with VirtualAudio moved aside:
- The boot no longer loops. It goes black about half a second later than run 64, with the backlight on.
- No new crash or hang report was written. Every report on the card predates the plugin move.
- Touch did nothing visible in iOS, as expected: there is no HID daemon yet.

The post-mortem only shows the last page of the recovered kernel log, so the boot-time `msmts:` lines could not be read, even from a slowed video.

surniamon now reads the kernel message buffer every 3 s and appends the new text to /private/var/surnia-kmsg.txt on the card. It reads the buffer with proc_info call 4 (PROC_INFO_CALL_KERNMSGBUF, root only, the call dmesg uses).
- Text the ring overwrites between reads is marked as lost.
- The previous boot's file is kept as surnia-kmsg.prev.txt.
- mon_render's tests check the file: every line appears once, in order, with a mark where the ring overran.

Run 65's saved log (/private/var/surnia-kmsg.txt):
- `msmts: L16: unexpected regulator type 21/21` came at the same moment as `msmsd2: L11 (card): unexpected regulator type 00/04` (the SD driver's retry then worked).
- Both bring-up threads were using the SPMI arbiter at once, and spmi.c's APID cache has no guard. Each thread read another peripheral's registers.
- Fix: the kext now builds shim/src/spmi.c with -DSPMI_LOCKED, and every spmi_read/spmi_write holds a mutex (spmi_lock in kext/msmfb/iomap.c). The kernel crc is now 34a583bf.

The black screen: the only compositor line is `layer 0 swap 1: surface 1 640x960 'BGRA' … 6 of 300 sampled pixels lit`. iOS itself handed over an almost all-black frame; the display path is not dropping frames.

### Run 66: L16 belongs to the RPM

With the SPMI lock, both drivers read their regulators correctly. The log said:
- `L16 (touch VDD): off, 1800000 uV`
- `cannot set ... (not owner)`

The arbiter gives L16's channel to the RPM, not to the apps processor. The stock kernel switches L16 with an RPM request: rpm-regulator-ldoa16, resource "ldoa", id 16, qcom,set 3.

New code:
- **kext/msmfb/rpmcore.c** (hardware-free, 92 host checks against a simulated RPM). It locates the "rpm_requests" SMD channel (edge 15) through SMEM's global TOC. The channel's info pair and FIFOs may sit in the RPM message RAM (aux_base). It then does the CLOSED → OPENING → OPENED handshake, sends SMD packets (20-byte header), and builds RPM "req" messages and checks their "msg#"/"err" replies. Memory is reached only through 32-bit accesses.
- **kext/msmfb/rpm.c**:
  - Glue: the windows SMEM 0x86300000+1 MiB, RPM message RAM 0x60000+32 KiB and APCS IPC 0x0b011008 (bit 0 rings the RPM).
  - `rpm_ldo_on(16, 3100000 uV, 10 mA)` asks for the active set and then the sleep set.
  - ts.c calls it when the SPMI write is refused.

To make room, the AES tables (2 KiB) and fb.c's `layer_row` (2.5 KiB) now come from kmod_alloc. The kext is 0xcd38 bytes (slot 0xe000). Kernel crc ac874b15.

### Run 67: the touchscreen reads fingers

The RPM path worked the first time:
- `rpm_requests` uses word info, with 0x400-byte FIFOs at 0x60800/0x60c00 in the RPM message RAM.
- `ldoa16: 3100000 uV, 10 mA, on (acknowledged)`, then `L16: now on, 3100000 uV`.

The controller:
- PDT: F34, F01, F11, F54, F31, F1a, F55, F51. It is an F11 sensor, not F12.
- F11: 5 fingers, 541 x 961. F01 product "s2316b".
- Taps were reported at sensible positions, e.g. `report 71: 1 contact, first slot 0 at 201,776 z 86`.
- One F01 status-00 interrupt later in boot made the driver configure again, as designed.

iOS user space ran (surniamon wrote the log), but no `msmfb: layer 0 swap` line came: backboardd/SpringBoard never handed over a frame this time. surniamon now also copies its own pages (process table, watched threads, crash reports) to /private/var/surnia-mon.txt (previous boot: surnia-mon.prev.txt) so that can be read off the card.

### Run 68: iOS up, screen black, no crash

surnia-mon.txt (the first run with surniamon's pages on the card):
- Round 1 (63 s): SpringBoard (pid 71) is still waiting in `BKSDisplayServicesStart` for backboardd.
- Round 2 (146 s):
  - A new SpringBoard (pid 85, 13 threads) idles in `GSEventRunModal`, i.e. it is up and running its event loop. Setup (purplebuddy) is running.
  - securityd was relaunched on demand.
  - backboardd has used 35 s of CPU, 33.5 s of it in one render thread.
  - No new crash reports.

Kernel log: one `layer 0 swap 1` (6 of 300 pixels lit). The driver logged swaps 1, 60, 600 and 3600, so iOS swapped fewer than 60 frames and then stopped.

Touch reports arrived throughout, including a run of contacts at x = 540 (the sensor's right edge) with y 786-898.

**Leading explanation:** in runs 63b/64 the activation Lock Screen was drawn before SpringBoard crashed. Now SpringBoard survives, and the Lock Screen's short idle timer puts the display to sleep, because no touch or button event ever reaches iOS. uc.c accepted RequestPowerChange (selector 12) silently, so the backlight stayed on over the last frame.

**Changes (kernel crc 6b822dd0):**
- RequestPowerChange is logged with the swap counts so far (fb_power_change; TODO(display power): panel sleep and WLED off/on).
- Each refused user-client selector is logged once.
- Layers are logged at swaps 1, 2, 3, 10, 60, 600 and 3600.

### Run 69 (kernel crc 6b822dd0): the black screen is iOS putting the display to sleep

- `RequestPowerChange 0 -> 1` came before the first swap.
- Layer 0 then swapped 49 times. Every logged swap (1, 2, 3, 10) has 6 of 300 sampled pixels lit: the activation Lock Screen is a dark picture, and the sample is sparse.
- Then `selector 28 unsupported (out 1)`, then `RequestPowerChange 1 -> 0, after 49 swaps`.
- The touch reports in between are the user's taps, which iOS never received.
- Also refused: selector 27 (no arguments) and selector 19 (1 input) at startup. TODO: identify them in 10B329's IOMobileFramebuffer.
- Run 68's x = 540 contacts were faint (z 45-58) and came only before the first frame. Real taps read z 120-220 all over the panel.

**Next:**
- Deliver input to iOS: an IOUserClient on MSMTouch plus a launchd HID daemon. It posts digitizer events, plus keyboard events for Power (PMIC KPDPWR) and Home. iOS wakes the display on a button, not on a touch.
- Make RequestPowerChange 0/1 really switch the panel and backlight.

### Input to iOS: MSMTouchClient + surnia_hidd (kernel crc 65219627)

**Kernel:**
- ts.c polls the buttons every 16 ms:
  - Power and Volume Down from the PMIC (PON_RT_STS: KPDPWR, RESIN);
  - Volume Up from GPIO 107, active low, configured as an input with a pull-up.
- If the touchscreen fails to come up, the buttons still work.
- MSMTouch's newUserClient makes an MSMTouchClient (tsuc.c, root only). Its selector 0 copies `struct mts_report` (tsuser.h): seq, sensor range, contacts and buttons.
- AppleCLCD now publishes `crop-x` and `panel-width`. The panel shows columns 48-587 of iOS's 640-wide frame.

**User space:** hid/surnia_hidd.c, a launchd daemon (KeepAlive) built against .tbd stubs. Every import was checked in the 10B329 shared cache.
- It polls the user client every 8 ms.
- Contacts are dispatched with IOHIDEventSystemClientDispatchEvent, using the client from IOHIDEventSystemClientCreate (10B329 takes only the allocator, r0).
- Each change is one hand event (transducer 3), with a finger child per contact: new contacts get range|touch|identity|position, moved ones position, and lifted ones range|touch|identity with touch 0.
- x is mapped through the crop window, and y is y/max_y.
- backboardd (10B329) reads digitizer fields 5-10 and 0x14 only, and has no IsDisplayIntegrated (0x19), so that field is not set.
- Faint contacts at the very edge (z < 60) are dropped as grip.
- Buttons are consumer-page keyboard events: Power 0x30, Volume Up as Home (Menu, 0x40), Volume Down 0xea.
- It logs to /private/var/surnia-hidd.txt.

**Run 70 (first with surnia_hidd): no slide and no wake.**
- The kernel read every tap and the slide at the bottom (one contact held over reports 75-114). surnia_hidd, though, logged only 3 touches while the screen was on, then the buttons after it went dark.
- At 53 s, surnia_hidd was waiting in io_hideventsystem_open, and backboardd's main thread was in a dispatch_sync. SpringBoard was pid 75 at 53 s and pid 89 at 131 s, so it was restarted.
- What backboardd (10B329) does with our events, read from its code:
  - Its HID callback (0x63fc) takes events with no sender service; IOKit's _IOHIDEventSystemDispatchEvent passes them through when service is NULL.
  - Digitizer events go to 0xcf08, which ignores the service but drops everything while the proximity flag (0x464e0, set from proximity events) is set.
  - Keyboard events go to 0xdff4: consumer 0x30 becomes GSEvent 0x3f2/0x3f3 (lock button), and 0xea and 0x40 are handled too.
- Next: surnia_hidd timestamps its log, times each dispatch (flags ones that take ≥ 50 ms), counts kernel reports it skipped, and logs moves per touch. sd_update.sh copies the root-only /private/var/logs/CrashReporter reports to out/card-logs.

**Run 71: why touches did not arrive.**
- surnia_hidd was starved of CPU. backboardd draws on the CPU (no GPU driver) in a priority-54 thread, and only one core runs. Between monitor rounds 1 and 2 backboardd used 35 s of CPU.
- While the Lock Screen was shown, surnia_hidd did not run: 71 kernel reports went by unread, the slide included. When the display went off it caught up, and later taps and buttons went out in under 50 ms each.
- Fix: surnia_hidd's thread runs real-time (THREAD_TIME_CONSTRAINT_POLICY: 1 ms in every 8).
- The crash reports in /private/var/logs/CrashReporter all predate moving VirtualAudio.plugin aside (mediaserverd hung in it, so SpringBoard's InitializeSystemSoundPorts timed out).
- surnia_hidd's timestamps (mach_absolute_time via mach_timebase_info) run about 3x ahead of surniamon's 19.2 MHz clock, so only differences between them are meaningful. TODO(timebase): find which clock is right.
- Next risk: SpringBoard's main thread (priority 47) is also below the drawing thread. If the slider still lags, more cores (secondary CPU bring-up) or a cheaper draw path are next.

### Cheaper swaps, input logic tests, secondary-CPU probe (kernel crc 9db9e4d7; not yet run)

**Swaps (fb.c, fbcore.c):**
- Layers are copied only for the columns the panel shows (48-587 of 640), 16% less to read and write.
- Kernel mappings of uncached surfaces are kept across swaps: a 4-entry cache keyed by memory descriptor, least recently used dropped. Each holds its descriptor alive, and all are dropped at clcd_stop.
- Every 300 swaps (up to 30 times) the log says "msmfb: last 300 swaps: copy N us average, M us longest; waited W us average for a buffer". That measures the remaining cost, mostly the uncached read of iOS's surface.

**surnia_hidd:** its touch logic moved to hid/hidcore.c (no IOKit), tested on the Mac by tests/host/test_hidcore.c (125 checks).
- The test found that the panel's centre is frame column 318, not 320. crop_x is rounded down to 48 to keep the fetch address 64-byte aligned, and the mapping follows it.

**Secondary CPUs (shim/src/smp.c, shim/include/smp.h), stage 1:**
- MSM8916 uses "qcom,arm-cortex-acc" (stock DT), not PSCI.
- The shim calls TZ through the legacy SCM atomic BOOT/SET_ADDR call (r0 0x00401222; flags cpu1 0x01, cpu2 0x08, cpu3 0x20), falling back to the SMCCC id 0x82000101.
- It then powers each core through its ACC (0x0b088000 + n * 0x10000): APCS_CPU_PWR_CTL 0x33, 0x31, 0x39, 0x20038, 0x20008, 0x20088, with APC_PWR_GATE_CTL = 0x10000001.
- The cores run a pen (start.S smp_pen) copied to 0xBFFFF800, in the persistent-log region outside the kernel's RAM. Each records MPIDR/SCTLR/CPSR in a mailbox at 0xBFFFFF00, then waits in WFE for a release address.
- Opt-in with config cpus=4 (payload/config-smp, out/surnia-smp.img).
- The kext maps the mailbox and logs "msmsmp:" lines at start.
- Stage 2 (core 1 to iOS) is the next section.

### SMP stage 2: core 1 for iOS (kernel crc 491898db; not yet run)

**How iOS 6 starts a second core (10B329, read from the kernelcache).**
- AppleARMCPU (com.apple.driver.AppleARMPlatform, 0x803c1000) matches each /cpus/cpuN. Its start (0x803c2ff0, vtable slot 88) counts /cpus children (boot-arg "cpus" can lower it), reads "reg" and "state", and builds AppleARMFunction objects from the node's function-* properties: cpu_idle, platform_cache, ipi_dispatch, ipi_dispatch_other, enable_core.
- Each property is <phandle code arg>. The lookup (0x803c379c) waits *with no timeout* for a service whose property IOFunctionParent%08lX (the first word) equals empty data. Calls go to that service's callPlatformFunction("callAppleARMFunction", false, data, a1, a2, a3).
- On a secondary, ipi_dispatch, ipi_dispatch_other and enable_core are required; the boot CPU may lack them.
- Then ml_processor_register (0x80086b4c) builds the info struct; processor_start → cpu_start (0x8007d448) → PE_cpu_start → AppleARMCPU::startCPU (vtable 0x348), which only calls enable_core(1).
- The core then comes out of reset at the S5L reset stub, which arm_init (via 0x8007d8e0) copies to the physical bottom of the kernel's RAM (physBase) and cleans. The stub indexes a per-CPU table by MPIDR Aff0 and calls cpu_data+0xb0 = kvtophys(0x80086010), with r0 a boot struct.
- Other vtable slots: signalCPU (0x350) calls ipi_dispatch() for itself and ipi_dispatch_other(target) otherwise. initCPU (0x340) signals the core itself before marking it running. The IPI handler from ml_processor_register is cpu_signal_handler (0x8007c7e8, no arguments).
- Today all three function parents (aic 0x0E000000, pmgr 0x10000000, the L2 node 0x12000000) are disabled nodes, so cpu0's AppleARMCPU has been blocked in a matching thread at its first lookup. That is harmless, but it means no CPU registers through IOKit.

**The catch: the MMU-on sequence.** The secondary entry joins _start's shared code. It turns on the MMU while running at its physical address (0x800863e4), fetches up to the literal at 0x80086414 (which _start fills with VA 0x80086418), jumps there, then loads both TTBRs from TTBR0 + 0x4000 and flushes the TLB. On the iPhone VA == PA. On surnia the code's physical section (0x8C3 with physBase 0x8C300000) lies inside the kernel window, where it maps to root-disk memory, and idfix has removed the boot-time identity entry. The live table cannot be borrowed either: cpu0 uses that window.

**What was built** (shim/include/smp.h has the full scheme):
- **Config** smp_kernel=1 (with cpus ≥ 2): payload/config-smp2, out/surnia-smp2.img. It acts only if core 1 is parked in this boot.
- **Device tree** (xnu_smp_dt, after xnu_disable_iphone_devices; it checks every property before editing any):
  - cpu1's device_type is "cpu" again.
  - On cpu0 and cpu1, enable_core's argument becomes the core number, ipi_dispatch's becomes 0x100|core, and ipi_dispatch_other's becomes 0.
  - cpu_idle and platform_cache are renamed away: no platform action around WFI on the A53, and its L2 is reached by architected maintenance.
  - Host test plus the real tree: xnuplan reports "cpu1 for iOS: 0 failed edits".
- **Shim** (smp_handoff_prepare, just before the jump):
  - A 16 KiB bring-up L1 table at 0xBFFF8000 holding only two section entries: the identity section of the MMU-on code, and VA 0x800 → physBase.
  - Mailbox words: ENTRY (0x80) = physBase, TTB (0x84) = 0xBFFF8000.
  - The persistent log now ends at 0xBFFF8000, so the first boot of this shim starts a fresh log (the slot size changed).
  - smp_probe also clears the mailbox when cpus=1, so a warm reset can't leave an earlier boot's cores looking parked.
- **Kernel patches** (patches/hooks/smp.s at 0x800839a0; words from the new tools/hookasm.py; a tools test checks the kpatch file still matches the source):
  - smp_ttb1, at 0x800860c4: loads TTBR1 with the mailbox's table before the shared MMU-on code. TTBR0 keeps the kernel's table, so the kernel's own code at 0x80086418 switches to the real tables.
  - sgi_chk, at 0x80083248 in gic_irq: SGIs are EOI'd and handed to cpu_signal_handler instead of being disabled.
  - smp_cpuinit, at 0x8007d524 (cpu_machine_init's call of PE_cpu_machine_init): on each core once gic_init has run, it sets the banked GIC state (PPI 20 priority and enable, SGI 1, PMR, GICC enable). It also arms the virtual timer, unless it's already running unmasked, so cpu0's pending deadline is kept. It leaves the core's MPIDR at 0x802d1e70 + 4 × core.
- **Kext**: MSMSoftAES is also the function parent.
  - Before it registers, it sets IOFunctionParent0E000000 and IOFunctionParent10000000 (only when the mailbox has a hand-off), then overrides callPlatformFunction (IOService vtable slot 120).
  - 'Core' with a1 = 1 writes the core's release word with physBase and SEVs; the pen jumps there with the MMU off, as an S5L core leaves reset.
  - 'Core' with a1 = 0 (quiesce) is logged and refused. TODO(smp): power-collapse through the ACC with a TZ warm-boot address.
  - 'IPID' writes GICD_SGIR (SGI 1, to itself or to the target core), and has a new GICD window.
- **Kext space:** code off the hot paths (user clients, touch, RPM, iomap, kmod, the shared shim code) is now built -Os. The frame copy, AES and the SD data path stay -O2. text+rodata ends 0xc98 bytes before __DATA's page, so the kext again fits the 0xe000 slot.
- **surniamon** prints "cpus N, active M" (hw.ncpu, hw.activecpu) after each round header.

**What to look for (surnia-smp2.img):**
- shim: "smp: cpu1 goes to iOS: reset page 8c300000, bring-up L1 bfff8000 [8c3] [800]".
- msmsmp: "CPU platform functions published", then "cpu1 released to the kernel's reset page 8c300000".
- surniamon: "cpus 2, active 2".
- If it hangs instead, peek 0x802d1e70: a non-zero word 1 means core 1 reached cpu_machine_init, so the MMU bring-up worked.

**Risks not settled without hardware:**
- Whether TZ leaves CPUECTLR.SMPEN set on a core it cold-boots (coherency).
- Whether TZ puts SGI 1 in Group 1 on core 1.
- Whether cpu0's AppleARMCPU, now unblocked, does anything unwelcome once it registers.

### Touch input reaches iOS: runs 73-77 (2026-12-17)

- **Run 75, the events' route.** In IOKit 10B329 a client's dispatched event goes to the event filters, then backboardd's handler (backboardd+0x6094, always returns 0), then to clients with an event callback. surnia_hidd's listener client got its own control key back in 14 ms. Nothing from the main client arrived: it was made while backboardd's event system was still starting (its open waited 32 s). Events now go through a client made once the system is up, scheduled on a run loop. **Run 76: the Power button works.**
- **Run 77, backboardd's own touch log.** tools/bblog.py (run by sd_update.sh) sets BackBoardLogging = ["touch"] in mobile's com.apple.backboardd preferences and points backboardd's stderr (CFLOG_FORCE_STDERR) at /private/var/surnia-backboardd.txt. Every touch was delivered, but at "digitizer point: inf inf". backboardd scales the 0..1 position by `[[CADisplay displays][0] bounds]` (backboardd+0x73be, +0xd146), and the bounds were infinite: /chosen/display-scale was 0, as in the template (run 42's restored already printed "display-scale = 0").
- **Fix (shim):** /chosen/display-scale = 2 (the 640x960 frame is an iPhone 4S Retina screen) and /arm-io/clcd/dot-pitch = 326, both of which iBoot would fill in. Images rebuilt (out/surnia-sd.img, -smp, -smp2). Not yet run.
- **Run 78: touch works.** With display-scale 2, backboardd's log shows touches at real points (24-294 x, 52-441 y of 320x480) delivered to app contexts. Sliding and tapping work on Setup: the slide moved it on to its (white) next screen, and taps register. Power works too.

### Backlight, Setup, and local activation (2026-12-17)

Run 78 reached Setup with working touch, but a short Power press left the
screen black with the backlight still lit, and iOS held first on Setup and
then on the activation ("Connect to iTunes") screen.

- **Backlight (kext bl.c, qup.c; commits 29006aa, d1c13bb).** surnia's
  backlight is a ROHM BD65B60 at I2C 0x64 on BLSP1 QUP1 (stock DT
  bd65b60@64). The I2C code moved out of ts.c into qup.c, parameterised by
  controller (QUP2 for touch, QUP1 for the backlight). Run 79 confirmed the
  chip: it read ILED back as 127 and switched the light on with the display
  (RequestPowerChange).
  - A short Power press does not call RequestPowerChange: SpringBoard blanks
    the screen by setting backboardd's DisplayBrightnessFactor to 0, and
    IOKit's IOHIDDisplay forwards that as setProperties({brightness}) to the
    service with backlight-control (AppleARMBacklight on the N94). There was
    none. AppleCLCD (msmfb) now publishes backlight-control and
    IODisplayParameters.brightness{min 0, max 255, value}, and its
    setProperties override drives ILED (0 = off). Display power and iOS's
    brightness share one state in bl.c. Not yet booted.
  - TODO(display power): the panel still scans out while the backlight is
    off; see the DSI plan below. TODO(backlight): FadePeriod is ignored.
- **Setup skip (tools/nobuddy.py; commit c588b0c).** SpringBoard launches
  Setup.app when Preferences' PSSetupAssistantNeedsToRun() is true, which
  returns false at once when mobile's com.apple.purplebuddy ForceNoBuddy is
  true. nobuddy.py (run by sd_update) writes it for the current host, taking
  the host id from the ByHost files already on the card; Setup.app is left in
  place. Setting a preference, not deleting the app: a missing Setup.app
  would still be launched and could hang.
- **Local activation (tools/activate.py; commit 746f15d).** Past Setup,
  lockdownd (10B329) settles on Unactivated without a server record, and the
  activation screen holds. dealwith_activation (lockdownd+0xf1bc) already
  carries an all-local path that sets ActivationState=Activated and writes it
  to the data ark and the lockdown cache (the "Short circuiting activation
  state to Activated." branch at +0xf480, taken by factory/internal units).
  activate.py flips the one branch guarding it (+0xf22c, beq.w -> b.w, one
  byte 0x81->0xB9) so every boot takes it. No network. surnia is a Moto E,
  not an iPhone, and iOS 6 predates Activation Lock, so there is no account
  or anti-theft binding -- just the stock carrier/genuineness gate. The port
  boots amfi_get_out_of_my_way=1 cs_enforcement_disable=1 and runs unsigned
  binaries, so the stale signature is not checked. Original kept in
  private/var/surnia-orig/lockdownd. This makes the device look activated
  locally; it does not activate it with Apple (no iMessage/push/App Store).

**To test (surnia-sd.img, rebuilt):** boot past Setup and the activation
screen to the Lock Screen; a short Power press should blank the panel's
backlight fully and another should restore it; the brightness slider should
move the level. sd_update's last lines report the Setup and Activation
results; its saved kernel log has an "msmbl: backlight N" line per change.

### TODO(display power): DSI panel sleep/wake -- the plan

Not started: the kext has no DSI host path, only the MDP (pipe/mixer). To
power the panel itself down with the backlight, send the panel its DCS
sleep/display commands through the MDSS DSI host.

- **DSI host base:** mdss@1a00000; the DSI controller is dsi@1a98000
  (msm8916, mdss_dsi). Map one 0x1000 window (new iomap entry). Its AHB/core
  clocks are the MDSS clocks already voted (GCC_MDSS_*_CBCR in soc.h); LK
  leaves them on for the continuous splash, so no extra clock work is needed
  while the panel is already running.
- **Command send:** this panel runs in video mode (so->cmd_mode == 0,
  INTF1 timing engine on). A DCS short write (Sleep In 0x10, Display Off
  0x28, Sleep Out 0x11, Display On 0x29; all zero-parameter) goes through
  the DSI command path: write the packet to DSI_CMD_MODE_DMA (the embedded
  command FIFO / DMA buffer), set the packet length, then trigger
  DSI_CMD_MODE_DMA_SW_TRIGGER and poll DSI_INT_CTRL for CMD_DMA_DONE.
  Confirm the exact register offsets against LK's mdss_dsi command path
  before writing (read for the register meaning only, write original code).
- **Sequence:** off = 0x28 then 0x10 (then optionally gate the DSI/MDP
  byte-clock); on = 0x11 (wait >=120 ms per the MIPI spec) then 0x29. Order
  the backlight after display-on and before display-off so no unlit or
  half-driven frame shows.
- **Risk:** getting the host registers or the trigger wrong on a live
  video-mode panel can leave the screen stuck until a power cycle (recovery
  is holding Power ~9 s). Needs hardware iteration; implement behind the
  same power-change hook as bl.c and keep the backlight-only behaviour as the
  fallback until it is confirmed.

### A 16:9 display: iOS draws an iPhone 5 frame (2026-12-17; not yet run)

Until now iOS drew a 640x960 (2:3, iPhone 4S) frame, and the 540x960 panel
showed only its middle 540 columns: 48 columns were cut off on the left and
52 on the right. surnia's panel is 9:16, and so is the iPhone 5's 640x1136
(they differ by 0.15%). So msmfb now tells iOS its display is 640x1136
(IOMobileFramebuffer selector 8, GetDisplaySize). This is the same canvas
the iOS 6 "iPhone 5 resolution on a 4S" tweak set through IOMobileFramebuffer.
The MDP then scales the whole frame onto the panel, 0.844 in both
directions.

- **Only VIG0 can scale.** In mainline's mdp5_cfg.c msm8x16_config the RGB
  pipes have no MDP_PIPE_CAP_SCALE, so LK's RGB0 cannot do it. At iOS's
  first frame (flip_to), mdp_vig_switch makes the change in one CTL flush:
  - VIG0 gets LK's pipe's output rectangle, format and fetch config;
  - source 640x1136, PCMN filter (mainline's choice for downscaling) on
    every component, phase steps 640/540 and 1136/960 (1.0 = 1 << 21), CSC
    off;
  - VIG0 gets SMP blocks of its own from the free ones (client 1), as many
    as LK gave RGB0 (client 7), and at least 2. RGB0 keeps its blocks, so
    it fetches undisturbed until the flush lands;
  - CTL0 LAYER0: VIG0 takes RGB0's mixer stage, and RGB0 is unstaged.
  Register offsets are from mainline v5.15 mdp5.xml.h (SCALE_CONFIG 0x204,
  PHASE_STEP 0x210/0x214, CR steps 0x218/0x21c, INIT_PHASE 0x220/0x224,
  VIG OP_MODE 0x200, SMP_ALLOC_W/R 0x80/0x130, FLUSH_LM0 bit 6).
- **Guarded.** At start, mdp_vig_check reads LAYER0 and the SMP registers
  without writing anything. The planner (mdp_pick.c mdp_vig_plan, host
  tested) refuses in four cases: the scanout is not a staged RGB pipe in
  video mode; VIG0 is staged or holds blocks; LK's pipe holds no block
  tagged with its client id (the ids would then be unconfirmed); or no
  block is free. A refusal logs "msmfb: no VIG0 scaling (...): crop" with
  the raw registers and keeps the 640x960 crop, so iOS is never told 1136.
- **Touch** needs no daemon change. AppleCLCD publishes crop-x 0 and
  panel-width = frame columns shown (640), so surnia_hidd's existing
  mapping becomes x / max_x. It also publishes "scaled".
- **Cost.** The swap copy is the full 640x1136 frame instead of 540x960
  columns (40% more pixels), and QuartzCore draws 18% more. On one core
  that will show up in the "last 300 swaps" log line.
- **Kext space.** The new code fits the 0xe000 slot with 88 bytes to spare.
  hw_init and clcd_start are now built -Os.

**Images:**
- out/surnia-sd.img: tall, the default.
- out/surnia-sd-crop.img: payload/config-sd-crop, boot-arg msmfb_tall=0,
  the old 640x960 crop, as a fallback.

The card needs no update. Kernel crc b46c7a72.

**What to look for:**
- The boot console stays on LK's pipe until iOS's first frame, then the
  whole iOS screen fills the panel with nothing cut off at the sides.
- The Home Screen should have five rows of icons, as on an iPhone 5.
- Apps without a 568h launch image are letterboxed by UIKit (black bands
  top and bottom). That is expected iOS behaviour.
- Taps should land under the finger across the full width.
- Saved kernel log: "msmfb: tall: stage N, smp N (lk N) ..." at start, then
  "msmfb: VIG0 scaling on (25ed09 25dddd)".
- If the screen goes black at the first iOS frame, hold Power for 9 s and
  boot surnia-sd-crop.img. The saved kernel log has the VIG0 line to work
  from.
- MobileGestalt matches the screen against its known classes. If iOS still
  lays out as 4 rows or letterboxes SpringBoard, look for its "screen
  parameters are unexpected" line in the logs.

**Run 80 (2026-12-17): iOS ran, the panel did not show it.** Power still
toggled the backlight, so iOS was up. The saved kernel log:
- "msmfb: tall: stage 1, smp 2 (lk 2) 10707 1 0". The plan was accepted:
  RGB0 at STAGE_BASE holding blocks 0-1 (client 7), and VIG0 given the free
  blocks 2-3.
- "VIG0 scaling on (25ed09 25dddd)" at iOS's first frame.
- Then normal 640x1136 swaps with lit pixels ("101 of 360 sampled pixels
  lit").
So iOS drew and the copy ran, but VIG0 put nothing on the panel. The log
does not say which part failed.

Run 81 images (kernel crc d9afb6f0):
- **out/surnia-sd.img**: the tall frame, now with the *bilinear* filter.
  PCMN may need a coefficient table that nothing loads; bilinear needs none.
- **out/surnia-sd-vig.img** (payload/config-sd-vig, msmfb_tall=2): VIG0
  takes over *without* scaling and shows the frame's top-left 540x960.
  If this shows iOS, the switch works and the scaler is the problem. If
  it is black too, the switch itself is wrong.
- **out/surnia-sd-crop.img**: the old crop, as before.

Each prints "msmfb: vig N:" readbacks at the switch and at flips 2, 32,
62 and 92:
- INTR_STATUS/EN: underrun bits 24/26/28/30. They are cleared after each
  report, so a set bit later means underruns continue.
- CTL0 LAYER0 / FLUSH: FLUSH bits still set mean the flush never latched.
- VIG0 SRC0_ADDR, SRC_SIZE, OUT_SIZE, SCALE_CONFIG, OP_MODE.
- The MDP clock RCG CFG.

Kext space was freed by shortening five long log strings; 28 bytes are left.

**Run 81 (2026-12-17): tests A (bilinear) and B (unscaled) both failed the
same way.** iOS ran and the panel did not show it. The readbacks were the
same in both:
- INTR_STATUS 0x08000100: vsync and ping-pong done, **no underrun**.
- LAYER0 1: VIG0 alone at STAGE_BASE. The 0x49 flush latched, since only
  the per-flip VIG0 bit was pending afterwards.
- Sizes and addresses as written. Scale 0x55503 in A, 0 in B.
- MDP clock CFG 0x104: GPLL0 / 2.5 = 320 MHz.
- **VIG OP_MODE 0x40000: CSC source format = YUV**, left set; only CSC_1_EN
  was cleared, as mainline's csc_disable does.
So VIG0 is scanned out, on time, from the right buffers, and the scaler
is not the cause. What VIG0 does to the pixels is the suspect. lk2nd's
mdp5.c confirms the SMP client ids (VIG0 1, RGB0 7). LK never programs a
VIG pipe on this panel, so 0x40000 is VIG0's own state.

Run 82 (kernel crc 06c27481): mdp_vig_switch clears OP_MODE bits 17-19
(CSC off, source and destination both RGB). The same three images.

**Run 82 (2026-12-17): OP_MODE now reads 0, and the panel still shows no
iOS.** The crop image works. The cause, found in mainline's mdp5_ctl.c: a
change to a CTL's LAYER (blend) registers only applies when the flush
includes **CTL_FLUSH_CTL (bit 17)**. mdp5_ctl_blend sets
pending_ctl_trigger, and mdp5_ctl_commit adds the bit. Without it LAYER0
kept LK's RGB0 at the base stage, still pointing at the console buffer.
The LAYER0 readback showed the pending value, and RGB0 kept scanning
without underruns. Run 83 (kernel crc f8f2dc95) adds bit 17 to the
switch's flush.

**Run 83 (2026-12-17): the 16:9 display works.** With CTL_FLUSH_CTL in the
switch's flush, VIG0 shows iOS's 640x1136 frame scaled onto the panel.
Nothing is cropped, and touch is correct. out/surnia-sd.img (kernel crc
f8f2dc95) is the default; surnia-sd-crop.img stays as the fallback.
Follow-up: the iPhone 4S root filesystem has no -568h assets at all
(`find / -name '*-568h*'` finds 0). In iOS 6 an app runs full height only
if it ships a Default-568h@2x launch image, so the built-in apps are
likely letterboxed to 320x480 points.

## Battery status (2026-12-17)

surnia's stock DT (0231000.dtb, Styx 0x46/0x8300) puts the battery on
BLSP1 QUP4, i2c@78b8000, GPIO 14/15 function 2. On that bus are a Maxim
MAX17050 fuel gauge at 0x36 (10 mOhm sense resistor, Motorola's battery
profile) and a Fairchild FAN54046 charger at 0x6b. An SMB1360 node is also
present but disabled. The iPhone's own path, AppleD1881PMU (a Dialog PMU on
I2C), has nothing to drive here.

SpringBoard matches IOPMPowerSource itself and reads CurrentCapacity,
MaxCapacity, IsCharging, ExternalConnected and FullyCharged. It shuts down
on AtCriticalLevel, so the driver never sets that key. kext/msmfb/bat.c
(commit 2881bd8, kernel crc 3650ba52) makes a stock IOPMPowerSource, the
kernel's own class used as it is, attached under MSMTouch, and feeds it
every 5 s from the gauge (RepSOC, VCELL, Current) and the charger
(CONTROL0, MONITOR0). Read only. The log line is
"msmbat: N% mV mA chg rc CONTROL0 OREG MONITOR0" whenever the
percentage, the cable or the charge state changes.

Open: Android's fan5404x driver programs the charge voltage and current
and turns off the charger's 32 s watchdog. Nothing does that under iOS
yet, and the logged CONTROL0/OREG will show whether the phone really
charges.

**Battery run 1 (2026-12-17, kernel f8ea706c): works.** The status bar shows
the level and the charging state follows the cable. The first image
panicked at once: iomap had no windows for QUP4, GCC 0x05000 or TLMM
14/15 (fixed in ecb6be0). The gauge and the charger both answer reads that
have a STOP between the register write and the read. Log (CONTROL0 OREG
MONITOR0):
- plugged:   80% 4151 mV +213 mA, 50 8e c6: STAT 1 charging; OREG code 35
  = 4.20 V (set by the bootloader; Android's own target is 4.35 V); VBUS
  valid.
- unplugged: 81% 4078 mV -262 mA, 42 8e 8c: STAT 0, FAULT 2 (sleep, VBUS
  < VBAT).
- later, still unplugged: **OREG 0a**, code 2 = 3.54 V, the chip's reset
  default. Nothing resets the T32 watchdog, so the FAN54046 went back to
  its defaults. Plugged in again after that, it would only charge to
  3.54 V, i.e. not charge a battery that is at about 4.1 V.
Charge current while plugged in was about 213 mA net, with the screen on.

**Battery run 2 (2026-12-17, kernel 933ad54d, commit 18247ab): charging
holds.** Saved at start: CONTROL1 80 (input limit 800 mA, charging
enabled), OREG 8e (4.20 V), IBAT 21, VBUS_CONTROL 31. Through charge,
unplug and replug, OREG stayed 8e, there was no "charger reset" line, and
the replug charged again (+211 mA, 81 -> 82%). In run 1 OREG had dropped to
0a in the same sequence. Still to check: a longer unplugged spell, and a
boot without the cable.

Next-hardware note: surnia's accelerometer is not a plain I2C part. The
stock DT has an STM32L0 sensor hub ("stm,stml0xx") on SPI (spi@78b7000)
running Motorola firmware, with an mpu6050 pin group as well. Motion
sensing means speaking that hub's protocol, so it is no small step.

**SD power cycle (2026-12-17, e124ca5): works.** After a warm reset the
log shows RPM acks for ldoa11/12 off, then on, and the card comes up on the
first try (SM32G, 4-bit, 25 MHz). No reseating needed. It also worked on
the smp2 boot, which followed another warm reset.

**SMP run (smp2, 0994c20): still "cpus 2, active 1", and no msmsmp lines
were saved.** The saved kernel log is the tail of a ring buffer that has
wrapped (its first line starts mid-sentence). MSMSoftAES registered, but
"CPU platform functions published" is missing, and cpu0's IOPlatformDevice
stays busy at 10 s and 60 s. So AppleARMCPU never got its function
parents, and iOS never asked for core 1. smp_publish returns silently
unless the mailbox has the magic, ENTRY and TTB. Now it logs "no hand-off:
magic entry ttb", and bat.c repeats smp_report about 60 s in, so the
findings survive the wrap.

**SMP WORKS (run S5, 2026-12-19, be46736): "cpus 2, active 2".** The
cause of every earlier failure was that the cores were never started: this
TZ has no PSCI (PSCI_VERSION -1) and refuses the single-cluster SCM
boot-address call in all its forms (legacy atomic -1, SMCCC fast -5,
legacy buffered -1; runs S2-S4). It accepts the multi-cluster form,
SET_ADDR_MC (SMC32 standard call 0x02000111, six arguments {entry, ~0, ~0,
~0, ~0, flags COLDBOOT}, the last three in a buffer whose address is r5),
which mainline tries first. Then the existing stage-1/2 design worked
unchanged on its first real test: cores 1-3 reached the pen in ~140 us,
core 1 was released to the reset page af100000 and reached
cpu_machine_init (MPIDR 80000001), and iOS ran on both cores for the
whole ~2.5 min log without a panic. Cores 2 and 3 stay parked in the pen
(the N94 kernel is 2-core).

## Reading a crash without a photo (2026-12-23)

`out/postmortem.img` (shim with `payload/config-pm`: no kernel start, back to
fastboot after 25 s) copies its whole post-mortem into Android's ramoops: PMIC
on/off reasons, the panic log from /pram, and the last 16 timer ticks of each
core (kext/msmaudio/watch.c writes them through to RAM). Then boot
`out/android-debug.img` and read console-ramoops from "[shim: post-mortem]" on.
Always in this order: Android overwrites the memory all of this comes from.
Checked with a storage-free image (msmsd=0) that reset itself at 95 s.

Open: Geometry Dash, an online level, 332 s after boot, full iOS: both cores
stopped within 2 s, no panic text in the kernel log, no WATCH report; 63 MB
free, GPU idle at the last heartbeat. The record in /pram was lost.
The picture froze and the sound looped (the 0.34 s ring: its DMA ran on alone),
so the phone was not reset and both cores had locked up.

## The clock and a minute and more of waiting (2026-12-23)

The recorder's heartbeats showed 60 s without anything happening before the
network came up, and 30 s more before the root. AppleARMPE's clock calls wait 30 s for
a service published as "IORTC" and the kernel makes several. `kext/msmio/rtc.c`
publishes the PM8916's clock (0x6048, seconds, read only). Checked without
storage: networking came up 0.2 s after the recorder instead of 60 s.

Boot-arg `msmrtc=` is the date at which the chip's count was 0: under Android,
the Mac's `date +%s` minus /sys/class/rtc/rtc0/since_epoch. It changes only
when the battery has been out or empty.

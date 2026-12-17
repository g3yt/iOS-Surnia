# Milestone 1: the boot shim on the phone

The shim is a small bare-metal ARMv7 program that LK starts in place of a
Linux kernel. It does not change anything on the phone's storage. It runs
from RAM until you reboot.

## Safety rules

- **Boot only with `fastboot boot`. Never `fastboot flash`** an image from
  this project at this stage.
- The bootloader must be unlocked (Motorola's unlock procedure). A locked
  bootloader refuses `fastboot boot`.
- Getting out:
  - **Hold Vol+ for 1.5 s:** reboot to fastboot.
  - **Hold Vol− for 1.5 s:** reboot to recovery.
  - **Deadline:** after 10 minutes the shim reboots to fastboot by itself
    (`deadline=` in `payload/config`; `0` turns it off).
  - **If everything is frozen:** hold Power + Vol− for about 10 seconds to
    force a reset. Because the shim arms the fastboot cookie in IMEM as soon
    as it starts, the phone usually comes back in fastboot. After a forced
    hard reset that is not guaranteed; then hold Vol− while powering on.

## 1. Get your phone's stock boot image

`pack` reuses the stock boot image's load addresses and **device trees**.
LK picks one of those device trees by board ID and hands it to the shim, so
the image must come from this phone's own Android build.

Either:

- From TWRP (booted with `fastboot boot twrp.img` or installed):
  ```
  adb shell dd if=/dev/block/bootdevice/by-name/boot of=/tmp/boot.img
  adb pull /tmp/boot.img stock-boot.img
  ```
- Or take `boot.img` from the official firmware package for your exact build.

Check it:

```
python3 tools/surnia_bootimg.py info stock-boot.img
```

It should show `QCDT vN: … device trees` (or appended DTBs) and the stock
kernel and ramdisk addresses (base `0x80000000`). If the stock kernel address
is not `0x80008000`, build with `make SHIM_BASE=<that address>`.

## 2. Build and boot

```
make test                                # host tests (should report 0 failures)
make check                               # static checks on the ARM binary
make bootimg STOCK=stock-boot.img
fastboot boot out/surnia-shim-boot.img
```

## 3. What you should see and feel

1. **One short buzz** right after LK hands over. This means the shim is
   running and can talk to the PMIC. It works even if the display does not.
2. The screen changes to the layout below. It reuses the framebuffer LK's
   splash was being scanned out from.

```
+-----------------------------------------+
| W | R | G | B | C | M | Y | K |   colour bars, each labelled
| black ------------------> white ramp    |
| #1 up 12s reboot in 588s  + - P         |   status line: updates 4x/s
| surnia shim m1-...  boot #1             |
| LK r0 0 r1 ... dtb 81e00000             |   console
| ...                                     |
+------ orange 2-px frame round the panel +
```

What each part checks:

- **Bars:** the R bar must be red and the B bar blue. If they are swapped,
  the byte order was read wrong. Photograph the screen and include the
  `stride … cpp … unpack …` line.
- **Ramp:** must be a smooth left-to-right gradient. A slanted or repeating
  ramp means the stride is wrong.
- **Frame:** all four orange edges must be visible. A missing edge means the
  visible area differs from what the pipe registers say.
- **Status line:** `+`, `-`, `P` light up green while Vol+, Vol−, Power are
  held. A `!` in place of `P` means the PMIC could not be read. `up` counting
  proves the timer works.

## 4. The previous-boot log (the no-UART loop)

1. Hold **Vol+** for 1.5 s. You should feel one short buzz, then the phone
   reboots to fastboot.
2. Run `fastboot boot out/surnia-shim-boot.img` again.
3. The console now shows `prev boot #1 …B end: reboot` and the last lines of
   the first boot's log.
4. **Tap Power** to page through the whole previous log full-screen. Vol+
   shows older pages, Vol− newer ones, and Power returns to the live console.

This proves the warm reset keeps DRAM. Every later milestone depends on it to
get crash logs out without a UART.

## 5. Vibration codes

| Pattern | Meaning |
|---|---|
| 1 short (150 ms) at start | shim running, PMIC reachable |
| 3 long (400 ms) | no usable display: MDSS clocks off or no pipe scanning out |
| 5 short | CPU exception; details on screen and in the plog |
| 1 very short | rebooting on purpose |

No buzz at all and no screen change means one of three things: LK did not
start the image, the shim faulted before the PMIC was reached, or SPMI writes
are refused. Report what fastboot printed.

## 6. What to send back

- A photo of the full screen after it settles. Two if the console scrolled:
  tap Power twice to redraw.
- After the Vol+ round trip, a photo of the previous-log screen.
- The output of `python3 tools/surnia_bootimg.py info stock-boot.img`.

These answer the questions M2 depends on:

- Is the panel in video or command mode?
- Which pipe, format and address did LK use?
- What memory map and carve-outs does LK pass?
- How much contiguous RAM is free for XNU?
- Does the plog survive a reset?

## Known unknowns (things only the phone can answer)

- Whether Motorola's LK keeps the splash scanning out after `fastboot boot`.
  The shim checks the MDSS clock gates before touching any MDP register
  (reading a gated block would hang the bus), so the worst case is three long
  buzzes, not a hang.
- Whether Motorola's LK honours the IMEM fastboot/recovery cookie. If not,
  the Vol+/Vol− reboots land in Android instead. That is harmless, but the
  plog check then needs Android to not overwrite `0xBFF00000` first (a fast
  `fastboot boot` usually wins).
- Whether `0xBFF00000` is free on this LK. The shim checks it against every
  reserved range in LK's device tree and prints `plog … overlaps …` if not;
  then rebuild with `make PLOG_BASE=<other address>`.

## Results on hardware (2026-12-13, XT1529 8 GB P3, BL 80.20)

Boot #2 recorded on video; boot #1 was replayed from the persistent log.
Everything M1 set out to prove works:

| Check | Seen on the phone |
|---|---|
| LK handoff | r0 0, r1 0, dtb 0x81E00000: LK honours the tags address the packer writes |
| CPU | MIDR 0x410FD030 (Cortex-A53 r0p0), MPIDR 0x80000000, **entered in SVC** (CPSR 0x800001D3), not HYP; SCTLR 0x00C00828 (MMU and caches off) |
| Timer | CNTFRQ 19200000 |
| Watchdog | already off at entry (WDT_EN 0) |
| Device tree | "Motorola Mobility MSM 8916 Styx", msm-id 206/0, board-id 0x46/0x8300, matching the host parse of the stock QCDT |
| RAM | **two touching banks**: 0x80000000+512M and 0xA0000000+512M (the shim now merges them; before the fix the largest free range stopped at 0xA0000000, 317M) |
| Reservations | 7 fixed + 3 Linux-placed pools, as dtinfo predicted from the stock image |
| Display | MDP 1.6.0; clocks on (AHB 0x20008001, AXI/MDP 0x4FF1); video mode, timing generator on; LK scans out pipe RGB0 at 0x83200000, 540×960, stride 1620, RGB888 stored B,G,R (unpack 0x00020001); calibration colours correct; readback matches |
| Vibrator | buzzes (SPMI writes accepted) |
| Persistent log | survives the reboot to fastboot: boot #2 shows "prev boot #1 1428B end: reboot" |
| Reboot path | boot #1 ended with "rebooting to fastboot" (IMEM cookie + PS_HOLD warm reset) |

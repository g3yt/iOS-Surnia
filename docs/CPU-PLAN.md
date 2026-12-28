# Processor: 1.2 GHz, idle power, lighter drivers

Asked for on 2026-12-27 (not wanted: cores 2 and 3 as helpers). Now: 2 cores, 998.4 MHz fixed, S2 at code 0x40.

## 1. 1209.6 MHz: read from stock Android on this phone, 2026-12-27 (nothing written)

- Speeds: 200, 400, 533.3, 800, 998.4, 1094.4, 1152, 1209.6 MHz. Speed bin 0, PVS version 0.
- Fused voltages for this chip (uV): 1050000 / 1112500 / **1275000** for the low / middle / top corner;
  ceilings 1050000 / 1150000 / 1350000, floor of the top corner 1162500. CPR is on and lowers from there:
  at 1209.6 MHz S2 was at 1250000 in this reading, code 0x47 (1237500) in an earlier one.
- S2 code = (uV - 350000) / 12500: 0x40 = 1150000, 0x48 = 1250000, 0x4a = 1275000.
- Android also moves two more things with the top corner: `mem_acc_corner` (3 at 1209.6 MHz) and the memory
  supply L3's corner (8916_l3_corner_ao). Both have to be read and set before the clock goes up.

- Same day, from the device tree and Motorola's kernel: L3's top corner is asked for at 998.4 MHz already, and our GPU
  driver votes it. The memory timing (0x01946000, bit 0 the L1s', bit 8 the L2's) is 0x101 under Android from 533 MHz
  up. The boot loader leaves 0x100, so iOS ran at 998.4 MHz without the L1s' bit until now. The fuse that would forbid
  it (row 0, bit 52) is not set. PLL: L 63 instead of 52, all else the same.

### Built and measured (`kext/msmio/cpufast.c`, boot-arg `cpumax=1209`, `payload/config-sd-fast`)

Up: S2 to 0x4a (1.275 V, fused, never more) in steps, memory timing, cores to GPLL0 (800 MHz), PLL to L 63, cores back.
Down is the reverse, voltage last. Up below 52 degrees, down at 60 (where Motorola's kernel begins to slow down).

Without iOS and card (`CPUBENCH=1`, gpu/test/cpubench.c: whole numbers, floating point and memory on both cores,
every answer compared):

| | a round | wrong answers | chip |
|---|---|---|---|
| 998.4 MHz | 385-395 ms | 0 | 44 degrees |
| 1209.6 MHz, 19 s | 317-327 ms | 0 | 48 degrees, level |
| changing every 250 ms, 23 s, over 80 changes | - | 0 | 47 degrees |

A change takes 2.7 ms. Sensors agree with Android's (44 and 43 degrees). Not yet run: iOS itself, and the heat with
the GPU working too. 998.4 MHz stays the fallback (payload/config-sd). The voltage is fixed; Android's tuning (CPR)
goes lower at the same speed, so ours uses somewhat more power.

## 2. Idle: after 1; the same code lowers clock and voltage. First measure what running at full clock costs.

## 3. Drivers: the rear camera's conversion (24 ms a picture) first, then the GL engine's many small draws.

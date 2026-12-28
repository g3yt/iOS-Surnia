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

Plan: without CPR use the fused 1275000 (0x4a) as a fixed value, never more. Order up: L3, mem_acc, S2, wait, clock;
down: the reverse. First without iOS and card (rig), arithmetic checked against known results on both cores, chip
temperature logged; then a separate iOS image. 998.4 MHz stays the fallback.

## 2. Idle: after 1; the same code lowers clock and voltage. First measure what running at full clock costs.

## 3. Drivers: the rear camera's conversion (24 ms a picture) first, then the GL engine's many small draws.

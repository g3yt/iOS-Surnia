# Wi-Fi and Bluetooth: plan (started 2026-12-22)

Nothing here has run on the phone yet. Facts are from the stock device tree
(board 0x46/0x8300), the stock firmware package and mainline Linux v6.6.

## The hardware

One processor inside the MSM8916 (WCNSS, "Pronto") runs signed Qualcomm
firmware and does both Wi-Fi and Bluetooth, through a separate radio chip
("IRIS"; Linux's MSM8916 supplies match a WCN3620, the exact chip is unread).

| What | Value |
|---|---|
| Memory | 0x8bd00000, 6 MB (peripheral_mem), right below our kernel at 0x8c300000 |
| Loader | TrustZone PAS id 6; needs the crypto clocks on during the calls (core clock 80 MHz) |
| Registers | 0x0a000000 + 0x280000; PMU 0x0a21b000 |
| Supplies | MX (L3), CX corner, L7 (1.8 V: PLL, pads, crystal), S3 (1.3 V RF), L9 (3.3 V PA), L5 (1.8 V digital); all through the RPM |
| Radio clock | RPM rf_clk (Linux: RF_CLK2) |
| Pins | GPIO 40-44, function 1, 6 mA, pull-up |
| SMD | edge 6, doorbell APCS IPC bit 17, interrupt SPI 142; SMSM bit 19 / SPI 144; SMP2P bit 18 / SPI 143 |
| Wi-Fi data (DXE) | 0x0a202000, interrupts SPI 145 (tx), 146 (rx) |
| Watchdog bite | SPI 149 |

Channels: WCNSS_CTRL (version, calibration file), WLAN_CTRL (Wi-Fi commands,
Linux wcn36xx), APPS_RIVA_BT_CMD and APPS_RIVA_BT_ACL (Bluetooth HCI).

## Steps

1. **Done, on the Mac only:** `kext/msmaudio/wcnsscore.c`: firmware load plan,
   IRIS reset sequence, WCNSS_CTRL messages; `tests/host/test_wcnsscore.c`. The
   real firmware (5.9 MB, relocatable) plans into its 6 MB.
2. Read the running state on stock Android: supplies, clocks, PMU, SMEM channel
   table, the calibration file (WCNSS_qcom_wlan_nv.bin) and addresses.
3. Start the firmware: shim puts wcnss.* in the boot payload; supplies and
   clocks on; PAS init_image (the whole .mdt), mem_setup, copy the segments,
   auth_and_reset. Success: WCNSS_CTRL appears in SMEM and answers a version
   request. Test images use msmsd=0.
4. Send the calibration file. rpmcore.c's SMD code already takes an edge and a
   doorbell; it only sends multiples of 4 bytes, which the last piece may not be.
5. Bluetooth: HCI over the two channels. The transport is small; how iOS 6's
   BluetoothServer, which expects Apple's UART chip, attaches is not studied.
6. Wi-Fi: scan, join (WPA2), data rings, then an iOS network interface. iOS's
   Wi-Fi settings talk to Apple's own Broadcom driver through Apple80211 calls
   that we would have to imitate. This is by far the biggest part.

The firmware goes in fw/wcnss/ (not in the repository), from NON-HLOS.bin in
the stock package: Android sparse image, ext4 inside, /image/wcnss.*.

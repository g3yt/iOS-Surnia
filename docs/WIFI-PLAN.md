# Wi-Fi and Bluetooth: plan (started 2026-12-22)

**State: en0 works (2026-12-22, run wif4, a test image): six joins in a row, 120 of
120 name server questions answered through the kernel's own sockets. The image for
iOS itself (`make WIFI=1`) is built and has not been run.** Facts are from the stock device tree
(board 0x46/0x8300), the stock firmware package and mainline Linux v6.6.

## The hardware

One processor inside the MSM8916 (WCNSS, "Pronto") runs signed Qualcomm
firmware and does both Wi-Fi and Bluetooth, through a separate radio chip
("IRIS"; Linux's MSM8916 supplies match a WCN3620, IRIS register 0x51120004 on Android).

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

## What runs (`make WCN=1`, WCNSS=fw/wcnss, a test image with msmsd=0)

1. Shim (`shim/src/wcnss.c`): crypto clocks, PAS init_image, mem_setup (whole
   pages, or TZ answers -2), segments and calibration file into the 6 MB.
2. Kext (`kext/msmaudio/wcnss.c`): pins, supplies, radio clock, IRIS reset,
   PAS auth_and_reset (0, result 0).
3. The channels are NOT in SMEM's global table but in the partition of hosts 0
   and 4 ("$PRT" at SMEM + 0x5a000 here), and count bytes, not words:
   `wcn_find`, `wcn_send`, `wcn_recv` (`wcnsscore.c`, host-tested).
4. WCNSS_CTRL: version 1.5 1.2 (as on Android); calibration file accepted
   without its first 4 bytes, status 1. The Bluetooth channels appear only then.
5. APPS_RIVA_BT_CMD: HCI Reset -> 0e 04 01 03 0c 00; Read Local Version ->
   Bluetooth 4.1, Qualcomm (0x1d).
6. WLAN_CTRL: START_REQ without settings -> status 0, "WCN v2.0 RadioPhy
   vRhea_GF_1.12 with 19.2MHz XO", "CNSS-PR-2-0-1-1-c1-00011-1".

7. Scan (`wlan.c`, `wlancore.c`, host-tested): calibration again on WLAN_CTRL, START
   with Linux's 45 settings, the two DXE receive rings (16 buffers of 4 KB each,
   polled, seen through an uncached view), ADD_STA_SELF with a made-up address,
   INIT_SCAN, 120 ms of listening a channel, FINISH_SCAN. All status 0, no frame
   dropped. Beacons arrive on the high ring (channel 3, queue 4). DXE is at
   0x0a202000, CCU at 0x0a204000.
8. Join (`wlan.c`; messages compared byte for byte with Linux's structures; `wpa.c`
   tested against RFC vectors and an access-point side in Python): CH_SWITCH, SET_LINK
   preassoc, JOIN, CONFIG_BSS; open authentication; association; SET_LINK postassoc,
   CONFIG_BSS + CONFIG_STA; the 4-way handshake; both again with CCMP, SET_STAKEY,
   SET_BSSKEY; DHCP discover, offer. Transmit: two descriptors a frame, header and
   frame, queue 0x17, control register written each time. The network comes from the
   payload file wcnss.net (WCNNET=, never in the repository): name and PMK, worked
   out on the Mac from fw/wifi.conf and wiped after reading.
   Limits: 2.4 GHz scan, b/g rates (54 Mbit/s at most), WPA2 with AES only, a made-up
   address, polled rings, no reconnecting, no power saving.
9. en0 (`wlanif.c`): ifnet_allocate/attach with the kernel's Ethernet helpers; this
   kernel's ether_ioctl answers EOPNOTSUPP to everything, so flags, multicast, MTU and
   SIOCGIFMEDIA are answered here. The thread polls every ms while there is traffic,
   every 5 ms otherwise; lost (deauth, or nothing heard for 10 s) means scan and join
   again. Data that comes unprotected is dropped.
   - A frame's dpu_sign is the one in CONFIG_BSS's answer, belonging to the same key
     slot as bss_dpu. CONFIG_STA's belongs to another slot; both are 0 on the first
     join, so only joining again showed it (message 2 never arrived, reason 2).
   - DELETE_STA takes CONFIG_STA's index. With the other one DELETE_BSS answers 7
     and each join leaks two key slots.
   - Link idle after DELETE_BSS. Run wif2 had it before, and the firmware stopped
     answering (the wrong station was deleted then too, so the cause is not certain).
10. For iOS: `tools/wifinet.py` (fw/wcnss.net from fw/wifi.conf), then
   `make fw/n94/kernelcache.display WIFI=1` and `make bootimg ... WCNSS=fw/wcnss
   WCNNET=fw/wcnss.net CONFIG=payload/config-sd`. `tools/sd_update.sh` puts a DHCP
   service for en0 in iOS's settings (`tools/netprefs.py`; SURNIA_WIFI=off removes it).
   **First run under iOS: panic "mtx" in ifnet_allocate**, at 103 s. The kernel's
   networking is set up late in bsd_init, 59 s after the kexts start in every run
   (measured, run wprobe: the lock is all zeros until then). Wi-Fi started at a fixed
   97 s, and that clock runs from the bootloader's start, fastboot included; the
   test images were 5 s after the lock was made, this boot 2 s before. Now Wi-Fi
   waits for the lock itself, plus 5 s. No test may count on the clock's value.
   Run wif6, the same configuration with the card on: en0 made, three joins, 60 of 60
   (a test image that resets when the root is mounted, watch.c).
   Not handled: restarting the processor when it stops answering.

## Next

- **The first run under iOS** (out/surnia-wifi.img): does configd ask for an address on
  en0, and do Safari and others take a link that is not IO80211Family's?
- **Bluetooth into iOS.** BTServer opens /dev/uart.bluetooth (or
  cu.bluetooth) and speaks HCI over a serial line (H4: a type byte, then the
  packet). A character device of that name in our kext can translate: type 1 to
  the CMD channel, 2 to ACL, events back as 4. To find out: what BlueTool wants
  first (it loads Broadcom firmware and drives /dev/btreset, btwake,
  btpoweroff), and the address (Android keeps it in /persist/bluetooth).
- **Settings' Wi-Fi page:** a driver for
  Apple's IO80211Family, which is in the kernelcache (IO80211Controller,
  IO80211Interface); its Broadcom driver shows what wifid expects. By far the
  biggest part.
- Not done: SMP2P/SMSM signalling (crash notices, sleep), power saving.

The firmware goes in fw/wcnss/ (not in the repository), from NON-HLOS.bin in
the stock package: Android sparse image, ext4 inside, /image/wcnss.*.

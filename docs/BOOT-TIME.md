# Boot time

Measured 2026-12-23. The ARM counter runs from the last reset, so the loader's
stamps ("smp times ms:" in the log) and the kernel's heartbeats share one clock.

| part | before | after | how |
|---|---|---|---|
| loader | 34.3 s | 2.0 s | below |
| launchctl's file system check | ~34 s | expected ~0 | journal (tools/sd_update.sh), not yet run |
| card reads | 8.8 MB/s in use | 19.8 MB/s in the test | 50 MHz high speed (CMD6) and ADMA2 |

**Loader** (stamps: start, payload checked, kernel expanded, screen, last kernel's
traces, cores and radio, countdown, kernel in place):

    before  5957 7669 12879 15634 15662 30618 36238 40234
    after   5970 6128  6520  7131  7141  7379  7380  7996

- payload_find hashed every entry it passed, the kernel too, at each of about 14
  lookups, uncached and bit by bit. Now it compares names first, and the hashing and
  expanding run with the cache on.
- Clearing iOS's 510 MB runs with the cache on. The radio's firmware is staged
  uncached (its memory is not in the loader's map), a word at a time.
- quiet=1: one line on the screen instead of the log (uncached pixels). The log appears
  if the loader stops. quiet=0 brings the old screen back. No countdown; a key held
  while the loader starts still stops it.

**File system check.** launchctl runs `fsck -q` on the read-only root; if that says dirty,
`fsck -fy`, which reads the 50 MB catalog twice. Every session ends in a power cut, so a
volume without a journal is always dirty. With one, fsck_hfs -q passes (tried on the Mac
with an image copied while mounted), and the kernel replays the journal at the mount.

**Card.** `SDTEST=1` never publishes the card: it reads 32 MB six times by DMA and by hand
(1.62 s / 2.47 s, equal sums) and writes 64 times in the gap before the partition, which
it puts back (no error, no wrong word). `msmsd_hs=0` keeps 25 MHz.

**Console.** video_display=1 and no -v: the kernel draws no log (about 10 ms a line).

## 2026-12-23: first full run

About 30 s from `fastboot boot` to iOS (the user's count), was ~2 minutes at worst. The loader now shows iBoot's own Apple
logo (tools/bootlogo.py from the restore image; fw/n94/bootlogo, never committed) instead of a line of text;
without that file it says "starting iOS" as before.

## 2026-12-23: 30 s of waiting inside iOS

The syslog of a full start: launchd at 2 s after the kernel, SpringBoard's process at about
10 s, its first message at 33 s. In between lockdownd and backboardd stood still, in three
waits of exactly 10 s (at 33, 43 and 53 s of that minute), each ending in "MGCopyAnswer(...)
returned NULL" for the device's ID or the Wi-Fi address.

libMobileGestalt (3873929a) looks for `local-mac-address` in a service named "sdio" or
"wlan"; iBoot fills that in on an iPhone. When it is missing it waits 5 s for an
IONetworkController below such a device, then 5 s more. kext/msmio/vib.c now publishes a
"wlan" service with the radio's address first thing (`wlan_id`; off: boot-arg `msmwlan=0`).
Expected: up to 20 s less until the Home Screen. Not yet run in iOS. Side effect: the device
now has an ID (UDID), which the App Store, push and others ask for.

Also gone: the register dump of run C34 (45 lines, 30 s after the start). A volume key held
at the start makes the loader wait for the user: the 12.8 s "countdown" in one log.

First run in iOS (2026-12-23): SpringBoard's first message 14 s after the kernel's start, 33 s before.
lockdownd no longer waits.

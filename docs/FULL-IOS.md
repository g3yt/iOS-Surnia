# The full iOS 6.1.3 system on the card (2026-12-22)

The first roots ran from RAM, so tools/rootfs_trim.sh cut the system down to
what the Lock Screen needs. `sudo tools/sd_update.sh` now puts the rest back
(tools/fullios.py, 254 paths, 8835 files, 647 MB), from fw/rootfs/rootfs.udif.dmg,
onto the card as it is: settings and the port's own changes stay.

- Back: Apple's apps, wallpapers, ringtones, all fonts (emoji too), keyboards,
  dictionaries, voices, map signs, Game Center artwork.
- Left out: Siri (its servers no longer answer iOS 6; `SURNIA_SIRI=on` adds
  the files), baseband and boot firmware, /Developer, and the jobs the port
  took away on purpose (keybagd, locationd, VirtualAudio).
- The apps are registered in installd's list (tools/addapp.py), and
  SpringBoard's icon layout starts from Apple's again.
- `SURNIA_FULL=off` skips it, `SURNIA_FULL=remove` takes it off again.
- Maps is let into the GPU engine (surnia-gl-allow): it draws with OpenGL ES.

Tried on the Mac on a copy of the card's system: all files checked for size
and mode, a second run adds nothing, an interrupted copy is redone, removal
and putting back work.

## First run on the phone (2026-12-22, 14:28)

The apps are there. Two crashes, both ours, both fixed the same day:

- **Settings' wallpaper page took down backboardd** (so the whole interface,
  twice). The photo library's thumbnails are 'L555' surfaces, 2 bytes a pixel;
  the GL engine took every BGRA surface for 4 and read past the end. Now
  widened to BGRA8888 (gpu/gli/pixconv.h); a layout not known is left blank and
  logged ("LAYOUT NOT KNOWN").
- **Calendar crashed at start** (twice). The sandbox lets apps open
  IOMobileFramebufferUserClient; ours was called MSMFramebufferUserClient, was
  refused, and UIKit released a surface it never got. Our display and GPU
  clients now report Apple's name (gpu.c, sandbox_names).

## Wallpaper preview and own apps (2026-12-22, not yet tried on the phone)

- Settings' preview of the current wallpaper was empty: on a tall screen it
  takes its frame pictures, and its size, from "_2only_-568h" files the 4S system
  lacks. tools/tallapps.py makes them.
- The wallpaper itself shows after a restart (seen by the user).
- `python3 -I tools/addipa.py FILE.ipa` unpacks an app to out/apps;
  tools/sd_update.sh installs everything there.

## Weather (2026-12-22, not yet tried on the phone)

"Sandbox: hook..execve() killing pid N: application requires container but none set":
Weather and WebViewService may only run with a folder of their own, which Apple's
restore makes. `tools/addapp.py ROOT --containers` makes it and enters it in the
installed-apps list (Container, Path, EnvironmentVariables); installd hands it to the
sandbox. jb/surnia_apps.c puts the entries back when Cydia rebuilds that list.

## Cydia (2026-12-22: opens and loads its sources)

`python3 tools/cydia.py fetch` gets saurik's own 28 packages (Cydia 1.1.29, apt, dpkg;
pinned by SHA-256) from https://apt.saurik.com/; tools/sd_update.sh installs them once
(`SURNIA_CYDIA=off` skips it). See the head of tools/cydia.py for what differs from a
phone's own install. Taking it off: `sudo python3 -I tools/cydia.py remove ROOT
out/cydia-added.txt`.

Tweaks need Substrate, which changes code in running programs. jb/surnia_codeprobe.c
tried each way at boot (2026-12-22; private/var/surnia-codeprobe.txt). Changing a system
library's code works (vm_remap and mprotect), and so does new code made runnable; memory
writable and runnable at once is killed; control of process 1 is refused. So Substrate can
hook, but its usual start through launchd cannot work: it has to be loaded into
SpringBoard by its launchd job (DYLD_INSERT_LIBRARIES). Not installed yet.

## Cydia's stash (2026-12-22): why Safari and Mail hung

At its first start Cydia moved /Applications, /usr/share, /usr/include,
/Library/Ringtones and /Library/Wallpaper to /var/db/stash and left links. Sandboxed
apps may not read there: Safari and Mail were refused /usr/share/icu/icudt49l.dat and
their own app folders, never got going, and iOS ended them ("failed to launch in time",
"failed to resume in time"). `tools/cydia.py unstash ROOT` puts the folders back and
makes /.cydia_no_stash, which Cydia looks for; sd_update.sh runs it before anything else.

In the same run core 0 stopped for good at 1927 s, as Safari was started a second time.
Cause unknown. The core watch now also writes the kernel calls such a core was in
("WATCH: core N stack").

tools/android/hfsget.py now reads the whole card (tools/android/rdat.c): Android's dd stops
at 2 GB, and files past that came out empty.

The stash fix worked: on 2026-12-23 Safari and Weather ran.

## Pictures for the tall screen (2026-12-23, works)

A 4S root has no "-568h" pictures, and iOS then draws nothing: Notification Center and
the folder/app switcher were see-through (BulletinListLinen, FolderSwitcherBG), Weather's
cards black (day-glass, night-glass). tools/tallapps.py makes them from the 4S's own.
Weather's tall layout has the days 236 pixels lower, so its card is redrawn, not stretched.

## Twice the memory (2026-12-23)

iOS had 270 MB of the phone's 1 GB. An iPhone 4S has 512. iOS's own stack report of the
run in which Cydia "locked up" the phone lists 1140 free pages (4.5 MB) and 24 012 page-ins
in its first 140 s: programs thrown out of memory and read again from the card. The lockup came as
Cydia opened. The kernel, both cores and Wi-Fi went on, touches still drew at 561 s, but from
about 520 s nothing else did, and surniamon and syslogd stopped writing to the card.
That fits running out of memory; it is not proven.

- **Why 270:** the kernel needs one unbroken range starting at 0x80000000 + its size or above. Only
  0xaeff1000-0xaf080000 (tzlog, wdog_cpuctx, memreserve) was in the way of 0xa0000000.
- **Now:** patches/hooks/holeskip.s makes the kernel step over those 143 pages as it takes
  its free pages, and the shim gives it 0xa0000000-0xbfe00000 (xnu_plan_hole). The
  graphics pool stays at 0x90000000-0xa0000000. A kernel without the hook gets the old layout.
- **Test:** `make LAT=3` with msmsd=0. 355 MB taken at once, 90 880 pages between
  0xa050b000 and 0xb827d000, none in the hole, each read back with its own mark, 0 bad. 123 631
  pages (483 MB) free before programs start. In full iOS (2026-12-23) Cydia opened without a
  lockup, and about 40 MB were still free at the end.
- Each heartbeat in ramoops now has a second line: free pages, and the card's
  requests, amounts and time ("[free ... sd ...]"). A stall shows whose it is.

## Safari and Mail end at once after Cydia's update (2026-12-23)

The update brought Substrate 0.9.6301, which has dyld load
/Library/Frameworks/CydiaSubstrate.framework/Libraries/SubstrateBootstrap.dylib into every program. The
sandbox refuses that file to Safari, Mail, apsd and a few more ("deny file-read-data"), and dyld ends them
(signal 5). Jailbreaks patch the sandbox's evaluator; patches/hooks/sbread.s does so for the three read
operations on /Library/ only. Checked on the real kernel code in an emulator (16 cases) and the kernel
booted on the phone without the card; Safari itself not yet run.

## Installed apps and deleting them (2026-12-27)

Minecraft PE 0.14.3, installed through Veteris, ended at its start, and afterwards the Home Screen stood still when it was to be deleted.

- **Start:** "Failed to create ES context", then a NULL pointer. The GL engine served only the programs named in
  `/private/var/surnia-gl-allow`, and an installed app's sandbox cannot even read that file. The engine now serves every program
  under `/private/var/mobile/Applications` (off: `SURNIA_APP_GPU=off`). Its log: the app's own `Library/Caches/surnia-gl.txt`.
- **Deleting:** no crash and no kernel fault; all programs were there, both cores idle. SpringBoard (0x25698) asks the iCloud documents
  service about the app before "Delete app?" and waits with DISPATCH_TIME_FOREVER on its main thread. No answer came.

Second run (2026-12-28, 30 minutes, no panic, no `msmlvl`): both games got their GL contexts.

- **Minecraft** loaded for 8 s and showed frames at 1136x640; when it left the screen it called
  `beginBackgroundTaskWithName:expirationHandler:` (iOS 7) and ended. `jb/surnia_compat.c` (SurniaCompat.dylib, loaded by Substrate, acts in
  installed apps only) adds it. It is the only unguarded thing Minecraft uses that iOS 6 lacks. What its 13 s on the screen looked like is not known.
- **Terraria** stood in `-[NSFileManager ubiquityIdentityToken]` (Librarian, the same service) until iOS ended it after 20 s.
- So the service answers nobody. Why is not known (librariand itself, or ubd, which it asks). `cache_patch.py ... icloud`: Librarian answers
  every question itself, as without an iCloud account. Lost: documents in iCloud. Back: `SURNIA_ICLOUD=on`.
- iFile (from Cydia) ended three times in its own code (`imageToTexture:` sent to a freed object): not looked into.
- Weather's and Safari's tweaks (WeatherX, WK26) are refused their files in /private/var by the sandbox.

The changes after the second run were not tried on the phone when this was written.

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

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

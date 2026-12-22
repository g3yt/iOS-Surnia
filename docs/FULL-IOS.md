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
and putting back work. Not yet run on the phone.

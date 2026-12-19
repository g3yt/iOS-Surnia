# Mesa for the Adreno 306 under iOS 6 (GPU plan step 1)

Mesa 25.0.7 (https://archive.mesa3d.org/mesa-25.0.7.tar.xz, sha256
592272df3cf01e85e7db300c449df5061092574d099da275d19e97ef0510f8a6) is unpacked in
out/mesa and never committed. The patches here apply on top of it, in order.

- 0001-freedreno-add-a306.patch: Mesa lists the 305, 307, 320, 330, 305B and
  306A (0x03000620), but not the plain 306. Our GPU reads RBBM_HW_VERSION 00060000,
  which is chip id 0x03000600, the one Linux's a3xx_catalog.c lists with a300_pm4/pfp.
  No other a3xx or ir3 code checks chip ids.

The build: armv7-apple-ios6.0, with the Mac's clang, zig's Darwin libc/libc++
headers, Meson and stub dylibs. The approach comes from m0xnu's ios9-cc wrapper (design
only: m0xnu is GPLv3). The Python generators (mako, PyYAML) run in out/gpu-venv.

# Mesa for the Adreno 306 under iOS 6 (GPU plan step 1)

Mesa 25.0.7 (https://archive.mesa3d.org/mesa-25.0.7.tar.xz, sha256
592272df3cf01e85e7db300c449df5061092574d099da275d19e97ef0510f8a6) is unpacked in
out/mesa and never committed. The patches here apply on top of it, in order.

    bash gpu/mesa/build.sh          # about 1 minute on this Mac; libraries in out/mesa/build

## Patches

- 0001-freedreno-add-a306.patch: Mesa lists the 305, 307, 320, 330, 305B and
  306A (0x03000620), but not the plain 306. Our GPU reads RBBM_HW_VERSION 00060000,
  which is chip id 0x03000600, the one Linux's a3xx_catalog.c lists with a300_pm4/pfp.
  No other a3xx or ir3 code checks chip ids.
- 0002-freedreno-drm-without-kms.patch: Mesa builds freedreno's kernel interface
  (src/freedreno/drm, the msm backend) and gallium's renderonly helper only where
  the OS has KMS/DRM. On iOS they talk to our kernel user client through the
  libdrm stand-in, so they are built with freedreno; libvdrm only with virtio.
- 0003-ir3-no-build-id-on-darwin.patch: the ir3 disk cache keys on the ELF
  build-id; there is none in Mach-O and no shader disk cache on iOS 6.
- 0004-freedreno-no-linux-only-calls.patch: sysinfo() for the RAM size becomes
  Mesa's portable os_get_total_physical_memory(); gettid off Linux is getpid.
- 0006-freedreno-small-fixed-pool.patch: GPU memory is a 64 MB pool. Fewer submits
  are held back for merging (16 commands, not 128), and a refused buffer is looked
  for again in Mesa's own cache, or the cache is given back (speed test crash).
- 0007-a3xx-half-precision-trial.patch: 16-bit mediump maths in fragment shaders,
  which Mesa has for a5xx and later only. Only with SURNIA_FP16 set, which SurniaGL does unless /private/var/surnia-gl-nofp16 exists.

## Toolchain (gpu/toolchain)

- ios6-cc / ios6-c++: the Mac's clang for armv7 (Thumb-2, NEON), zig's Darwin
  libc headers (out/zig/current, the official prebuilt zig), Apple's libc++
  headers from the Mac's SDK (iOS 6's libc++ is the same std::__1 lineage), and
  Apple's ld with -platform_version ios 6.0.
  It compiles as iOS 9 only because Apple's clang refuses __thread below that;
  -femulated-tls turns thread-locals into __emutls_get_address calls, so iOS 6's
  dyld needs no TLS support. Linking is against iOS 6 only.
- stubs/*.tbd: the exports of iOS 6.1.3's own libraries (libSystem, libc++,
  libc++abi, libobjc, libz, IOKit, IOSurface, CoreFoundation), generated from
  the 10B329 shared cache by tools/mktbd.py. A symbol iOS 6 lacks fails the link
  on the Mac, not on the phone.
- atomic/atomic.c: libatomic. armv7 64-bit atomics are libcalls (uint64_t is
  4-byte aligned in Apple's ABI); served by a hashed spinlock table.
- compat/compat.c: libios6compat, what iOS 6's libSystem lacks: clock_gettime,
  __emutls_get_address, open_memstream and fmemopen (on funopen), and the iOS 7
  libm entry points clang emits for an iOS 9 target (__sincos_stret,
  __sincosf_stret, __exp10, __exp10f).
- drm/include/xf86drm.h: the libdrm API freedreno uses. The implementation is
  GPU plan step 3.

Every symbol the Mesa libraries need from outside themselves is defined by
iOS 6 or by the libraries above, except the 20 drm* calls of the libdrm
stand-in. The approach comes from m0xnu's ios9-cc wrapper (design only: m0xnu is
GPLv3). Needs ninja and bison 3 (Homebrew); meson, mako and PyYAML run in
out/gpu-venv.

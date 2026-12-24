# GPU plan: Adreno 306 under iOS 6 (2026-12-17)

Earlier notes called GPU acceleration infeasible because iOS 6's userspace GL
driver is SGX-specific. That was wrong. The SGX driver is a replaceable
plug-in, and two references have already replaced the equivalent piece:

- **m0xnu** (32-bit iOS 9.3.5 kernelcache, Exynos 4412): SpringBoard,
  Safari and 3D apps run on a Mali-400 through Mesa Lima, shipped as a GL
  driver bundle (`gpu/ios-gl`, `tools/xnushim/gpu.c`, `mkxnu.py --gpu`).
- **ios-xnu-combo** (iOS 12, OnePlus 2 / MSM8994): CoreAnimation composites
  on an Adreno 430 through Mesa freedreno/ir3. Its kernel stages are measured
  on hardware (`docs/GPU-PLAN.md` there: RPM GPU clock vote, GDSC, CP
  microcode, TZ-owned SMMU, fences, hang recovery).

surnia combines the two. It follows m0xnu's iOS integration (32-bit, a GL
driver bundle, Apple's accelerator class kept alive) and ios-xnu-combo's
Qualcomm Adreno bring-up. Mesa freedreno's a3xx backend drives the GPU.

## How iOS 6 finds its GL driver (read from 10B329)

Read with `tools/dsc.py` from the shared cache and from the kernelcache:

- **Userspace:** OpenGLES.framework → GLEngine.bundle → libGFXShared, which
  reads **`IOGLESBundleName`** from the kernel accelerator service and loads
  `/System/Library/Extensions/<name>.bundle`. Today that is
  IMGSGX543GLDriver, which lives in the shared cache and exports **45
  `gld*` entry points**: gldCreateDevice, gldPopulateContextDispatch,
  gldPresentFramebufferData, and so on. m0xnu's iOS 9 bundle exports 129, so
  its code does not drop in. The design carries over, but the iOS 6 ABI must
  be read from GLEngine and libGFXShared.
- **IOAccelerator.framework** wraps the kernel user clients
  (IOAccelDevice, IOAccelShared, IOAccelContext, IOAccelResource).
  libGPUSupportMercury and the driver bundle link it.
- **Kernel:** com.apple.iokit.IOAcceleratorFamily (generic IOAccel
  objects, the IOGLStream command buffer) plus com.apple.driver.IMGSGX543
  (IMGSGXShared/GLContext/Resource and the SGX channels). The personality
  carries `IOGLESBundleName = IMGSGX543GLDriver`.

m0xnu's method, transposed:
- Rename the personality's bundle string to one of the same length.
- Enable the sgx DT node.
- Override the SGX service's start/stop/newUserClient vtable slots.
- Route the user client's externalMethod and clientMemoryForType to its own
  GPU code.

The GL bundle then installs Mesa's GLES entry points into the context
dispatch (m0xnu: gles_mesa.c, gl_tramp.S, gl_disp_entries.h). Presenting
goes to an IOSurface, which msmfb already scans out.

## Stages (each ends with a test on the phone)

| Stage | Work | Pass |
|---|---|---|
| **G0** kernel power-up | GPU core-clock vote over RPM (the SMD path exists: rpm.c), oxili GDSC and GCC branches, read RBBM chip id. Learn the GPU SMMU state: on 8994 it was TZ-owned and needed SCM calls first. Load a300 PM4/PFP microcode, fetched at build time and never committed, like fw/. Run the ringbuffer with CP_NOP plus a fence, with hang detection on retired fences, not RPTR. | chip id 0x03000600 read back, fence retires, in the kernel log |
| **G1** kernel service | IMGSGX543's service started with our start(). IOGLESBundleName renamed. User client: alloc/free GPU buffers (physically contiguous first), submit IB, wait fence, map to user. | test binary on the card submits a fill blit |
| **G2** Mesa for iOS 6 | Cross-build Mesa freedreno (a3xx) + ir3 for armv7 iOS 6 (m0xnu's toolchain cross file, ios-xnu-combo's Mesa scripts). libdrm stand-in over our user client. | test binary draws a triangle into an IOSurface; the phone shows it |
| **G3** iOS 6 GL bundle | Derive the 45-entry gld ABI and the GL dispatch layout from GLEngine 10B329. Bundle forwards to Mesa. | a GLES test app renders through EAGL |
| **G4** CoreAnimation | backboardd's CA uses GL instead of its software path. | Home Screen composited on the GPU; backboardd CPU drops |

## Open questions to settle at G0, before any GL work

- **Kext space.** The surnia kext fills AppleH4PDisplayPipe's 0xe000 slot,
  with about 3 KB free. The GPU kernel code needs its own slot, as m0xnu
  used AppleVXE380's __text. One option is IMGSGX543's own text, since we
  replace its methods anyway. Another is an unused kext's text (AppleUSBMike,
  AppleSamsungSWI, AppleNANDFirmware are N94-only). Sizes must be read
  correctly first: a quick __PRELINK_INFO parse gave suspect values.
- **SMMU on MSM8916.** Find out whether TZ leaves the GPU context bank in
  bypass, or needs the SCM secure-config call that ios-xnu-combo used. Find
  out whether the SMMU global space is secure: reading it reset the 8994.
  ios-xnu-combo also found that a real draw can write outside its buffers
  when the SMMU is in bypass. Expect to need real translation before
  CoreAnimation runs on the GPU (their G4c-G4e).
- **Memory.** iOS 6's 512 MiB budget versus our 827 MiB window. GPU buffers
  come out of kernel memory or a carve-out at the top of the window.
- **Mesa on iOS 6.** Missing libc/pthread symbols compared with iOS 9, and
  whether a current Mesa still builds a306 support (check
  freedreno_devices.py).
- **One CPU core.** Shader compilation (ir3) runs in the app on the CPU.
  ios-xnu-combo measured about 0.7 s per CA pipeline. Expect a slow first
  boot, and cache the compiled shaders.

## Leads to evaluate at G0

- https://github.com/UniXNU/NativeMetal (suggested by the user 2026-12-19; README read the
  same day). **Not applicable.** It is a Metal driver for the Adreno 740/750 on macOS/iOS 27,
  arm64e (AIR -> NIR -> IR3, a7xx PM4, Rust + C++ + ObjC), with no OpenGL ES, iOS 6, armv7 or
  a3xx. It shares only the compiler family (ir3) with our Mesa plan. No tested results are
  stated, and its licence was not shown on the page.

## G0 results (2026-12-19, kext/msmaudio/gpu.c)

- **G0a:** OXILI_GDSC on (GDSCR a0282000) and the five branches running,
  with gfx3d_clk_src on XO (19.2 MHz). RBBM_HW_VERSION reads 00060000;
  unimplemented registers read deafbead.
- **G0b:** the CP runs. PM4/PFP microcode from linux-firmware (a300_*.fw,
  fetched by `make gpufw` into fw/gpu, embedded via out/audio/gpufw.h, never
  committed). A 4 KB ring at its physical address: CP_ME_INIT fetched in
  10 us, and a type-0 write of CP_SCRATCH_REG2 = 600df00d landed.
- **The GPU SMMU is in bypass.** TZ leaves both context banks (GFX3D_USER
  0x01f09000, GFX3D_PRIV 0x01f0a000) with SCTLR 30000000, M = 0, so the GPU
  uses physical addresses. No SCM call was needed. Real translation is still
  worth having before untrusted GL work, because in bypass the GPU can reach
  all of RAM.
- RBBM_AHB_ERROR_STATUS read 9c after the run. This is probably from the ID
  dump reading unimplemented dwords 3-7; watch it.
- **G0c OK:** the GPU writes memory. CP_MEM_WRITE (c0ffee01) and the a3xx
  fence, CP_EVENT_WRITE CACHE_FLUSH_TS (c0ffee02), both landed at physical
  addresses in the ring's page. No SMMU faults. **G0 is done.**

## What the references do (read 2026-12-19, before G1)

| | m0xnu (iOS 9, Mali-400) | ios-xnu-combo (iOS 12, Adreno 430) | iOSOniPodNano (iOS 2-10, MBX Lite) |
|---|---|---|---|
| Kernel | stock kernelcache; IMGSGX's service kept, its start/user client replaced (tools/xnushim/gpu.c) | XNU built from source; own OP2GPU driver with an msm_drm-like user-client ABI | XNU built from source; own AppleMBXDevice (Shared + Context user clients) |
| Userland layer replaced | the gld driver bundle (IOGLESBundleName), 129 gld* stubs; GL itself is hooked by writing trampolines into EAGLContextPrivate's GLIFunctionDispatch (+0x14) and swizzling EAGLContext present/IOSurface methods | the Metal plug-in (OP2Metal), on a C library (op2mtl) built from Mesa fd4 + an AIR front end | **the GL engine bundle** (OpenGLES.framework/MBXGLEngine.bundle): its own gli* entry points and GLIFunctionDispatch, slot numbers checked against **iOS 6.1.6** |
| GL implementation | Mesa st_mesa + lima (full Mesa GL ES) | Mesa gallium fd4 + ir3 | Apple's own MBX engine, with a GLES2 -> GLES1.1 translation |
| Memory / display | fixed work area at a physical address; zero-copy IOSurface <-> scanout tricks | BOs mapped write-combined; IOSurface import (kOP2Surface); CA renders into IOSurfaces, which the FB path swaps | IOSurface lookup in the kernel; zero-copy DSI scanout |
| Licence | **GPLv3** (borrow the design, not the code) | APSL (XNU); userland/op2gpu MIT (from hakios) | **MIT** |
| Result | SpringBoard, Safari, 3D apps on the GPU | home screen composited; apps partly | GPU acceleration on iOS 4-6 |

What this means for surnia (replaces the G1-G4 approach above):

- **The layer to replace on iOS 6 is the GL engine (gli*), not the gld driver.**
  - m0xnu replaced gld, then still had to bypass Apple's GLEngine by patching its private dispatch, through iOS 9 struct offsets.
  - iOSOniPodNano shows the engine level on iOS 6 itself. It gives the gli* exports (gliInitializeLibrary, gliGetVersion, gliChoosePixelFormat, gliCreateContext[WithShared], gliDestroyContext, gliAttachDrawable[WithOptions], gliSet/GetInteger, gliGet/SetAttribute, gliCopyAttributes, gliGetMemoryAnnotationList, gliBindViewES, gliPresentViewES) and the GLIFunctionDispatch slot numbers.
  - A surnia engine bundle can fill that dispatch from Mesa's GL ES state tracker over freedreno a3xx. All of GL is then Mesa's, and IOSurface attach and present are ours.
  - Still to check: which engine bundle iOS 6 on N94 loads (GLEngine.bundle) and its exact gli ABI in 10B329.
- **Kernel ABI: msm_drm-like, as ios-xnu-combo/hakios.** GEM new/info/close, submit, wait-fence and get-param. Mesa's freedreno drm backend then runs over a thin libdrm stand-in (like m0xnu's drm_mali.c).
  - ios-xnu-combo's userland/op2gpu (MIT) already speaks type-3 PM4, the same packet type as our a3xx, and has host tests against a fake GPU.
- **Kernel side:** our own IOService and user client in a kext (G0's code grows into it).
  - Whether Apple's IMGSGX543 service must stay alive is still open. m0xnu kept it so that userland which probes for the accelerator still finds it. That gets checked when G1 starts: who opens IOAcceleratorES or reads IOGLESBundleName once the engine is ours.
- **Display:** CA renders into IOSurfaces, which msmfb already scans out (ios-xnu-combo G5a: no drawables, no presentDrawable).
- **Shader compiles** cost about 0.7 s per pipeline on the 8994 (ir3). On a 1 GHz A53 that will be worse, so expect to cache compiled shaders.

## Step 1 done: Mesa builds for iOS 6 (2026-12-19, gpu/)

- Mesa 25.0.7 cross-builds for armv7 iOS 6 with `bash gpu/mesa/build.sh` (about 1 min).
  - Gallium freedreno (a2xx-a5xx), ir3, NIR, GLSL, and the GL ES 1/2 state tracker (libmesa).
  - Gallium aux, freedreno's msm kernel interface, and glapi; all static libraries.
  - Four small patches (gpu/mesa/patches), documented in gpu/mesa/README.md.
- Toolchain (gpu/toolchain): the Mac's clang plus prebuilt zig headers, stubs generated from the phone's own 10B329 libraries, and small runtime libraries.
  - libatomic: 64-bit atomics.
  - libios6compat: clock_gettime, emulated TLS, open_memstream, fmemopen, and the iOS 7 libm entries clang emits.
- Two armv7 test programs (ir3_disasm, ir3_delay_test) link against iOS 6.
- **Every symbol Mesa needs is defined by iOS 6 or by our libraries, except the 20 drm\* calls.** Those are the libdrm stand-in, step 3.
- Not yet tested: running anything on the phone (that needs step 2's kernel user client).

## Step 2: kernel service + user client (2026-12-19, kext/msmaudio/gpusvc.c, gpuuc.c)

- **Run G2a:** the MSMGPU service starts at boot.
  - It took a 64 MB contiguous pool and kept the CP running.
  - The kernel self-test passed: an IB submitted through the real path wrote c0ffee42 and 5eedbeef, and the fence retired in 594 us.
  - From user space (gputest), these work: version (msm 1.7), the params (306, chip id 03000600, 128 KB GMEM), GEM_NEW, the write-combined mapping, zeroed buffers, an 8 MB buffer (30 ms), and closed handles being refused.
  - SUBMIT failed with kIOReturnBadArgument. 10B329's copyin takes a 32-bit user address (r0), not a 64-bit user_addr_t; fixed.
- **Run G2b: step 2 DONE.** gputest passed ALL OK.
  - A command stream written in user space was submitted, its fence was waited on, and both GPU writes were seen through the write-combined mapping (51 us).
  - 1000 submits took 150 ms (149 us each: the lock, IOMalloc, copyin and the ring flush); the GPU retired the last one 10 ms after the loop ended.
  - Speed is fine for Mesa, which submits about once per frame. It can be trimmed later with preallocated submit buffers.

## Step 3: libdrm stand-in, Mesa renders on the phone (2026-12-19, gpu/drm, gpu/test/gputri.c)

- gpu/drm/libdrm_surnia.c: the drm\* calls over MSMGPU's user client. Mesa patch 0005 maps buffers through it (IOConnectMapMemory) instead of mmap.
- **Run G3a:** "cannot get version". Mesa works on a dup() of the fd; connections are now found by the pipe's identity (st_dev/st_ino), not the fd number.
- **Run G3b:** segfault after the screen was created. Added a crash handler (backtrace into the log) and collection of ReportCrash reports.
- **Run G3c:** the crash was in glsl_array_type from tgsi_to_nir: GLSL's type cache is set up by the GL state tracker, which gputri does not use. gputri now calls glsl_type_singleton_init_or_ref (step 4's GL frontend does this itself).
- **Run G3d: step 3 DONE.** gputri ALL OK: Mesa's freedreno, unmodified apart from the patches, drew a red triangle on blue on the Adreno 306.
  - Screen in 1373 ms (first-time setup, mostly ir3/NIR init on the slow CPU); shaders compiled by ir3 on the phone in 13.7 ms.
  - Clear + draw + flush, fence signalled after 53.9 ms (GPU at 19.2 MHz XO).
  - Readback: corner ffff0000 (blue), center ff0000ff (red); 1352 red pixels (the triangle's area is about 1310), 0 of any other colour. The apex is at the bottom, as expected for gallium's top-left origin without GL's flip.
- Next: step 4, the GLEngine bundle (gli\* over Mesa's GL state tracker), and raising the GPU clock (CX vote).

## GPU at 400 MHz (2026-12-19, run G4a)

- gpu.c's clock_up: RPM votes MX (ldoa3) and CX (smpa1) to corner 6 (SUPER_TURBO) in the active set, then gfx3d CFG 0x303 (GPLL0 / 2). msmfb's rpm_vote serves the votes.
- **Run G4a: works.** The kernel reports 400 MHz. The self-test fence dropped from 575 us to 46 us. gputest and gputri both pass ALL OK, and the triangle is unchanged.
- **gputri speed test:** 60 frames of 640x1136 (clear + one triangle), flushed each frame, took 779 ms: 13.0 ms a frame, 77 fps. That figure includes Mesa's per-frame CPU cost on the 998 MHz A53.
- The first small draw still takes 53 ms. That is CPU time (Mesa builds shader variants at the first draw), not GPU time.
- Not done: a BIMC (DDR bus) vote. The stock kernel votes up to 4.26 GB/s for 400 MHz. Worth adding if GPU work turns out to be memory-bound.

## Step 4: the GL engine (2026-12-19, gpu/gli)

### iOS 6's engine ABI (read from 10B329's OpenGLES with tools/dsdis.py)

- **Loading:** `_eagl_init` dlopens `<OpenGLES.framework>/GLEngine.bundle/GLEngine`. Apple's GLEngine is in the shared cache, so dyld always uses that copy. `tools/cache_patch.py` changes the string, in OpenGLES only (cache file offset 0x25ce9a5), to `.../SurniaGL`, which dyld then loads from disk. The change is 7 bytes; `revert` restores the file byte for byte.
- **Engine calls:** `gliInitializeLibrary` (its result is ignored), then dlsym of 17 names into `_gli_plugin` in this order: ChoosePixelFormat, DestroyPixelFormat, QueryRendererInfo, DestroyRendererInfo, CreateContext, CreateContextWithShared, DestroyContext, AttachDrawable, AttachDrawableWithOptions, SetInteger, GetInteger, GetAttribute, SetAttribute, CopyAttributes, GetVersion, BindViewES, PresentViewES.
  - `gliGetVersion(&2, &3, &0x20000)` must return nonzero.
  - `gliChoosePixelFormat(&pf, attribs)` must return 0 with pf set.
- **Pixel format:** a list of renderer records. Each sharegroup copies every record that has byte 9 bit 0 set (0x34 bytes), then calls libGFXShared's `gfxCreateSharedState(&renderer_id, 1, compute)`. That function needs Apple's SGX driver plugin.
  - The engine rebinds OpenGLES's lazy pointers for `gfxCreateSharedState`, `gfxRetainSharedStateAndHash` and `gfxReleaseSharedStateAndHash` (at 0x3970f034/38/3c in 10B329) to its own sharegroup object, at `gliInitializeLibrary`.
- **Contexts:** `initWithAPI:` calls `gliCreateContextWithShared(&rec->ctx, sharegroup+0xc, shared state, &rec->dispatch, &rec->dispatch2, api)`, where api 4 = ES 1.1 and 8 = ES 2.0.
  - The record is calloc(0x1cf8): +0 EAGLContext, +4 sharegroup, +8 API, +0xc flags, +0x10 GLIContext, +0x14 the dispatch (914 slots), +0xe5c the second dispatch (GLCBackDispatch).
  - `+[EAGLContext setCurrentContext:]` only sets pthread slot 30 (TPIDRURO + 0x78) and never calls the engine.
- **Dispatch:** each exported `gl*` function does `ctx = TLS[0x78]; if (ctx) ctx->dispatch[n](ctx->gliContext, args...)`.
  - `gpu/gli/slots.txt` holds n for all 344 exports (`tools/glislots.py`). The table matches macOS's GLIFunctionDispatch for the desktop functions; the ES-only ones differ.
  - Mesa's API XML covers 328 of the 344. The other 16 are Apple extensions (fences, markers, multisample resolve), handled in `gpu/gli/apple_ext.c`.

### The engine (gpu/gli)

- `surniagl.c`: the gli* entry points; Mesa's state tracker over freedreno through the libdrm stand-in. Contexts are made current with no drawable, because iOS apps render into FBOs.
- `gli_dispatch.c` is generated by `tools/gligen.py`: one typed wrapper per slot that makes the context current if needed and calls Mesa's dispatch entry, looked up by name.
- Only processes with `SURNIA_GL=1` get a usable engine. Everything else still gets no EAGLContext, as before, so backboardd and SpringBoard keep their software paths.
- `make gli glestest` builds the engine and the test. `sd_update.sh` installs the engine and patches the cache. `sudo SURNIA_GL_ENGINE=off tools/sd_update.sh` reverts both.
- **Milestone A (test: glestest):** an EAGLContext, an FBO, GLSL ES shaders, a triangle and glReadPixels, all through public API.
- **Not yet:** drawables (`renderbufferStorage:fromDrawable:`, `presentRenderbuffer:`, gliBindViewES/gliPresentViewES), IOSurface textures, gliQueryRendererInfo.
- **Run G5a: milestone A passed on the first run.** glestest ALL OK.
  - `[[EAGLContext alloc] initWithAPI:2]` returned a context through iOS 6's own OpenGLES. GL_RENDERER is FD306 (freedreno).
  - GLSL ES shaders compiled and linked (111 ms). The triangle read back pixel-exact: 1352 red, 0 other, apex up as GL draws it.
  - 60 frames at 640x1136 took 13.2 ms a frame (76 fps), the same as gallium alone (G4a). The engine's wrappers cost nothing measurable.
  - No crash reports, and the home screen came up as before with the cache patched.
  - Costs: context creation 2.75 s (loading 11 MB, the screen, Mesa init) and 368 ms for the first draw (shader variants). Both will want caching once apps use GL.
  - To fix:
    - GL_VERSION says "OpenGL ES 3.0 Mesa" for an ES 2.0 context. iOS apps expect "OpenGL ES 2.0"; cap it.
    - 4 slot functions resolve to no Mesa entry at run time; log their names.
- Next: milestone B, drawables (renderbufferStorage:fromDrawable:, presentRenderbuffer:) so a CAEAGLLayer shows GPU output.

### Milestone B: GL on the screen (runs G5b–G5h, 2026-12-19)

**GL Demo** (`gpu/test/gldemo.c`, /Applications/GLDemo.app) is a Home Screen app: a CAEAGLLayer view, an EAGLContext, a framebuffer whose colour renderbuffer comes from `renderbufferStorage:fromDrawable:`, and a CADisplayLink that draws a spinning triangle and calls `presentRenderbuffer:`. Tapping changes the background. **Run G5h: the triangle is on the screen and taps work. No GPU hang, no crash in the app.**

How the frames get there:
- `gliBindViewES(ctx, nativeWindow, retained, format)` attaches to QuartzCore's `_EAGLNativeWindowObject` (version 3, from `-[CAEAGLLayer nativeWindow]`). The calls are attach(win, 'BGRA', callbacks), begin_iosurface, swap(win, 1) and begin_properties. The view renderbuffer gets the IOSurface's size.
- `gliPresentViewES(ctx)` reads the renderbuffer back (glReadPixels, BGRA) into the begun IOSurface, then swaps. QuartzCore queues the frame on the layer's CAImageQueue and commits.
- **`begin_iosurface` hands out a buffer only while none is out** (`+0x4c`). The engine keeps the buffer it was given until swap takes it back. Asking for a new one every frame got NULL, and the screen stayed magenta.

What it took to get there:
- **Home Screen:** SpringBoard lists apps from LaunchServices (`installedApplications`), whose csstore is seeded from installd's cache once per system version. `tools/addapp.py` registers the app with installd and moves a stale csstore aside.
- **GPU hang on a process's first submit** (glestest at boot, then GL Demo every run). The CP read the whole IB, then the 3D pipe stayed busy. Fixed by cleaning every buffer of a submit from the CPU data cache before the kick (2–3 µs). User space's buffer mappings are evidently not uncached despite `kIOMapWriteCombineCache`. The kernel also resets the GPU on a hang (CP halt, RBBM soft reset, CP restart, fences retired), 6 s in, after the hang report is saved. Each submit also ends with a3xx's context-rollover set-constant.
- **Logs:** an app's stderr goes nowhere. The engine also writes to `/private/var/surnia-gl-<program>.txt`. Each line is fsync'd, because writes still cached at power-off were lost.

Speed, G5h (ms a frame):

| step | ms |
|---|---|
| waiting for QuartzCore to give a buffer back (begin_iosurface) | ~300 |
| GPU drawing + glReadPixels into the IOSurface | ~16 |
| swap | 0.1 |

The GL side could run at about 60 fps. **The ~3 fps is backboardd's software compositor** (CA::OGL::SWContext on the CPU), which takes ~300 ms to show each frame. That is step 5's job: CoreAnimation on the GPU.

backboardd crashed once in G5h. Its display thread loaded the engine through OpenGLES, which unloaded it again because backboardd is not on the allow list, and Mesa's C++ static destructors crashed. The engine now pins itself with RTLD_NODELETE.

## Step 5: CoreAnimation on the GPU (started 2026-12-19)

What backboardd does (QuartzCore 10B329):

- `CA::WindowServer::EAGLServer`'s constructor reads `CA_ENABLE_OGL` (default
  1) into `enable_ogl`. `EAGLServer::renderer()` then makes an EAGLContext
  (`_CAEAGLContextCreate`: Accelerated, Sharegroup, ClientRetainRelease) and,
  if the API is 1 or 2, a `CA::OGL::GLESContext` and a Renderer. Without a
  context it keeps the CPU renderer (`SWContext`), which is what surnia had
  until now: about 300 ms a frame for GL Demo (G5h).
- The OGL renderer calls GL through the context's dispatch slots, never
  through gl* imports.
- The screen and layer contents are IOSurfaces bound as textures:
  `GLESContext::make_buffer_current` does glBindTexture,
  glTexParameteri ×4, `_CAEAGLContextAttachImage`
  (`-[EAGLContext attachImage:toCoreSurface:invertedRender:]`),
  glGenFramebuffers, glBindFramebuffer, glFramebufferTexture2D.
- OpenGLES turns that into two `gliSetInteger` calls on the engine (plugin+0x28):
  `0x38e {surface id, target, internal format, w, h, format, type, plane, 0}`
  (nonzero means failure, "Failed to create IOSurface image (texture)") and
  `0x399 {target, invert}`.

The engine's side, `gpu/gli/iosurface.c`. These are copies for now, because the GPU
can't reach IOSurface memory yet:

- 0x38e uploads the surface into the bound texture, or for a renderbuffer
  makes storage of that size;
- glBindTexture uploads again when `IOSurfaceGetSeed` changed;
- a framebuffer whose colour attachment 0 is a surface texture or
  renderbuffer is read back into the surface on glFlush/glFinish.

The test is `gpu/test/iosurftest.c` (`make iosurftest`, org.surnia.iosurftest at
boot, log /private/var/surnia-iosurftest.txt):

- surface A is sampled into surface B, and B must equal A;
- after a CPU change to A, B must follow;
- then it times 20 frames at 640x1136.

Next:

1. iosurftest PASSED (run C1: 0 wrong pixels, 18.9 ms a 640x1136 frame of upload + draw + readback). backboardd now uses the engine (sd_update lists it in `/private/var/surnia-gl-allow`;
   `sudo SURNIA_CA_GPU=off tools/sd_update.sh` reverts it).
2. Make the copies zero-copy by importing IOSurface memory into the GPU
   (kernel).

### Run C3 (2026-12-19): backboardd on the engine, and the native path

The first run that drew backboardd on the GPU looked slow and flickery. Only
4 readbacks and 19 display swaps happened in about 50 s, and copying took 2%
of the time. Something else stalls backboardd between frames. The suspect is
shader compilation (Mesa is built with `-Dshader-cache=disabled`; another
port measured about 0.7 s per CoreAnimation pipeline). gpu/gli/timing.c now
logs slow calls (draws, compiles, links, uploads, flushes) and a 5 s summary,
and every engine log line carries seconds since start.

The native, zero-copy path. All IOSurfaces live in scattered pages: the
display surfaces are backboardd's own IOSurfaces, which msmfb copies into its
flip buffer on each swap. The GPU SMMU therefore has to translate. The stages:

- **N1, SMMU on** (kext/msmaudio/smmu.c): short-descriptor tables, identity
  for RAM from 0x80000000 (everything that works now keeps working), and a
  window below it for imports. It is proved at boot by the GPU itself: a
  write to a remapped page must land in the page it is remapped to.
  Otherwise it falls back to bypass.
- **N2, import:** a user-client call wires an IOSurface's pages
  (IOMemoryDescriptor::withAddressRange), maps them into the window and
  returns a GEM handle. The engine wraps it as a Mesa resource
  (`resource_from_handle`) and binds it with `glEGLImageTargetTexture2DOES`
  through the frontend's get_egl_image. With that, layer textures and the
  screen are read and drawn in place. a3xx needs a 128-byte row pitch; other
  surfaces keep the copy.
- **N3, sync and caches:** wait for the GPU before a surface goes to the
  display, and clean CPU-written surfaces before a submit that reads them.
- **N4:** CAEAGLLayer apps render straight into their layer's surface;
  later, MDP scan-out directly from the surface (MDP SMMU), with no msmfb
  copy.

### Runs N1b/C4 (2026-12-20): SMMU translating; why backboardd showed so few frames

- **N1b:** with its clocks voted on (N1a panicked reading the unclocked
  banks), the GPU SMMU translates: the GPU's write to a remapped page
  landed in the target page, there were no faults, and everything ran with
  translation on (state 1).
- **The stall was not shader compiles.** GL calls took 0-3% of backboardd's time,
  with about 50-85 draws every 5 s, yet only one glFlush and about 10 black
  swaps. CoreAnimation ends a GPU frame with OpenGLES's
  `swapNotification:forTransaction:onLayer:`, which reaches the engine as
  `gliSetInteger 0x2c1 {framebuffer id, swap token, layer}` (OpenGLES calls
  IOMobileFramebufferSwapSignal itself only when the engine does not take
  notifications). Apple's driver submits the frame there and signals the
  swap on GPU completion; the engine ignored it, so frames were never
  delivered. Now 0x2c1 is the end of a frame: drawn surfaces are delivered,
  then glFlush (msmfb flips at SwapEnd and needs no signal).

### Run C6 (2026-12-20): the copies were the limit; scan-out

Frames flowed steadily but at about 1 fps. surniamon showed backboardd's render
thread at 23.5 s of CPU in 52 s, inside msmfb's put_layer: each swap copied the
GPU's write-combined 640x1136 surface into a flip buffer through an uncached
mapping (about 450 ms). Reading it through a cleaned cached mapping (5d6b985)
changed nothing visible (XNU maps the surface's pages with their own cache
mode). Every CPU pass over GPU output is slow for the same reason.

**Scan-out:** the GPU renders backboardd's two display surfaces straight into
msmfb's flip buffers.

- When a display-sized 'BGRA' surface becomes a colour attachment, the engine
  asks the kernel (MSMGPU_SEL_GEM_SCANOUT) to pair it with a flip buffer.
- msmfb's fb_scanout_claim returns the buffer's address and pitch; msmaudio
  wraps that as an external buffer handle (gpu_bo_wrap, never freed to the
  pool).
- The engine imports it (resource_from_handle, linear) and binds it to every
  texture of that surface through the EGLImage path (the frontend's
  get_egl_image; glEGLImageTargetTexture2DOES).
- A frame's end (0x2c1) waits for the GPU (glFinish); msmfb's swap of a
  paired surface is only a flip.
- No readback, no copy. Claims end when the GPU client closes. msmfb's slot
  is full to 20 bytes.
- Off switch: `sudo SURNIA_SCANOUT=off tools/sd_update.sh`.

### Run C7 (2026-12-20): scan-out works, then a non-display surface took a buffer

For the first ~28 s, swaps of backboardd's screen were flips, at 8 us each
instead of a copy. Then CoreAnimation rendered into another full-screen
surface it never shows (67). It was paired with flip buffer 1 and pushed out
the screen's surface 1. Surface 1 went back to copies (93 ms average, up to
1 s) while its textures kept drawing into buffer 1, which caused the
corruption. Later CA's pending "error 500" was read as an EGLImage failure,
which switched scan-out off.

Fixes:
- Only surfaces seen at a frame's end (0x2c1, the bound draw framebuffer)
  are paired with a flip buffer.
- The engine picks the buffer to reuse (the one shown least recently).
- An evicted surface's textures get their own storage back.
- A newly paired buffer starts with the surface's pixels.
- Pending GL errors are drained before the EGLImage bind.

### 2026-12-22: app GL layers composited on the GPU (CA_DISABLE_DETACHED)

CoreAnimation gave the display an app's opaque GL layer as a second hardware
layer (IOMobileFramebuffer layer 0, the UI on layer 1), which msmfb mixed on
the CPU: ~70 ms a frame (22 mixed swaps of 100, 15.7 ms average). The MDP
cannot do it: the frame is scaled to the panel and only VIG0 has a scaler
(`qcom,mdss-has-non-scalar-rgb`). QuartzCore's own switch does: with
CA_DISABLE_DETACHED=1 in backboardd's environment, detach_contents (0x32db9ae0,
the test of bit 20 at 0x32db9b7a) never splits a layer off, and the GPU draws
one picture into the scan-out surface. tools/bblog.py sets it;
`SURNIA_LAYERS=on` for sd_update.sh undoes it. Still copied: the app's frame
into its IOSurface (glReadPixels), and from there into backboardd's texture
(upload). N2/N4 (import) remove those.

### 2026-12-22, second run: one picture works but costs an upload; import (N2, N4)

GL Demo 22.8 fps (2.9-4.4 before), no mixed frames, but backboardd spent 50%
of its time uploading the app's 640x960 frames (32 ms each), and the app
waited 33-37 ms for a buffer. The user saw: no coasting after a drag, tearing
in Settings, then a freeze after a Home press (GPU idle, 2321/2321 retired).

- **Coasting:** the demo drew on its main thread in the common run loop modes;
  back to the default mode (all 5 drags of this run stopped at the release, the
  previous run's coasted).
- **Import:** kext/msmaudio/import.c maps an IOSurface's pages into a 4 MB slot
  at 0x60000000 (MSMGPU_SEL_GEM_IMPORT). The app's present blits its
  renderbuffer into it, backboardd samples it in place. Read imports are only
  given for surfaces a GPU draws into. `SURNIA_IMPORT=off` goes back.
- **Tearing (a guess until counted):** Mesa can submit part of a frame before
  the engine's wait at the frame's end. The kernel now waits before any submit
  that writes a flip buffer, and logs "frames submitted in parts".
- **Freeze: cause unknown.** Ruled out: IOSurfaceLock across processes
  (IOSurface 10B329 0x808bccd4 only counts locks). Volume Down now makes
  surniamon take a round at once (thread stacks into surnia-mon.txt).

### 2026-12-22, third run: import works (49 fps); a stolen flip buffer

GL Demo 49.3 fps, lists coast. Tearing and errors everywhere, because at 22 s
the engine took an off-screen 640x1136 picture (surface 23) for the screen and
gave it flip buffer 0; the real screen surface went back to copies (~half of
all swaps). fb_scanout_claim now gives a buffer in use only to one of the last
two surfaces really swapped, and the engine prefers a flip-buffer surface when
it picks the frame's screen. Not yet run on the phone. Mesa submitting partial
frames was not the cause (3 cases seen, 0 ms), though that count could miss some.

Two panics in launchctl followed (PEHaltRestart's 30 s callout, pc 0x8026327f):
iOS asked for a restart before backboardd ran. Most likely its fsck of the card
failed after a self-restarting test reset the phone while iOS was writing.
sd_update.sh now repairs the card first. Do not use REBOOT=n images past the
root mount. To read a panic: boot the shim BEFORE Android (Android overwrites
/pram); it stops at the post-mortem, and a tap on Power shows the whole log.

### 2026-12-22, fourth run: the kernel stopped 13 s after auto-lock

About 200 frames, all scanned out; then the lock screen's auto-lock turned the
display off, and 13 s later the recorder itself stopped (no panic, no button
ever logged). Discharging on battery at the time. Probably system sleep, which
the port cannot wake from: surnia_hidd now holds a NoIdleSleepAssertion. Only
one recording has a display-off, so this is not proven. It is not the freeze
after a Home press (there the kernel and touch stayed alive).

fsck found nothing wrong with the card, so the cause of the two launchctl
panics is open again (macOS may have repaired it when it was inserted).

### 2026-12-22, fifth run: froze in Settings; the core watch

GL Demo and Settings ran, every frame scanned out. At ~377 s the recorder,
surniamon and syslog stopped within seconds of each other, while hidd logged
buttons and touches until 436 s. So part of the system was alive: a core that
stopped, or threads that were never woken, not a GPU fault as far as seen. The
"system sleep" explanation of the fourth run is in doubt: there too only the
recorder is known to have stopped.

- kext/msmaudio/watch.c + wd_call (patches/hooks/smp.s): each timer tick and IPI
  notes where its core was. A core silent for 1.5 s gets an IPI; no answer in
  another 1.5 s, or a recorder thread stuck for 3 s, is written to ramoops
  ("WATCH:" lines). Proven with a core locked up on purpose (STRESS, WEDGE=10).
- kext/msmaudio/stress.c: `make STRESS=50 [WEDGE=10]`, booted with msmsd=0 (no
  storage touched, safe to reset). iOS starts core 1 only at ~84 s. No freeze in
  50 s, with the idle cache clean (run 51) or without: 251/252 us late a sleep.
- Edits in patches/ did not reach images until `make xnu-patch`; now a rule.

### 2026-12-22, sixth run: the flip-buffer fix holds; a speed test on both systems

No freeze and no WATCH line. Practically every swap scanned out for the whole
run (97-100 of each 100), with GL Demo opened and closed: surface 1 and 20 kept
their buffers.

Speed test: gpu/test/bench.h, the same off-screen 640x1136 scenes in GL Demo
(tap the bar at the top) and on stock Android (`make android-bench`, then adb
push out/bench-android). Stock Android, vendor driver, clocks fixed to ours (GPU
400 MHz, 2 CPUs at 998 MHz; its GPU memory port measured 200 MHz, as ours):

| scene | fps | ms | picture sum |
|---|---|---|---|
| clear only | 1026 | 0.98 | 10920 |
| 8 full-screen blends | 120 | 8.36 | 13520 |
| 1 full-screen picture | 455 | 2.20 | 20624 |
| 6 blended pictures | 137 | 7.31 | 19310 |
| 400 small draws | 55 | 18.2 | 19907 |
| 20000 triangles | 408 | 2.45 | 21320 |
| heavy shader maths | 71 | 14.1 | - |
| 256x256 upload a frame | 548 | 1.83 | 12152 |

With Android's own clock control only the upload differs (296 fps). iOS: not
run yet.

First try on iOS: GL Demo crashed in the first scene (three times). Mesa asked
for a buffer and got none (fd_bo_map on NULL): the 64 MB pool was full, 16366
of 16384 pages, because nothing held back a program that draws faster than the
GPU. Now a submit waits while 32 before it are unfinished (MAX_AHEAD, gpuuc.c),
and a full pool waits once for the GPU and tries again (gpu_bo_new). Not yet
run on the phone.

Second try: the same crash, the pool full (16358 pages). Mesa itself held the
memory: it merges up to 128 commands' worth of submits (should_defer), each
frame with ~100 KB of command buffers, so a limit counted in submits was no
limit on memory; and a refused buffer was not looked for again among its own,
by then idle, cached ones. Mesa patch 0006: merge up to 16 commands; when the
kernel refuses, use the cache or empty it and ask again. MAX_AHEAD is 8 now.
Not yet run on the phone.

Third try: all eight scenes ran, no crash. But only the first scene (8 blends:
55.6 fps, Android 118) is comparable for sure. During the next ones our port
watchdog saw waits averaging 121 ms, which was only a long queue, and put
bimc_gpu back to 19.2 MHz until the restart; two slow but moving queues were
then taken for hangs and the GPU was reset. The watchdog is gone (200 MHz is
proven), and a hang is now "no fence retired for 2 s" (reset after 6 s), not
"this wait is long". Not yet run on the phone.

Fourth try, bimc_gpu at 200 MHz throughout: valid figures (fps, iOS / Android
under its own clock control, same day):

    8 full-screen blends      55.8 / 118.3
    1 full-screen picture    194.4 / 460.7
    6 blended pictures        68.4 / 136.0
    400 small draws           39.5 /  58.5
    20000 triangles          189.2 / 429.0
    heavy shader maths        38.0 /  71.0  (pictures differ)
    256x256 upload a frame   228.3 / 297.6
    clear only               329.7 / 835.5

The GPU core ran at 400 MHz (busy cycles). Lead, unproven: Mesa turns 16-bit
(mediump) shader maths off on a3xx (PIPE_SHADER_CAP_FP16, a5xx and a6xx only).

Also: the upload scene filled the pool (1 MB refused, later with 6800 pages
free but in pieces), and ~3 s later the GPU hung (submit 1779) and was never
reset, as waits give up after 1 s. Now: big buffers from the bottom of the pool
and small ones from the top; one submit ahead when the pool is over half full;
the hang check runs in the recorder's 2 s beat. That the refusals caused the
hang is likely, not proven. Not yet run on the phone.

Fifth run (dc9468e): no refusals, no hang, no reset; bimc_gpu 200 MHz; GL Demo
57 fps after the test. The same figures as the fourth, but the upload scene
282.7 fps (228.3 before).

Half precision trial (Mesa patch 0007): a3xx fragment shaders with 16-bit
mediump maths and half colour outputs, also for Mesa's own fill shader, only in
a process with SURNIA_FP16 set (GL Demo sets it). Checked with a Mac build of
ir3_compiler (out/mesa-host): the picture shader becomes sam (f16) and mul.f on
half registers. Not yet run on the phone.

## The freeze of the half precision run (2026-12-22): a flush of 0 bytes

Half precision first: 8 blends 102.9 fps (56.0 before, Android 118.3), 1
picture 266.8 (193.1), 6 blended pictures 92.4 (68.6), 400 draws 40.9 (37.8);
colours and shapes looked normal. The phone froze in the 20000 triangles.

The core watch had core 0 last seen in flush_dcache, called from ring_kick;
core 1 ran on. The stress test (`make GSTRESS=<s>`, gpustress.c, msmsd=0)
stopped at the same place 3.5 s after it began, with 3853 submits retired.

**Cause: our bug.** When the ring wraps and the write pointer lands on exactly
0, ring_kick flushed h.wptr * 4 = 0 bytes. Apple's flush_dcache works out
(length - 1) / 32 lines, so 0 means 4 GB; it runs into unmapped memory and
core 0 panics with interrupts off. The numbers agree exactly: the ring starts
at dword 18, a stress submit is 17 dwords, and 18 + 17 * 3854 = 65536 = 8 *
8192. With mixed submits it is chance, once in some thousands of submits: why
the freezes looked random. (Whether the older Settings freezes were this too is
not known.)

**Fix:** kern.h's flush_dcache does nothing for length 0, for every caller.

**Proven on the phone (run gsB, 12:21):** the same stress for 60 s with the fix:
68,685 submits, so eight times past a write pointer of 0, on both cores alike,
0 timeouts, 0 bad words, normal reset at the end.

After that, half precision is on for every program the engine serves (GL Demo,
backboardd, Maps); `sudo SURNIA_FP16=off tools/sd_update.sh` turns it off. Not
yet seen by anyone outside GL Demo.

An earlier version of this section blamed Cortex-A53 r0p0 cache errata. That
was wrong. tools/a53clean.py (all 54 plain cleans made clean-and-invalidate, as
Linux does on this core) and no idle sweep stay, as a precaution only;
`make PLAIN_CLEANS=1` keeps the old cleans.

The PMIC watchdog, armed and no longer petted, did not reset the phone; someone
had to. The stress test now has the surviving core reset it (watch.c).

## A 256 MB pool in RAM iOS does not have (2026-12-22)

The pool was 64 MB because it came out of iOS's own 270 MB. A game's textures
alone can want that much (Geometry Dash: about 60 MB of main sheets). It now sits at
0x90000000, in the 556 MB below iOS that nothing used (gpusvc.c, pool_unused:
256, 192, 128 or 96 MB, checked at start; else the old 64 MB from iOS).

- pmap_enter makes every page outside the kernel's own RAM device memory,
  whatever cache mode IOKit was asked for: the CPU wrote the pool at 156 MB/s
  and read it at 39. patches/hooks/poolmap.s maps 0x90000000-0x9fffffff
  write-combined: writes 2730-2780 MB/s. Reads stay at 38 (the old pool's
  kernel mapping read at 1600); to watch for with the game.
- Stress test (`make GSTRESS=30`, msmsd=0): 224 MB filled and checked again 35 s
  later, no bad word; 66 000 submits, no timeout.
- **Open:** the first of five runs with the hook hung with a black screen. No
  record survived (the Power hold was a full reset), so it is not known how
  far it got. The four runs after it, same image, passed.
- The stress test's times count from the driver's start; before, the time spent in
  fastboot counted too and could end the test at once.

## Geometry Dash, first run (2026-12-22): about 10 fps, picture the wrong way round

It opens and plays on the 256 MB pool, with a peak of 32806 pages (128 MB): it
would not have fitted in the old 64 MB. Draw calls took 2% of the time.

- **Speed:** every frame was copied twice: 60 ms in the game (glReadPixels) and
  about 40 ms in backboardd (upload). The layer's first surface has 4544 bytes a
  row, which the GPU cannot take (not a multiple of 128), and the engine then gave
  up on drawing into any surface, though the later ones have 4608. Now only
  the surface that was refused is copied. Not yet run.
- **GL_APPLE_row_bytes** (glPixelStorei 0x8A16) was refused with
  GL_INVALID_ENUM at the game's launch; now supported (gpu/gli/rowbytes.c). It
  may be the black lines seen only while the game loads. Not yet run.

Second run: 40-50 fps by the user's estimate, all later frames drawn in place.

- **Upside down** (the user's photo: a mirror image top to bottom, not a half turn):
  GL's first row is the bottom one and CoreAnimation takes a surface's first row
  as the top. The native window's swap flag 1, taken for "bottom first", only sets a
  mark on the surface (QuartzCore update_texture_flags). The engine now turns the
  picture over in the blit it already does. Not yet run.
- **12.7 ms of every game frame** went into cleaning the submit's buffers from the
  data cache (submit flush 5000: 55 buffers, 72716 KB in 12723 us). The pool in
  unused RAM is write-combined everywhere, so a barrier is enough; the old pool
  in iOS's RAM still cleans. Not yet run.

Third run (Fingerdash, 20-30 fps by the user's estimate; right way up not reported,
black lines gone, wallpaper preview works): drawing or copying into the layer 14.8 ->
1.4 ms a frame, but 38-52 fps over 300 frames. **Now the GPU is the limit**: 17.77 G
busy cycles in 57.6 s over about 1920 frames = 23 ms a frame at 400 MHz.

Changes, none run yet:

- **No second full-screen pass** (gpu/gli/direct.c): the layer's renderbuffer gets
  the next IOSurface as its storage, its framebuffers marked FlipY. Off with a file
  /private/var/surnia-gl-nodirect. Expected about 3.7 ms a frame (the speed test's "1
  full-screen picture", 267 fps).
- **Depth not written out** once 30 frames in a row cleared it before use; back on by
  itself if a frame turns out to need it. The game asks for a 16-bit depth buffer.
- **A line of figures every 300 frames** in the program's GL log: GPU ms, passes, tiles,
  draws, loads, depth traffic (Mesa patch 0008, kernel GET_PARAM 0x53550001).
- **Trial: tiled textures** (Mesa's FD_MESA_DEBUG=ttile, off by default on a3xx
  upstream), GL Demo only, every other start: the bar says A (plain) or B (tiled).
  New scene "60 turned sprites"; stock Android: 289 fps.

Fourth run (0d323ab): direct drawing works (one pass a frame, no loads, no depth
stores, 0.7 ms at the present). Fingerdash: 24.4 ms GPU a frame, 41 fps, 67 draws, 42
tiles; menus 11.8 ms, 57 fps. The GPU alone is the limit. Speed test, cycles a pixel
after the clear, iOS / Android: blends 0.52 / 0.51, picture 0.87 / 0.65, **turned
sprites 3.04 / 1.36, shader maths 12.95 / 7.21** (sprites 130 fps against 289).

- **Compiler bug found (Mesa patch 0009):** ir3_legalize.c's delay_update takes
  mergedregs and never uses it, so on a3xx, where half and full registers are
  separate, a write to hr0.x held up the next read of r0.x for 6 cycles. Only seen
  with half precision, which upstream does not do on a3xx. The game's main shader
  (texture x colour) was 30 instructions, 18 of them nops; now 14 (host ir3_compiler).
  Not yet run on the phone.
- **Tiled textures (patch 0010):** RGBA8 only, switched while running. GL Demo's one tap
  runs the test in plain rows and in tiles; with equal pictures and sprites 5% faster it
  writes 1 to /private/var/surnia-gl-tiled, which programs read at their start (not
  backboardd). sd_update.sh sets it back to 0. Not yet run on the phone.
- The count of starts for the first A/B trial was lost at the Power hold (never
  synced): both runs were A.
- Left: 42 tiles a frame because of the 16-bit depth buffer (about 24 without), and
  the game seems to test depth. Memory port at 200 MHz as on Android.

Fifth run (9296dc1): the compiler fix hardly shows: 21.0 ms GPU for 38 draws (21.5
for 37 before). Texture reads are the cost. Tiles, filled by the GPU's staging blit:
sprites 130 -> 196 fps, but all six scenes with texture or fine detail differ (picture
20580 / 19035, small draws 19907 / 15963); fills, triangles and clears agree. So the
GPU writes tiles in another order than it reads them, or so it looks: not proven.

Now the order is **measured** (gpu/gli/tiles.c): a tiled texture's memory is filled with
its word numbers and drawn one to one; the order must explain every pixel of 64x64,
128x64, 100x60 and 640x1136. The CPU then arranges textures that way (Mesa patch 0010;
4000 random boxes checked on the Mac), only those made with pixels in glTexImage2D and
without mipmaps, so nothing the GPU draws into is tiled. GL Demo's tap measures,
compares and writes the order to /private/var/surnia-gl-tiled. Not yet run.

Sixth run (9c89252): the order was measured but not accepted, so no B run. At 64x64 the
texture unit reads plain 4x4 tiles (x%4 + y%4*4, tiles side by side), **but with a row of
tiles 64 words long instead of 256**: pixels 0,4 and 16,0 both came from word 64. It takes
the pitch field as the length of a row of tiles, or a quarter of what Mesa means. So the
GPU's writing order is not to blame (the guess above), and the 196 fps were measured
while reading a quarter of the texture: the true gain may be smaller.

Now the pitch of tiled textures goes to the texture unit times 4 (patch 0010; also in
fd3_emit.c's restore). tiles.c tries x4, then 1, 2, 8, 16, and logs a line a size. Not
yet run.

Seventh run (cdfa420): pitch x4 is right: all 9 pictures equal, sprites 129 -> 193 fps,
tiles on. Fingerdash at 38 draws: 17.3 ms GPU (21.0 before), 34-37 draws 15-16.7, the
heaviest stretch 19.3 ms at 54 draws; user: better at the start, then bogs down.
Loading: textures 0.7 s in all.

Next: the depth buffer (42 tiles; about 24 without). The game's code clears depth to 1.0
and tests with GL_LEQUAL (0x10b76c), so with all sprites at one depth it decides nothing.
gpu/gli/nodepth.c leaves the test out for GeometryJump, after timing the GPU with and
without in turn, 30 frames each (960 frames from frame 120); the faster stays.
/private/var/surnia-gl-depth keeps it on. Not yet run. sd_update.sh now keeps tiles on
once the speed test passed (SURNIA_TILES=off resets).

Eighth run (a14c5e9): depth left out, 42 -> 24 tiles, picture unharmed (user: "everything
visually looks fine but laggy"). Measured in the game, 480 frames each: **13.30 ms with,
12.81 without**: only 4%; tiles were not the big cost. Fingerdash now 13.5-15.6 ms mostly
(55-58 fps), 17-19.2 ms in the heavy stretches (42-49 fps). A frame takes 17.6 ms even
where the GPU needs 13.7 on average, so single frames miss the display's beat: next time
log the slowest frames, not averages. Paused here; the user moved on to Wi-Fi.

## Black dashes in Safari (2026-12-22)

Dashes one row high and 16 pixels (64 bytes: one cache line) wide, in Safari's page
tiles. Those are write-combined memory; their pages were zeroed through the cache just
before. When a buffer of 512 KB or more changes that way, the kernel empties "the whole
cache" instead of the buffer's lines, and relies on a separate L2 driver (PL310 on the
4S) for the second level. The Cortex-A53's L2 is behind the same instructions, and
nobody emptied it: zeros left there were written over the picture later.
patches/10B329-n94.kpatch now leaves the limit at 0 (off), so every buffer is cleaned
by address, which reaches L2. tests/kcache/run.py runs the kernel's own code for it
(set-up, then the question) and finds the whole cache never chosen; without the patch
it is, from 512 KB. On the phone (`make LAT=2`, 2026-12-23: 2.9 MB write-combined buffers on
both cores) 11 million stale lines without the patch, none in 5277 buffers with it, at the
same speed. Safari "seems to work well" (user, 2026-12-23).

## Where the game's frames still go (2026-12-23, not yet run on the phone)

Newest Geometry Dash run: 17.3 ms a frame (the display's rate) with the GPU at 10-13 ms in
most places, but **18.0-18.6 ms with ~100 draws**: there the GPU is the limit, by about 2 ms.

**Compared with the vendor's driver, command by command.** tools/android/gpucap.h, built
into the speed test (`CAPTURE=<scene> tools/android/build-bench.sh`), writes out the
commands libgsl submits; tools/android/pm4.py lists them with Mesa's register names. Same tiles
(24 of 160x192), same shader for the sprites. Registers with other values than Mesa's:
0E43 0/1, 0F03 0/1, 0EE0 2/3, 0EA6 (UCHE_CACHE_WAYS_VFD) 7/not set.

**The first three do nothing.** `CAPTURE=-2` switches between the vendor's stream and one with
registers changed (REG=VALUE arguments) twenty times a scene in one process, with Android's
screen stopped (`stop`): within 0.3% in all scenes, noise 0.1%. Single runs of the whole test had
"shown" 11-19%: they differ that much by themselves. Do not compare single runs.
0EA6 = 0 breaks drawing; other values not measured properly yet.
Do not change 20EF (RB_COPY_DEST_INFO, 4x4 tiles to rows): the GPU got stuck and Android restarted.

**Lead: the way to the screen.** A frame of two draws costs 3.7 ms of GPU time on the screen,
at most 2.1 ms into the pool. The pool has 1 MB pages, a surface 4 KB pages, with a row
of 4608 bytes: every row of a tile is another page, six tile columns visit all of them six
times. Not proven. gpu/gli/bins.c measures 6, 4, 3 and 2 columns in GL Demo and Geometry Dash,
20 frames in turn, 160 frames each, and keeps the best ("bins:" lines; Mesa patch 0011).
import.c now also logs how many of a surface's pages follow each other in RAM: larger
pages would be the next step.

**Textures:** 2048x2048 took ~110 ms. The measured tile order is rows of four pixels, so the CPU
now moves four at a time (patch 0012; equal to the old code in 3000 random boxes, 1.8 times as
fast on the Mac).

## Clears for free, and a test rig that needs nobody (2026-12-23)

**The run before:** boots in ~30 s. Tile columns made no difference in the game (6, 4, 3, 2 across:
15.13, 15.09, 15.07, 15.60 ms), so 4 KB pages are not what costs; that lead is closed and bins.c is gone.
Heavy places 18-19 ms of GPU time, over the display's 17.3.

**The rig.** tools/gpurig.sh puts a program (gpu/test/rdbench.c, `gpu/test/build-gputri.sh rdbench`) into
Apple's restore RAM disk; booted with rd=md0 msmsd=0 in a REBOOT= image it runs without the card, writes
into the crash-safe log and the phone returns to fastboot: ~80 s a round, results repeat to 0.01 ms.
Test images only accept its log lines (GET_PARAM 0x53550010) when built with REBOOT=.

**What a 640x1136 pass costs** (GPU ms, shaders at half precision as in iOS):

| | clear drawn (Mesa) | cleared with the write-out |
|---|---|---|
| clear only | 2.12 | 1.17 |
| clear + full-screen picture | 3.98 | 3.07 |
| same, smooth filter | 4.60 | 3.68 |

The vendor's driver clears the next tile while it writes out the last (RB_COPY_CONTROL 0xf30: mode 3 =
1 write out + 2 clear, FASTCLEAR 0xf); Mesa patch 0013 does the same, the first tile and any tile larger than the
one before get a clear-only pass (mode 2). Checked: same pictures as drawn clears at 1136x640 with
narrower edge tiles, 0 and 3-7 columns, without depth, with depth cleared, with depth kept (18 cases).
Only for a colour-only clear before any draw; colour + depth together is still drawn.
A game frame has two passes (its own and backboardd's), so up to ~1.9 ms. Off:
/private/var/surnia-gl-nofastclear. A sideways picture costs the same as an upright one.

The depth trial at the start of each Geometry Dash session is gone too (always the same answer).

## Choppy at full speed: the frame signal was not the panel's (2026-12-23)

The run with patch 0013: used in every game frame (backboardd's pass is one untiled draw without a clear, so
one saving a frame, not two). Most of the session 17.3-17.6 ms a frame, "full speed", and it still felt the same.

**Cause.** msmfb's vsync notification came from a timer started anew at each tick, ~0.9 ms late each time.
gpu/test/vsbench.c on tools/gpurig.sh, phone idle, 600 signals:

| | signal every | panel every | refreshes without a signal |
|---|---|---|---|
| before | 17612 us | 16666 us | 34 |
| after | 16666.7 us | 16666.7 us | 0 (twice 600) |

So more than three times a second a picture stayed for two refreshes, in every animation of iOS, whatever the
GPU did. And a frame the GPU finished after a tick waited for the next tick to be flipped.

**Now** (kext/msmfb/fb.c, arm()): the timer aims at the panel's next frame, from INTF1's line and frame counters; the
notification carries the real start and length of the frame; an unfinished frame is looked at about every 2 ms.
The log says how long pictures stayed: "300 pictures shown for 0/1/2/3/more refreshes". Frame averages do not
show stutter: look at that line first. The flipping part has not run in iOS yet.

## The game drawn at the panel's size (2026-12-23)

The user on the frame signal fix: less stuttery, still laggy in heavy scenes. The log agrees: 300 of 300 pictures
shown for one refresh in quiet parts, up to 118 of 300 for two in heavy ones, GPU 19-24 ms a frame (all programs).

**Now** Geometry Dash (surniagl.c, small()) is drawn 960x540, not 1136x640; the panel has 540x960 pixels anyway.
- Mesa patch 0014: a framebuffer has the size the program believes (SurniaW/H); viewport, scissor, clears and the
  size query follow. gl_FragCoord, glReadPixels and glCopyTexImage do NOT: only for programs known not to use them.
- The picture lies in the first rows and columns of the IOSurface. The kernel's import slot remembers its size
  (import.c), backboardd's texture gets that size and is always filtered (SurniaSmooth).
- An older kernel answers with the surface's size: the engine then draws 1136x640 (tested).
  Off switch: /private/var/surnia-gl-full.

**gpu/test/glbench.c**: the whole engine without iOS or the card (`gpu/gli/build.sh glbench`, tools/gpurig.sh): a
game context draws through gliBindViewES into IOSurfaces, a second one samples them as CoreAnimation does.

| GPU ms a frame | 1136x640 | 960x540 |
|---|---|---|
| game, 1 full-screen layer | 3.40 | 2.52 |
| game, 6 | 8.99 | 6.59 |
| the screen's copy | 3.63 | 3.64 |

Pictures 0.15 of 255 apart on average, 0.20 % of the pixels by more than 24. Not yet seen in iOS.

**Next: no copy to the screen.** 3.6 ms a frame. Needs: the game's picture upright in memory of its own (one
piece, GPU pool), which means positions turned in the vertex shader (NIR) and x/y swapped in viewport and scissor;
backboardd leaving out a frame that is one full-screen layer, and drawing it after all when something lies over it
later (CoreAnimation redraws only what changed); its texture coordinates turned in that case; msmfb flipping to that
memory at 540x960 without scaling; and the game kept off the picture on screen.
That also gives the third buffer: the game's own surfaces come round in threes.

## 2026-12-23: a full-screen game goes to the display without a copy

A game's picture is drawn upright (540 x 960, `SurniaTurn`, Mesa patch 0015) into memory in one
piece (`upright()` in kext/msmaudio/import.c). When all backboardd draws in a frame is that picture over
the whole screen, the engine leaves the draw out (`only_picture`, gpu/gli/iosurface.c) and the display
pipe reads the game's memory itself (kext/msmio/show.c, scan-out sync op 2). The flip buffer is then
"owed" the picture: it is painted before anything else is drawn there (`settle`). The game waits
until a picture is off the screen before drawing into it again (op 3).

Measured with glbench on the way to the panel (`show()`, both processes' work in one):

| | GPU a frame | a frame every |
|---|---|---|
| copied by backboardd | 5.46 ms | 16.67 ms |
| shown by the display | 1.81 ms | 16.67 ms |

A popup over the game: 0.00 of 255 from the full copy around it (control 8.78).
Off: /private/var/surnia-gl-copy (always copy), /private/var/surnia-gl-noturn (not turned either).
In a log: "surface N over the screen: the display shows it itself" or "copied (reason)", reasons in
`only_picture` and `gli_direct_whole`; "N frames shown by the display itself, M painted after all".
msmaudio is full with WIFI=1 (49 bytes): new code goes to msmio.

## 2026-12-23: the rest of the gap to Android is reading textures

Number 3 of the speed-ups. What the vendor's driver does differently was gone through again on the
rig (gpu/test/glbench.c, `sprites`), pictures equal, repeatable to 0.01 ms:

- UCHE_CACHE_WAYS_VFD (0EA6) = 7, 4, 2, 10, 13 or not set: no difference.
- The vendor's sampler has no level limit (second word 0; Mesa: 0.125) and its textures say row
  alignment 5 (Mesa: 3): no difference. Shader state registers are the same field by field.
- With tiles a turned sprite costs ~1.5 cycles a pixel (vendor 1.36).

So the registers are done with. What the time depends on is the texture's scale, that is, memory:
100 turned sprites of 71x71, blended, clear included, ms of GPU time:

| texels a pixel | plain rows | tiles | DXT5 |
|---|---|---|---|
| 0.5 | 2.11 | 1.88 | 1.76 |
| 0.85 (the game, drawn at the panel's size) | 3.66 | 2.62 | 1.78 |
| 1.0 | 4.64 | 3.16 | 1.79 |
| 1.75 | 11.20 | 7.42 | 2.13 |

(1.75 ms are the clear and the blending.) DXT5 has 8 bits a pixel instead of 32, and the A306 reads it.

**gpu/gli/squeeze.c** compresses a game's textures as it loads them (bc3.c, two threads): only for
GeometryJump, which never changes a texture after loading and uses no mipmaps. 2048x2048 took
425 ms on the phone; the game's -hd sheets and fonts together about 3 s by the Mac's figures.
Quality on its own sheets 31-47 dB; one under 28 dB stays as it is ("squeeze:" lines). Pictures in the test
differ by 0.5 of 255 on average. Off: `sudo SURNIA_GL_SWITCHES=plaintex tools/sd_update.sh`.
Not yet run in the game.

First run in the game (2026-12-23, user: "much better, but not perfect"): the display showed every
game frame itself (300 of 300 refreshes), GPU 7.7-11 ms a frame where it was 11.5-15, 12.8 at 79 draws.
But only four small textures were compressed: the big sheets come in another format than RGBA8 (probably
4444, which Mesa makes plain 32 bit rows of; not seen directly). squeeze.c now takes 4444, 5551, 565, RGB8 and
BGRA8 as well ("squeeze: WxH (format/type)" says which). On the rig a 4444 sheet: 173 ms to compress,
turned sprites 3.66 -> 1.79 ms.

Second run (2026-12-23, user: "same as last time"): all big sheets were compressed (4444 confirmed, 1.9 s more
loading time) and the GPU took 4-7.7 ms a frame, 9.9 at most, but up to 13 % of the frames still came late. The
game waits 5-9 ms of an average frame for a buffer, so neither the GPU nor the CPU is short on average: single
frames are. The engine now says for each 300 frames how many were late and why ("late: ..."): waiting for a
buffer, computing, or blocked. Decide the next step from that.

## 2026-12-23: how close to Android, all scenes again

`SCENES=1 bash gpu/gli/build.sh glbench` puts bench.h's scenes into the test without iOS (gpu/test/bench_gli.h).
Android: out/bench-android, GPU 400 MHz, 2 CPUs at 998 MHz, better of two runs. Ours: two runs, equal within 0.4 fps.
"Before": GL Demo under iOS on 2026-12-22, so not quite the same conditions.

| scene | Android fps | ours fps | of Android | before |
|---|---|---|---|---|
| 8 full-screen blends | 117.9 | 113.1 | 96 % | 47 % |
| 1 full-screen picture | 458.6 | 356.6 | 78 % | 42 % |
| 6 blended pictures | 137.4 | 102.6 | 75 % | 50 % |
| 400 small draws | 60.4 | 42.4 | 70 % | 65 % |
| 60 turned sprites | 289.6 | 150.4 | 52 % | - |
| 20000 triangles | 358.7 | 390.0 | 109 % | 53 % |
| heavy shader maths | 71.0 | 40.8 | 57 % | 54 % |
| 256x256 upload a frame | 524.3 | 499.2 | 95 % | 54 % |
| clear only | 1037.5 | 851.6 | 82 % | 32 % |

Geometric mean 77 %; over the eight scenes with an old figure 49 % -> 81 %. Weakest: turned sprites (plain
textures here; the game's are compressed, which is not in this figure), shader maths (the compiler's code), many
small draws (also GPU time: the calls take 10.8 of 23.6 ms). One Android run differs from the next by up to 40 % in
uploads and clears.

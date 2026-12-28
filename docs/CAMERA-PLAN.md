# Cameras: plan and state

Board: Styx, stock tree dt13.

| | front | rear |
|---|---|---|
| sensor | mt9v113, VGA, finished YUV | s5k5e2, 5 MP, raw Bayer |
| CCI address (8 bit), ID | 0x7a, 0x2280 | 0x20, 0x5e20 |
| CSI | PHY 1, decoder 1, 1 lane | PHY 0, decoder 0, 2 lanes |
| clock pin (23.88 MHz) | GPIO 27 | GPIO 26 |
| reset, standby | 28, 33 | 35, none |
| supplies | L10 1.8 V, GPIO 34 (analog, shared) | the same; focus motor L17, **which is also the screen's and the sensor hub's: never switch it** |

1. **Works (`kext/msmio/cam.c`):** 3 s after the driver starts,
   each sensor is powered, asked for its ID and switched off. Log lines:
   `msmcam: front mt9v113: chip ID 2280, as expected`.
2. **Done, 2026-12-23 (`kext/msmio/camcap.c`):** the front camera's picture is
   in memory, 640 x 480 UYVY, whole frames, colours near neutral. 9 to 18 frames a second in room light:
   the sensor lengthens its exposure itself (Motorola's 8 to 30 fps setting).
   - Path: CSIPHY1, CSID1 (type 1e), ISPIF raw interface 0, VFE write master 0,
     no IOMMU. Receiver values are Android's own, read while its camera ran.
   - The sensor must already send whole frames when the router opens: the write
     master only counts lines, so starting inside a frame shifts every picture.
   - Controller variables (0990) are read anew only after 098c is written again.
   - Reading registers under Android: run `mm-qcamera-app` as root (0, B, A =
     front preview), wait 10 s, never read the ISPIF (0x1b0a000) then: it hangs.
     The rear camera's complete VFE setup was read the same way.
3. iOS's side. Its camera code is a plug-in, and Celestial chooses it by kernel
   service (`figCreateVideoCaptureDevice`, 33dea790): for each of the classes
   `AppleH4CamIn`, `H3`, `H2`, `H1` that IOKit finds, it loads
   `/System/Library/MediaCapture/H<n>ISP.mediacapture` and calls
   `H<n>ISPCaptureDeviceCreate`. iOS 6 ships H4 and H3. So ours is a kernel class
   named **AppleH2CamIn** and our own `H2ISP.mediacapture` (not H1:
   `FigVideoCaptureDeviceFirmwareIsLoaded`, 33dea4cc, asks for H6, H4, H3 and H2
   only, and wants a property of the service to be true). The plug-in hands out
   CMSampleBuffers (section 5).
4. **Rear camera: works, 2026-12-23**, tested without iOS: 1280 x 960 at 30 pictures a
   second, 2560 x 1920 too. Raw Bayer goes the front camera's way (raw interface 0, write
   master 0); the VFE's own processing is not used. Colours are made in software
   (`user/h2isp/convert.c`, NEON): 18 ms a picture. Exposure, white balance and focus are
   software too. The sensor's own colour bars (register 0601 = 2) come out right, so the
   Bayer order is green red / blue green. The focus motor answers at I2C 0x0c.
   - Selector registers: PHY n's clock is at 0x1b00030 + 8 n. 0x1b00034 and 3c stay 3;
     with 34 cleared the rear decoder gets nothing.
   - Buffers for programs are in iOS's own memory. The graphics pool is never cached for
     programs, whatever is asked for: 170 ms a picture.
5. **iOS's side: written, tested on the Mac, not yet run in iOS.**
   - Kernel service `AppleH2CamIn` (`kext/msmio/camsvc.c`, calls in `camuser.h`), its client
     named `AppleH2CamInUserClient`: the name mediaserverd's sandbox allows.
   - Plug-in `user/h2isp/h2isp.c` -> `/System/Library/MediaCapture/H2ISP.mediacapture`.
     Interface read from the 4S's H3ISP plug-in: a FigCaptureDevice with a StreamArray, each
     stream with BufferQueue and StillImageBufferQueue (CMBufferQueue), SupportedFormatsArray,
     start and stop. Properties it does not list, Celestial does not use.
     `tests/host/test_h2isp.c` runs it with the Mac's CoreMedia and a pretend kernel.
   - Sizes: `tools/campresets.py` rewrites MediaToolbox's N94/AVCaptureSession.plist so that
     sensor, capture and preview are equal and not turned: Celestial then needs no scaler.
   - Preview: CoreAnimation takes a 420f surface as two textures (luminance; luminance and
     alpha, half size). `gpu/gli/iosurface.c` copies both planes, 2 ms a picture.
   - JPEG: Celestial falls back to software when there is no AppleJPEGDriver.
   - Off: `sudo SURNIA_CAMERA=off tools/sd_update.sh`, or the file
     `/private/var/surnia-camera-off`. Log lines: `h2isp:` in the syslog, `msmcam:`.
6. Left: a first run in iOS; stills at 2560 x 1920; video needs an H.264 encoder.

Test without iOS: `CAMBENCH=1 bash gpu/gli/build.sh glbench`, image as in tools/gpurig.sh;
`tools/campic.py LOG DIR` makes the rear picture. The front camera reports numbers only.

## 2026-12-23: black screen, iOS running

First boot of the camera image: iOS ran (300 pictures shown after 300, backlight on), nothing to be seen. The
service voted L17 off after asking the rear sensor for its ID. L17 is the panel's supply (stock tree 13:
`vdd` and `vci_disp` of mdss_dsi, always on). Checked in the PMIC's status register on the phone: on with the
service as it is now, off after that vote. L10 is the cameras' alone. The log says "msmcam: supplies: L17 ...".
Before switching any supply: look up all its users in tree 13. Runs without anybody at the screen do not see this.

## 2026-12-23: first run in iOS, shutter stays closed

The plug-in was loaded, found both cameras and was torn down and made again 960 times without ever being
started. Celestial's _livesource_configureVideoProcessingChain (33e0cb82) needs ColorPrimaries,
TransferFunction and YCbCrMatrix of a stream; without one of them it fails and tries again. H3ISP answers
709, 709 and 601 (its small pictures); ours does now too. Read on to the end of that function: nothing else
of what it takes from the stream is missing, noise reduction and face detection are only made when asked for.
Everything asked or set that the plug-in does not know is logged (150 lines). Not yet run.

## 2026-12-23: second run in iOS, still closed

The colour answers were accepted: the chain was set up once, no loop. Two causes left, both ours:

- No clock. Celestial's splitter thread takes the camera's clock or the microphone's (33e0426a); with neither
  it leaves before the stream's start, without a message. The plug-in said "none"; now it gives
  CMClockGetHostTimeClock(), as H3ISP does.
- The Camera app was ended by an exception: -[PLCameraController _autofocus:autoExpose:] sets an exposure
  point when the preview starts, without asking, and campresets.py had removed
  exposurePointOfInterestSupported. It is offered again (the plug-in ignores the point).

Focus, exposure mode and white balance are asked for first and need nothing. Not yet run.

## 2026-12-23: third run in iOS: no crash, black at the back, the front freezes the app

- **Back: the compositor could not open the pictures.** 74 pictures were handed over in 4 s and the shutter
  opened, but backboardd never took in a 420f surface. The preview goes through a CAImageQueue, which carries
  surface numbers; CA::Render::ImageQueue::update calls IOSurfaceLookup and, when that gives nothing, sets an
  empty texture without a message. The kernel (808bfbec) gives a surface to another process only when its global
  bit is set. CoreVideo sets IOSurfaceIsGlobal only for pools asked to be CoreAnimation compatible; H3ISP asks for
  it itself; ours did not, now does. The host test checks it. The format was not the reason: 420f passes through
  MediaToolbox's pipeline unconverted.
- **Front: PreviewVideoMirror** in the front camera's Common preset. Celestial gives it to
  _livesource_setupVideoScalerForPreview -> VTImageRotationSession, the 4S's hardware; it fails and the camera is
  made again for ever. campresets.py leaves it out; the plug-in mirrors the front's preview rows, not the photos.
- Who turns what: the preview layer turns by 90 degrees in portrait (AVCaptureVideoPreviewLayerTransformForPlacement)
  and never mirrors. Built in at 90 (back) and 270 degrees (front) according to Android; a 4S has 90 for both, so
  photos of the front are turned upside down by the plug-in.
- Log: brightness and the number of pictures nobody took, at pictures 1, 30 and 100.

Run: both previews show (fourth run, below).

## 2026-12-23: fourth run in iOS: both previews work; no photos, the back blurrier than Android

- **Photos.** The shutter's sound played, no photo was asked of the plug-in (Celestial takes the newest preview
  picture, _livesource_CaptureStillImageNow, 33e02716) and nothing was saved. _FigAspenCreateJPEGFromCVPixelBuffer
  opens AppleJPEGDriver; without one it gives up (33dec138). Only a chip that fails (33dec1cc) leads to
  _softwareJPEGEncode; "falls back without the driver", written here before, was wrong. tools/cache_patch.py
  `photo` sends the branch to 33dec1cc: one byte, at 0x3dec138 of the cache; sd_update.sh does it, SURNIA_CAMERA=off
  takes it back. Memory for the JPEG: PurpleEDRAM, then PurpleGfxMem, which the shim provides. Folders on the card
  are there and belong to mobile. A photo is 1280 x 960 for now, a preview picture; Android's has 5 MP.
- **Blur, 1: focus.** The measure of detail was too coarse: simulated with sensor noise, the search ended 76 of
  1023 steps from the right place on average at 20 % contrast, 376 at worst. Squares of 10-bit differences over all
  rows: 6 and 16. Subjects of 10 % contrast in the dark still miss (106 on average).
- **Blur, 2: no sharpening.** Of bars 4 pixels apart the conversion kept 56 % of the contrast; now 94 %
  (test_convert). Less of it at higher gain. A picture now takes 24 ms of the 33 there are (18 before), still 30 a
  second in the test without iOS.
- Tapping to focus is not there: the presets offer no focus point, and offering one moves Celestial to its
  autofocus processor. The search starts again when the detail in view changes by a third.
- New in the log: "focus N at P of 1023, detail ..." after each search, "photo taken: error E, JPEG in N bytes".

## 2026-12-27: the lens never moved

Same scene, stock Android and our driver (`CAMBENCH=2`, without iOS and card):

- Exposure was right: Android took 1/30 s at ISO 500; ours at 1/30 s and gain 5 gives a mean Y of 90 (Android's
  photo 126). A lit room does need that much. The target is 180 now (was 135), and 1/30 s is kept up to gain 10.
- **The focus motor is a ROHM BU64245GWZ** (the library Android has loaded), not a DW9714. Same address 0x0c, other
  words: `0xc400 | position` after 8c3b 9401 9c5e a4e1 c45e. DW9714 words are acknowledged and leave it asleep, so
  "motor ok" said nothing. Detail over the whole way: 392 to 400 before; now 170 to 1520 with a clear top at 200.
- The search covers 120 to 440 in steps of 40, then 14: it ended on 200, the top. Asleep again when the camera stops.
- Seen, not done: the picture is warm in the middle, bluish and darker outside (no lens shading correction yet).

Photos: still not saved in the fifth run; the encoder patch is on the card, no PhotoTaken came. The plug-in now logs
every step after the shutter ("h2isp: photo: ..."), the live source's flags and each FigSignalErrorAt with its place.

### Sixth run, 2026-12-27 (iOS)

- The lens moves in iOS too: focus at 160, detail 7886 against 613 at the worst place.
- After the shutter the app holds the picture and nothing is saved. The step log heard 0 of 10 steps: mediaserverd
  loads Celestial privately, so `dlsym(RTLD_DEFAULT)` finds none of its names. The "photo taken" listener had the same
  fault: its silence in runs 4 and 5 meant nothing. Now asked of Celestial itself (`dlopen` with RTLD_NOLOAD).
- Black bar, no shutter button: on a tall screen PhotoLibrary wants 30 `_2only_-568h@2x.png` pictures a 4S does not
  have. `tools/cameraui.py` (from sd_update.sh) makes them on the card from its own; `--remove` takes them away.

### Seventh run, 2026-12-27: why no photo was saved

- The step log works: shutter, DidCapturePhoto, then `photo taken: error -12905` (kVTPixelTransferNotSupportedErr), front
  and rear. The software JPEG encoder wants BGRA, the thumbnail (512 x 384) too; VideoToolbox leaves both conversions
  to the 4S's scaler chip.
- The plug-in takes over Celestial's import pointers for VTPixelTransferSessionTransferImage and VTImageRotation-
  SessionTransferImage (only when they hold the expected addresses) and does with `pic_transfer` (convert.c, tested on
  the Mac) what VideoToolbox refuses. No Substrate needed. Log: "photos: ... taken over", "transfer gave ...". Not yet run.
- The bar and shutter button show; the button now has a ring (`tools/cameraui.py`, version 2).

## Eighth run (2026-12-27, 22:16): the thumbnail is made, then the recorder hangs

The software transfer worked for the thumbnail (420 ms), then nothing. The kernel's snapshot of mediaserverd
(the two reports in `/private/var/logs/CrashReporter`, read through Android because only root may read them) shows
one thread with 36 s of processor time inside `pthread_once` inside `pthread_once`:

- Celestial's `_FigAspenCreateJPEGFromCVPixelBuffer` asks `_JPEGDeviceInterface_supports420f`, which runs the
  chip set-up `__initalizeService` (33deca44) once.
- The set-up asks `__internalCheckSupportsDCTDownScaling`, and that one, when there is no `AppleJPEGDriver`, runs
  the same once-only set-up again. It waits for itself for ever. A 4S always has the chip, so Apple never saw it.
- `FigAspenShouldUseHardwareDecode` (ImageIO) and `FigCreateCGImageFromJPEG` (Photos) begin with the same set-up,
  so opening photos could hang any app in the same way.

`tools/cache_patch.py ... photo` now changes three places: the inner question is not asked (33deca7a), a camera
picture goes straight to `_softwareJPEGEncode` (33debea4), and the older change (33dec138) stays. The software
encoder needs a second transfer, 1280 x 960 to BGRA; `pic_transfer` has a quicker way for that (3 times on the Mac,
byte for byte the same result as the old one).

Not known yet: whether the encoder finishes, and what assetsd does with the photo. `PLCreateThumbnailsWithJPEGData`
needs the chip too, but it already has a way to say no (as for pictures too large for the chip).

## Ninth run (2026-12-27, 22:32): photos are saved

Rear and front: `photo taken: error 0`, IMG_0003.JPG (270 KB) and IMG_0004.JPG (129 KB) on the card, confirmed by the
user. Shutter to saved is about a second, 0.4 s of it the rear thumbnail. Still open: lens shading, noise, photos
larger than 1280 x 960, tap to focus.

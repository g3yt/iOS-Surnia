# Cameras: plan and state

Board: Styx, stock tree dt13.

| | front | rear |
|---|---|---|
| sensor | mt9v113, VGA, finished YUV | s5k5e2, 5 MP, raw Bayer |
| CCI address (8 bit), ID | 0x7a, 0x2280 | 0x20, 0x5e20 |
| CSI | PHY 1, decoder 1, 1 lane | PHY 0, decoder 0, 2 lanes |
| clock pin (23.88 MHz) | GPIO 27 | GPIO 26 |
| reset, standby | 28, 33 | 35, none |
| supplies | L10 1.8 V, GPIO 34 (analog, shared) | the same, focus motor L17 |

1. **Works (`kext/msmio/cam.c`):** 20 s after the driver starts,
   each sensor is powered, asked for its ID and switched off. Log lines:
   `msmcam: front mt9v113: chip ID 2280, as expected`.
2. **Done, 2026-12-23 (`kext/msmio/camcap.c`):** the front camera's picture is
   in memory, 640 x 480 UYVY, whole frames, colours near neutral. Only with
   boot-arg `msmcam=1`; no iOS side yet. 9 to 18 frames a second in room light:
   the sensor lengthens its exposure itself (Motorola's 8 to 30 fps setting).
   - Path: CSIPHY1, CSID1 (type 1e), ISPIF raw interface 0, VFE write master 0,
     no IOMMU. Receiver values are Android's own, read while its camera ran.
   - The sensor must already send whole frames when the router opens: the write
     master only counts lines, so starting inside a frame shifts every picture.
   - Controller variables (0990) are read anew only after 098c is written again.
   - The test image (`msmsd=0 msmcam=1`, `REBOOT=45`) puts a small grey picture
     into ramoops as "CAM:" lines.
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
   CMSampleBuffers; the table of functions it must offer is not worked out yet.
4. Rear camera: needs the VFE's Bayer processing, exposure, white balance, focus.

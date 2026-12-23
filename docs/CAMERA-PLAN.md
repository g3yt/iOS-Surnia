# Cameras: plan and state

Board: Styx, stock tree dt13. Nothing here has run on the phone yet.

| | front | rear |
|---|---|---|
| sensor | mt9v113, VGA, finished YUV | s5k5e2, 5 MP, raw Bayer |
| CCI address (8 bit), ID | 0x7a, 0x2280 | 0x20, 0x5e20 |
| CSI | PHY 1, decoder 1, 1 lane | PHY 0, decoder 0, 2 lanes |
| clock pin (23.88 MHz) | GPIO 27 | GPIO 26 |
| reset, standby | 28, 33 | 35, none |
| supplies | L10 1.8 V, GPIO 34 (analog, shared) | the same, focus motor L17 |

1. **Written (`kext/msmio/cam.c`), not run:** 20 s after the driver starts,
   each sensor is powered, asked for its ID and switched off. Log lines:
   `msmcam: front mt9v113: chip ID 2280, as expected`.
2. Front camera's picture into memory: CSIPHY1, CSID1, ISPIF, and the VFE's raw
   path, with no image processing.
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

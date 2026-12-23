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
3. iOS's side. Its camera code is a plug-in, `H4ISP.mediacapture`; Celestial
   also looks for `H1ISP` and `H2ISP`, which iOS 6 does not ship. The plan is a
   plug-in of our own in a free place that hands out CMSampleBuffers. Still to
   be checked: that Celestial goes on to the next name when the first fails.
4. Rear camera: needs the VFE's Bayer processing, exposure, white balance, focus.

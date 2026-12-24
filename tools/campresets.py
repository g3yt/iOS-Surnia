#!/usr/bin/env python3
"""The sizes iOS may ask of this phone's cameras.

    campresets.py ORIGINAL OUT

Rewrites the 4S's AVCaptureSession.plist (MediaToolbox.framework/N94) for the
plug-in user/h2isp: rear 1280 x 960, front 640 x 480, one pixel format, and
sensor, capture and preview the same everywhere and not turned, so that
Celestial does not need the 4S's scaler. Flash, torch, HDR, focus points,
stabilization and face detection by hardware are not there. An exposure point
is offered although the plug-in does nothing with it: the Camera app sets one
when the preview starts, without asking, and is thrown out if there is none
(-[PLCameraController _autofocus:autoExpose:], crash of 2026-12-23).

The front camera's PreviewVideoMirror goes too: Celestial hands it to the 4S's
rotator, fails and starts the camera over for ever (_livesource_
setupVideoScalerForPreview, run of 2026-12-23); the plug-in mirrors instead.
"""
import plistlib
import sys

SIZE = {1: (1280, 960), 2: (640, 480)}      # by position: back, front
KEEP = ("Common", "Photo", "High", "Medium", "Low", "640x480", "352x288")
FORMAT = "420f"


def main():
    with open(sys.argv[1], "rb") as f:
        d = plistlib.load(f)
    for dev in d["AVCaptureDevices"]:
        size = SIZE.get(dev.get("position"))
        if not size:
            continue                        # the microphone
        w, h = size
        for k in list(dev):
            if k.startswith("AVCaptureSessionPreset") and k[len("AVCaptureSessionPreset"):] not in KEEP:
                del dev[k]
        for k in ("flashModes", "torchModes", "focusModes", "hasFlash", "hasTorch", "hdrSupported", "stabilizationSupported",
                  "rawCaptureSupported", "faceDetectionSupported",
                  "FocusPointOfInterestWindowSize", "FocusCenterWindowSize"):
            dev.pop(k, None)
        dev["exposurePointOfInterestSupported"] = True
        dev["exposureModes"] = [2]          # by itself, all the time
        dev["whiteBalanceModes"] = [2]
        dev["formats"] = [{"Width": w, "Height": h, "MinFrameRate": 1, "MaxFrameRate": 30}]
        for k, preset in dev.items():
            if not k.startswith("AVCaptureSessionPreset"):
                continue
            o = preset.setdefault("LiveSourceOptions", {})
            port = o.get("VideoPort")
            o.clear()
            for part in ("Sensor", "Capture", "Preview"):
                o[part] = {"Width": w, "Height": h, "PixelFormatType": FORMAT}
            o["MinFrameRate"], o["MaxFrameRate"] = 15, 30
            if port:
                o["VideoPort"] = port
            if "Description" in preset:
                preset["Description"] = "surnia %s %dx%d" % (dev["localizedName"], w, h)
    with open(sys.argv[2], "wb") as f:
        plistlib.dump(d, f, fmt=plistlib.FMT_XML)


main()

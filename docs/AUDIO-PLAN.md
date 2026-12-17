# Audio on surnia: plan and findings

Status 2026-12-17: research. Nothing is built yet.

## The hardware (stock DT 0231000.dtb)

`qcom,msm8x16-audio-codec`. The analog codec is a PM8916 peripheral
(on SPMI), and the digital codec plus the I2S interface (LPAIF) and its DMA
are in the SoC's LPASS. Mainline Linux drives these without the ADSP:
`sound/soc/qcom/lpass-apq8016.c`, `lpass-cpu.c`, `lpass-platform.c`,
`sound/soc/codecs/msm8916-wcd-digital.c` and `msm8916-wcd-analog.c`.

## What iOS 6 (10B329, N94) uses

- **Userland talks to `IOAudio2Device` and nothing more specific.** In the
  shared cache, CoreAudio's `HAL_IOA2PhysicalDevice` matches
  "IOAudio2Device". No userland image names AppleEmbeddedAudio or the
  codec classes.
- The iPhone's stack, from the device tree and the kext personalities:
  - `/arm-io/i2s0` ("i2s-1,samsung", DMA from `cdma`) with the
    `audio0` child "audio-data,cs42l63".
  - `/arm-io/i2c0/audio0` "audio-control,cs42l63" (speaker/headset
    wiring, the mute GPIO, the jack interrupt) matches
    `AppleCS42L63Audio` (IOProviderClass AppleARMIICDevice).
  - The libraries: IOAudio2Family <- AppleARMIISAudio <- AppleEmbeddedAudio
    <- AppleCS42L63Audio.
- Classes, from `tools/kclasses.py` (prelinked kexts have no symbols; this
  reads each class's OSMetaClass construction from __mod_init_func):

| class | kext | super | size | vtable |
|---|---|---|---|---|
| IOAudio2Device | IOAudio2Family | IOService | 0x6c | 0x80738100 (meta 0x8073959c) |
| IOAudio2DeviceUserClient | IOAudio2Family | IOUserClient | 0xa0 | 0x807384f0 |
| AppleARMDMAAudioDevice | AppleARMIISAudio | IOAudio2Device | 0x98 | 0x807c1650 |
| AppleARMIISAudioDevice | AppleARMIISAudio | AppleARMDMAAudioDevice | 0xbc | 0x807c11e0 |
| AppleBasebandAudio | AppleBasebandAudio | AppleARMIISAudioDevice | 0xc4 | 0x807f8080 |

- **IOAudio2Device's interface is vtable slots 206-226** (IOService ends at
  205). 206 reads a "running" flag (byte at +0x54), and 207/208 set and
  clear it and call a virtual at vtable +0x68. These are probably
  start/stop I/O.
- AppleARMDMAAudioDevice overrides IOAudio2Device slots **207, 208, 220,
  221, 222, 224, 226** (plus init, free and the IOService ones at 0, 1, 7,
  13, 20, 89), and adds 227-244. 229, 231 and 235-239 of those are pure
  virtual: the DMA/I2S hooks its subclass supplies.

## The protocol, so far

- **IOAudio2DeviceUserClient** (the HAL's connection) overrides
  externalMethod (slot 206) and getTargetAndMethodForIndex (213). Both run
  under the device's command gate (the object at +0x88, runAction at vtable
  +0x70). Method lookup is the old IOExternalMethod style (no dispatch
  table), and the gated lookup **forwards to the device: IOAudio2Device slot
  212** (vtable +0x350, at 0x80734f80). So the method set belongs to the
  device class, and a subclass can extend it. Next: read slot 212's table.
- Formats travel as dictionaries (CoreAudio exports
  IOAudio2_ASBDFromDictionary / DictionaryFromASBD). The keys, from
  CoreAudio's strings: "sample rate", "format ID", "format flags", "bytes
  per packet", "frames per packet", "bytes per frame", "channels per
  frame", "bits per channel", "current format", "available formats", "min
  sample rate", "max sample rate", "output streams", "input streams",
  "stream ID", "starting channel".
- Notifications to the HAL: "com.apple.system.IOAudio2.oink." plus
  HAL_IOA2PhysicalDevice::_HandleDeviceNotification(IOAudio2Notification).

## The HAL plug-ins (/Library/Audio/Plug-Ins/HAL)

AirTunesHAL, BTAudioHALPlugIn, LEAudioHALPlugin, NullHALPlugin and
**VirtualAudio.plugin**. VirtualAudio (AudioDriverPlugIns-404.20,
"Aspen") is iOS's routing and policy layer over the hardware devices. It is
platform-specific (Device_Codec_Aspen, Device_Speaker_Aspen, classes named
_N94). It finds hardware devices by Device UID and drives codec-control
properties (gains, ports: Built-In Speaker / Receiver / Microphone, wired
headphones). It is the plug-in that hung mediaserverd with **no** hardware
device, so it was moved aside (sd_update.sh). Consequence: our device
must look enough like the N94 codec device (its UID, its streams and its
codec-control properties) for VirtualAudio to adopt it, or audio stays
off the VirtualAudio path. Next: the Device UID and properties it
expects (its strings, and AppleEmbeddedAudio's property names).

## Plan

0. **Kext space.** Audio gets a second prelinked slot. AppleD1881PMU
   (0x80ae9000, 0x18000 bytes; the iPhone's PMU, not on surnia) or
   AppleCS42L63Audio (0x80aca000, 0x7000). kextinject.py needs a second
   kext build and link (its own KEXT_BASE) and a check that no loaded kext
   lists the replaced one as a library.
1. **The iOS interface (RE).** Meaning of slots 206-226: read
   IOAudio2Device's own code, the user client's externalMethod table
   (IOAudio2DeviceUserClient), and AppleARMDMAAudioDevice's overrides. In
   particular: how the HAL gets the ring buffer (a memory descriptor through
   clientMemoryForType?), the stream format description (properties?), and
   the zero-timestamp mechanism the HAL uses for its clock.
2. **A silent device.** `MSMAudio`, an IOAudio2Device subclass in C
   (vtable copied from IOAudio2Device with our slots, as fb.c does for
   IOMobileFramebuffer). It advertises one 48 kHz 16-bit stereo output and
   publishes a ring buffer with timestamps from a timer. Success means
   mediaserverd and the HAL accept it and apps "play" into it (sounds and
   music progress) with no hardware.
3. **LPASS playback.** Clocks (GCC ultaudio/LPAIF/digcodec), the LPAIF
   DMA ring on the same buffer, MI2S, the digital codec, then the analog
   codec over SPMI (check APPS owns PM8916's codec peripherals) and the
   speaker/headphone path. The DMA interrupt period drives the timestamps.
4. Later: microphone (capture), headset detection, volume keys to the
   HAL, VirtualAudio.plugin back in place.

Risk: step 1 is undocumented RE. If IOAudio2Device turns out to need
AppleEmbeddedAudio-specific properties for the HAL to adopt it, step 2
would subclass AppleARMDMAAudioDevice instead and supply its DMA hooks.

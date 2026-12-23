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

## The user-client method table (decoded)

IOAudio2DeviceUserClient builds 9 IOExternalMethod entries (24 bytes each).
Every entry targets the **device** (uc+0x78) and calls a device vtable slot:

| sel | device slot | kind | in / out | meaning (from AppleARMDMAAudioDevice) |
|---|---|---|---|---|
| 0 | 207 | scalar | 0 / 0 | start IO (DMA device overrides) |
| 1 | 208 | scalar | 0 / 0 | stop IO (overrides) |
| 2 | 216 | scalar | 2 / 1 | base: unsupported (0xe00002c7) |
| 3 | 219 | struct out | 0 / 32 | base handles it (reads state at +0x64) |
| 4 | 220 | struct in | 8 bytes | set sample rate (a double); posts notification type 4 via slot 218 |
| 5 | 221 | scalar+struct in | 1 / 40 | set stream format: stream ID + ASBD (40 bytes) |
| 6 | 222 | scalar | 2 / 0 | set control value (ID, value), run on the command gate |
| 7 | 223 | scalar | 3 / 0 | base: unsupported |
| 8 | 217 | struct in/out | var | base: unsupported |

Other device slots:
- 209: the user-client trap (the IO trap, used when the device sets
  "wants input/output trap").
- 215: clientMemoryForType. Type 0 is the device's shared 40-byte
  status block (allocated in start: IOBufferMemoryDescriptor, kernel/user
  shared, at +0x58). The DMA device writes sample time (64-bit) and host
  time (64-bit) there at every buffer wrap: the zero timestamp. Types
  0x1xxxxxxx / 0x2xxxxxxx (low bits = stream ID) go to slots 224 / 225,
  which return the stream's ring buffer.
- 218: post a notification to the HAL (bumps a seed at +0x64).
- 226: deferred config-change actions (4, 5).

A minimal device therefore overrides **207, 208, 220, 221, 224** (+226) and
fills in the properties below. That is what AppleARMDMAAudioDevice does;
its own subclasses (AppleEmbeddedAudioDevice) add codec controls.

## Device properties the HAL reads (CoreAudio's key strings)

Device: "device name", "device manufacturer", "device UID", "transport
type", "clock domain", "input streams", "output streams", "data exchange
blocks", "io buffer frame size", "input/output safety offset",
"input/output latency", "is running", "headset info", "input/output
channel layout", "wants input/output trap", "controls".
Stream: "stream ID", "starting channel", "current format", "available
formats", "terminal type", "buffer mapping options", "block ID".
Control: "control ID", "base class", "class", "scope", "element",
"read only", "variant", "value", "minimum/maximum value", "range map",
"start int value", "start db value", "integer steps", "db per step",
"selectors", "multi-selector", "property selectors", "is private".

**On N94 the device UID is "Codec".** AppleEmbeddedAudio vtable slot 286
returns that string and AppleEmbeddedAudioDevice stores it as "device UID";
the name is the service name (slot 285 = getName).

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
off the VirtualAudio path. VirtualAudio's DeviceFactory_Aspen picks a class by UID: Codec, Baseband,
Baseband Voice, HighlandPark, USB Audio Output, Voice, Bluetooth Voice,
Reference, Speaker, AppleSongbirdDSP, S/PDIF; anything else goes through
PV_CreateDeviceFromTransportType. Device_Codec_Aspen is demanding: it reads
codec controls and throws on a missing hardware volume range, mic sub-port
data or the transducer database. So the order is:
1. First run **without** VirtualAudio (as now): the HAL then sees our
   device directly. This tests the kernel protocol alone.
2. Then try VirtualAudio with UID "Codec" and add the controls it asks for
   (volume with a dB range first), or an unknown UID and the
   transport-type path, whichever needs less.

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

## Status (2026-12-17)

- **Step 0 done:** the second kext, org.surnia.driver.MSMAudio (kext/msmaudio),
  links at 0x80ae9000 in AppleD1881PMU's slot (0x18000 bytes; uses 0x3000).
  `make kext` injects msmfb first (out/kernelcache.msmfb), then this one
  (`kextinject.py --kext audio`). msmfb's bytes are unchanged.
- **Step 1 done:** the protocol above.
- **Step 2 built, not yet run:** MSMAudio, a silent IOAudio2Device. It has one
  output stream (44.1 kHz, 16-bit stereo, 'lpcm', flags 12), an 8192-frame
  ring, UID "Codec" and transport 'bltn'. A kernel thread writes the zero
  timestamp at each wrap. The format and stream dictionaries come from
  IOAudio2Family's own builders (0x80735ec9, 0x80735c55), so the encoding is
  the family's. The rate is 32.32 fixed point.

### What to look for (first run, VirtualAudio still moved aside)
Kernel log (surniamon's /private/var/surnia-kmsg.txt):
- `MSMAudio: registered (silent; 44100 Hz, 2 ch, ring 8192 frames = N ticks)`:
  the class loaded and published.
- `MSMAudio: map stream 1`, `set format`, `set rate`, `start IO`: the HAL
  (mediaserverd) opened the device and began IO. The order and the values
  are what this step is for: the raw rate words settle double vs 32.32.
- Nothing after `registered`: the HAL did not take the device. Check the
  device keys and the terminal type (0x0301 is a guess).
On the phone: keyboard clicks, the lock sound and ringtone previews in
Settings > Sounds should not hang anything (silence is expected).

### Run A1 (MSMAudio, VirtualAudio aside)
- The image booted normally. The kernel log had wrapped: no MSMAudio lines
  survived (the "registered" line is early; nothing had played yet).
- **mediaserverd crashed about 25 times**, every time in the same place,
  and never in the runs without the device: thread SystemSoundServer,
  UISoundNewRenderer -> AudioToolbox +0xebafe (0x30c1aafe), a NULL
  object. While setting up an 'lpcm' render format, AudioToolbox looks up a
  special object (ID -3, "current/default", by 0x30b54ee8) in a singleton
  table, gets NULL and calls through its vtable. So the HAL **did** take
  the device (the system sound server built a renderer for it). The object
  it lacks belongs to the routing layer that VirtualAudio provides on
  every real iPhone.
- Next run (A2): VirtualAudio back (`VIRTUALAUDIO=on sudo tools/sd_update.sh`),
  syslog now written to a file on the card (copied to
  out/card-logs/syslog.txt), so VirtualAudio's and CoreAudio's own error
  messages are visible. MSMAudio repeats its state at 30, 90 and 180 s
  (calls, IO starts, ring wraps), past the log wrap.
- Mobile crash reports (mediaserverd's) are now copied to
  out/card-logs/mobile and moved aside on the card.

### Run A2, and a correction to A1
- **Correction:** A1's "the crashes are new" was wrong. Until A1,
  sd_update.sh never copied the mobile crash folder, so no mediaserverd
  report was ever in out/card-logs to compare against. The SystemSoundServer
  crash (AudioToolbox +0xebafe) most likely predates MSMAudio. It is not
  evidence that the HAL used the device.
- A2 was A1 again. `VIRTUALAUDIO=on sudo ...` loses the variable (sudo resets
  the environment), so VirtualAudio stayed aside: its image is not in the
  crash reports' image list. Same crash (3 times).
- MSMAudio: **0 calls, 0 IO starts** in 180 s (its late status lines
  survived). The HAL never set a format, mapped a buffer or started IO.
- syslog stayed empty: iOS's syslogd writes syslog.conf's outputs only when
  started with `-bsd_out 1`. sd_update.sh now patches its launchd plist.
- Next run (A3): `sudo tools/sd_update.sh --virtualaudio`.

### Run A3 (2026-12-18)

Same as A2: MSMAudio registered, then 0 calls, 0 IO starts, 0 wraps at
30/90/180 s; one mediaserverd crash in SystemSoundServer (same AudioToolbox
+0xebafe NULL); VirtualAudio again absent from mediaserverd's image list; the
syslog copy 0 bytes. Not readable: the collecting run (without the flag)
moved VirtualAudio aside and emptied the syslog file, so whether either was
set up during the run is lost. sd_update.sh now leaves VirtualAudio where it
is unless told (--virtualaudio / --no-virtualaudio), and writes
out/card-logs/card-state.txt: the syslog's raw size and NUL count, where
VirtualAudio was during the run, syslog.conf and syslogd's arguments.

### Run A4 (2026-12-18): VirtualAudio sees the device

card-state.txt: VirtualAudio in HAL, syslogd -bsd_out 1, syslog 629 KB (no
NULs). The syslog has the answer at last. Each mediaserverd start:

    >vad< EXCEPTION: SubPortPolicy.cpp[99]: PV_GetInputStreamID():
          std::runtime_error: "The HAL returned input stream size of 0"
    >vad< ERROR: DeviceManager.cpp[174]: DeviceUpdateListener():
          Exception while creating PhysicalDevice with UID "Codec"
    >vad< ERROR: VirtualAudio_PlugIn.cpp[725]: HALIsInitingOrExitingListener():
          CAException thrown: nort

So VirtualAudio finds MSMAudio by its UID and rejects it for having no
input stream. With no device, assistantd and voiced time out on audio
sessions and ask for mediaserverd to be killed ("AudioSessionSetProperty
posting message to kill mediaserverd"): the 22 mediaserverd reports are
those kills (Killed: 9), not crashes. No SystemSoundServer crash this run.
MSMAudio saw only "stop IO" (the HAL resetting the device at each start).
Fix: a silent input stream (ID 2, terminal 0x0201, same format, its own
zeroed ring). Expected next: VirtualAudio's codec controls (hardware volume
range, data sources), whose dictionary keys IOAudio2Family has ("control
ID", "base class", "class", "scope", "start db value", "db per step",
"selectors"); AppleEmbeddedAudio builds them on N94.

### Run A5 (2026-12-18): input stream accepted; mediaserverd deadlocks

With the input stream, the "input stream size of 0" and "Exception while
creating PhysicalDevice" errors are gone; only "HALIsInitingOrExitingListener():
CAException thrown: nort" is left (once per mediaserverd start, as in A4;
'nort' is a common VirtualAudio error code, used at hundreds of places).
The UI stalled after the lock screen (SpringBoard drew 9 frames all run;
A3: 410) while the kernel kept going: mediaserverd deadlocks at startup.
Its RPC-timeout stackshot, symbolized against the shared cache (slide
0x12e000 that boot):

- main thread: FigMediaServerStart -> FigPlayerCMSessionOneTimeInitialization
  (pthread_once) -> waits on a CoreMedia mutex;
- a CMSession dispatch thread: AudioToolbox -> AudioObjectSetPropertyData
  -> VirtualAudio (+0x1227 -> +0x149b -> +0x185b -> +0x1351) -> waits on a
  VirtualAudio mutex that no live thread is inside VirtualAudio holding;
- VirtualAudio's own runloop thread idle.

So a VirtualAudio lock is most likely left held by the path that threw
'nort'. Every client (SpringBoard's system sounds included) then waits on
mediaserverd until its RPC timeout kills it, and so on after each restart.
VirtualAudio's log level is a preference (Log.cpp): domain
com.apple.audio.virtualaudio, key "logpriority" = error, warning, note, info,
details or minutiae (also tracepriority, trace* keys). sd_update.sh now
writes "details" for mobile (mediaserverd's user) so A6 shows the steps
before the throw.

### Run A6 (2026-12-18): Apple-logo loop; logpriority alone shows nothing

Same deadlock; this time SpringBoard was the one killed first ("mediaserverd:
RPCTimeout ... 'InitializeSystemSoundPorts'"), and each new SpringBoard waits
again: the Apple logo loops. Only the one ">vad< ERROR ... nort" line, as
before. VirtualAudio reads its keys with CFPreferencesCopyValue(key,
"com.apple.audio.virtualaudio", CurrentUser, AnyHost), so the file was read,
but its logger (Log.cpp, out through CFLog) prints messages above warning
only for categories whose trace* key is 1 (a 64-bit category mask built
from 37 keys: tracevirtualaudiodevice, traceroutingmanager, traceport, ...).
sd_update.sh now writes logpriority/tracepriority "details", printthreadid
and every trace* key but traceio.

### Run A7 (2026-12-18): still no verbose log; 'nort' read statically

The trace keys printed nothing either (most likely mediaserverd's sandbox
keeps it from reading the preference file; this kernel logs no sandbox
denials), so the throw was read from the code instead:

- HALIsInitingOrExitingListener (VirtualAudio +0x5af34) watches the system
  object's 'inot' (kAudioHardwarePropertyIsInitingOrExiting). When the HAL
  finishes starting, it calls PerformDeferredInitialization (+0x5b324) in a
  try block; the catch logs "CAException thrown: %s" at line 725.
- PerformDeferredInitialization takes the plug-in's state mutex
  (+0x5b43c: object from +0x1714, vtable +8), builds the initial routing
  request {category: 'cdft' (default), mode: 'imdf' (default)} and asks the
  routing manager for it (+0x113ac, +0x3caa0). On failure it logs
  'routeUpdateInfo.first: "Initial route change failed: %s."' (at debug
  level, so not seen) and throws the result code: **'nort' = no route**.
  The throw leaves the state mutex held, so every later property call
  (CMSession's, then SpringBoard's system sounds) blocks: the A5 freeze and
  the A6/A7 Apple-logo loop.

So VirtualAudio now accepts the device but finds no route from the AP to an
output port. Its routes are built from ports (pspk speaker, prec receiver,
headphones, imic/emic/fmic/smic mic sub-ports) that Device_Codec_Aspen
derives from the codec device: data sources (kAudioDevicePropertyDataSources,
"InitializeInputDataSources", "GetSelectableDataSources"), codec controls
addressed by element ("PV_GetCodecElement", kCodecControlPropertyElement*),
the hardware volume range, jack state. On N94 the codec's control list is
built in code (AppleEmbeddedAudio reads a "controls" array; "unknown base
class %#lx for control ID %ld"), not stored as plist data.

Options: (A) reverse Device_Codec_Aspen's port construction and publish
matching IOAudio2 controls (data source selectors, volume with dB range,
mute) from MSMAudio; (B) try an identity VirtualAudio treats more
generically (a USB audio device: transport 'usb ', ports puso/pusi) and see
whether the default route resolves to it. Until then, run without
VirtualAudio (sd_update.sh --no-virtualaudio) for a usable phone.

### Option A, step 1: the controls VirtualAudio builds ports from

- Device_Codec_Aspen::CreatePorts (VirtualAudio +0x81780) asks the HAL device
  AudioObjectHasProperty({'volm', 'outp', element}): element 4 makes
  "Built-In Speaker" (pspk), element 3 "Built-In Receiver" (prec), element 2
  (checked after {'jack','outp'}) the wired one; {'jack','inpt'} the wired
  mic; "Built-In Microphone" (pmbi) needs sub-port 'imic' (input data
  sources: 'imic', 'smic', 'fmic', 'beam' map to pmbi, 'emic' to pmwi,
  'linL'/'linR' to plin). The speaker also needs a hardware volume range.
- IOAudio2 control dictionaries (IOAudio2Family builders from 0x80733ddc;
  every value an OSNumber, booleans as 32-bit 0/1): "control ID", "base
  class", "class", "scope", "element", "read only", "variant", "name"; level
  controls add "value", "range map" (array of {"start int value", "start db
  value", "integer steps", "db per step"}) and "transfer function"; selectors
  add "value" and "selectors" (array of {"value", "name"[, "kind"]}); toggles
  add "value". CoreAudio also reads an optional "property selectors" list
  (up to 6), used once by AppleEmbeddedAudio, so ordinary volume controls
  back 'volm' by class. dB values are 32.32 fixed point (CoreAudio:
  hi + lo * 2^-32).
- AppleEmbeddedAudio's factory takes base classes levl, togl, slct, sldr;
  its control list comes from the codec driver as binary data, not a plist.
- MSMAudio now publishes: speaker volume (levl/vlme, outp, element 4) and
  receiver volume (element 3), -60..0 dB in 1 dB steps; the input data
  source (slct/dsrc, inpt) with one item 'imic' "Internal microphone".
  Slot 222 (set control value) stores the value in the dictionary.

### Run A8 (2026-12-18): a route at last; it wants output mute

The volume controls made the ports: VirtualAudio found the route
[category 'csav', mode 'imdf'] AP -> 'pspk' Built-In Speaker (its trace
messages print now). Activating it failed:

    Device_Codec_Aspen.cpp[582]: SetPropertyData(): HAL Precondition failure:
        Property [mute/outp/1] is not supported.
    RoutingManager.cpp[1835]: ActivateRoute(): CAException ... ProcessRoute: 'who?'
    RoutingManager.cpp[886]: Failed to activate a route list for which all ports were connected!

then 'nort' as before. The routing handler in use is the generic one
(Platform/Aspen/UnknownProduct/RoutingHandler_Playback_Unk.cpp), not N94's;
it mutes output elements 1, 2, 4, ... where {'mute','outp',n} exists. MSMAudio
now also publishes output mute toggles (togl/mute) on elements 0-4.

### Run A9 (2026-12-18): mute exists, setting it is "unsupported"

    Device_HAL_Common.cpp[147]: SetPropertyData(): FAIL with status -536870201
        (0xe00002c7, kIOReturnUnsupported): uid "Codec"; selector "mute";
        scope 'outp'; element 1

MSMAudio's slot 222 override logged nothing (0 calls), and 0xe00002c7 is
exactly slot 216's base return: the HAL sets control values through
user-client method 2 (slot 216: control ID, value in; one value out), not
method 6. MSMAudio now overrides 216 (stores the value, returns it).

### Run A10 (2026-12-18): controls are set; next, pass-through switches

MSMAudio got its first calls: "set control 5..8 1" (output mute on elements
1-4), through slot 216. VirtualAudio then stopped at

    Device_Codec_Aspen.cpp[582]: Property [bb2w/ptru/0] is not supported.

'bb2w', 'w2bb', 'fm2r' (scope 'ptru', play-through) are the properties
Device_Codec_Aspen registers in its constructor; AppleEmbeddedAudio's factory
builds them as toggles (with Eanb, 6wnf, STem, Eanc, bb2v, STen, w2ba, trrb,
dmut, trrc). MSMAudio now publishes toggles bb2w, w2bb, fm2r (ptru, element
0) and dmut (outp, element 0), all 0. (This run also left a
surnia-kmsg.prev.txt: an earlier boot, same results.)

### Run A11 (2026-12-18): switches accepted; master volume read

Sets 5-8 (value 1) and 10, 11 (value 0) arrived; 10 and 11 were no control
ID of ours (the switches were 16-19) but are positions 10 and 11 in the
array, so control IDs are now position + 1. VirtualAudio then stopped at

    Device_Codec_Aspen.cpp[456]: GetPropertyData(): Property [vold/outp/0] is not supported.

(the master output volume in dB). MSMAudio now publishes master volumes on
element 0 for output and input (-60..0 dB) ahead of the per-port ones.

### Run A12 (2026-12-19): N94's handler wants the "Voice" device

All sets landed on the right controls (IDs by position): mutes 6-9 = 1,
switches 10-11 = 0, master volume 1 = 60 (0 dB), switch 13 = 0. This time
the N94 routing handler ran and stopped in its first step:

    RoutingHandler_Base_N94.cpp[125]: ClearRouting(): "could not get voice device"

ClearRouting looks up the device with UID "Voice" (VirtualAudio makes
Device_Voice_Aspen for it) and sets its global data source [ssrc/glob/0] to
'ap2v'. On N94 that device is i2s2's "audio-data,voice" node; its
"data-sources" property lists ap2v "Codec", bths "Bluetooth", ap2d "DSP"
(8-48 kHz). Device_Voice_Aspen passes ssrc/glob straight to the HAL device.

MSMAudio now starts twice, from two personalities (MSMAudio, and
MSMAudio-Voice with msm-voice = 1): "Codec" as before, and "Voice" with the
same streams, master volumes, the input source, and a global data source
selector with those three values. Kernel log lines now name the device.

### Run A13 (2026-12-19): Voice works; the route reaches the stream format

"Voice" registered and got its data source set (control 3 = 'ap2v'). The
Codec then got the rest of the route: mute 9 = 0 (speaker unmuted), switch
2 toggled, "set format 1". It stopped at

    VirtualStream.cpp[465]: GetCurrentFormats(): Error 'what' getting virtual
        format for actual format [16/44100/2; flags 0x4c; 4 bytes/frame]

VirtualStream (+0x2a994) pairs each actual format with a virtual one: an
actual format matches if its fields agree (0 = any, +0x26ac4) and its rate
is within the pair's ranged description, min (+40) .. max (+48). MSMAudio's
"available formats" were plain format dictionaries, without "min/max sample
rate", so the range was presumably 0..0. They are now built with the
family's ranged builder (0x80735f70: min, max, then the format fields),
min = max = 44.1 kHz. (Unverified that this is the only mismatch: flags 0x4c
include 0x40, kAudioFormatFlagIsNonMixable, which the HAL added.)

### Run A14 (2026-12-19): iOS boots with VirtualAudio; audio IO runs

The ranged formats were the fix: no VirtualAudio errors at all. The route
activated (speaker unmuted, master volume 0 dB), and the HAL drove the device:
set rate 44100 (twice), start IO, map stream 2 and 1, stop IO, then the
route switches again (mutes, Voice 'ap2v'). mediaserverd (pid 18) lived the
whole run; SpringBoard came up. Nothing is heard, as expected: MSMAudio
plays into memory.

Left over: assistantd killed once at boot (RPC timeout on
'AudioSessionSetProperty', while the first route was set up); vsassetd
SIGABRT (voice assets); locationd's usual crash loop (no Bluetooth).
ReportCrash had stopped saving ("reached the limit for logs"): the root-only
crash reports were copied but never cleared, so sd_update.sh now moves them
aside like the mobile ones.

**Step 1 (the iOS side) is done.** Next is step 2: real output, LPASS +
the PM8916 codec, feeding the speaker from MSMAudio's ring.

## Step 3: the speaker (2026-12-19, built for run H1)

kext/msmaudio/hw.c drives the speaker path from the CPU, as mainline Linux
does without the DSP (sources: lpass-apq8016/-cpu/-platform.c,
msm8916-wcd-digital/-analog.c, gcc-msm8916.c; speaker routing as in
postmarketOS's MSM8916 UCM):

    ring -> LPAIF RDMA 0 (0x7708000 + 0x8400) -> primary MI2S (0x1000),
    16-bit stereo 48 kHz -> digital codec (0x771c000): RX3 = RX1 + RX2
    -> PDM, GPIO 63-68 -> PM8916 analog codec (SPMI USID 1, 0xf000/0xf100):
    SPK DAC -> class-D PA

From the stock DT (0231000.dtb): msm-codec-type internal, no external PA,
codec MCLK 9.6 MHz, PDM pins 63-68 (function 1, 8 mA, no pull); supplies L5
and S4 (1.8 V, on) and L13 (mic bias only).

- GCC (0x181c000): ultaudio AHB RCG 0x1c010 = GPLL0/8 (100 MHz; Linux asks
  131 MHz, the table tops out at 100), branches 0x1c028 (ixfabric), 0x1c000
  and 0x1c004 (PCNOC mport/sway); pri I2S RCG 0x1c054 = XO * 2/25 =
  1.536 MHz (M/N/D 2/~23/~25, dual edge), branch 0x1c068; codec MCLK RCG
  0x1c09c = XO/2, branch 0x1c0b0. LPASS registers are touched only after
  every branch reports on.
- 48 kHz, because the crystal alone makes its bit clock (44.1 kHz needs
  GPLL1). MSMAudio's format moved to 48 kHz.
- The output ring is now physically contiguous and write-combined
  (inTaskWithPhysicalMask; the HAL maps it write-combined too), so the DMA
  and the HAL agree without cache maintenance. The DMA plays it from start
  IO to stop IO; the timestamps stay computed from the kernel clock, which
  shares the crystal with the I2S clock.
- The analog codec is written through the display kext's spmi_read/write
  (linked by address, tools/fbsyms.py) to share its arbiter lock.
- 3 s after the device starts: bring-up, then a 0.5 s 750 Hz tone at
  -12 dBFS, with the DMA position read twice (does the DMA run?). Kernel log
  lines start "MSMAudio hw:".

### Run H1 (2026-12-19): no tone; the bring-up's log lines were lost

The Codec device ran at 48 kHz without complaint (set rate 0xbb80, start
IO, 153 ring wraps), but every status line read "DMA at -1": the hardware
never became ready, and every early line ("output ring at", "MSMAudio hw:")
had rolled out of the kernel log before surniamon saved it (the syslog
starts later too). hw.c now keeps the bring-up's result (stage reached,
failing GCC register, codec revision, SPMI errors, speaker registers, the
tone's DMA positions) and the Codec repeats it, with the ring's physical
address and segment length, in its 30/90/180 s status lines.

### Run H1b (2026-12-19): the ring was not contiguous

    MSMAudio hw: ring 00000000+1000, stage 0

getPhysicalSegment gave address 0 and one page: an IOBufferMemoryDescriptor
with kIOMemoryKernelUserShared is pageable even from inTaskWithPhysicalMask,
so the hardware thread never started. The output ring is now
IOMallocContiguous memory (wired, contiguous, its physical address
returned), given to the HAL as IOMemoryDescriptor::withPhysicalAddress and
mapped write-combined; the kernel's cached view is flushed after it writes.

### Run H1c (2026-12-19): LPASS works; codec writes were blocked by our whitelist

    MSMAudio hw: clocks on; digital codec RX_I2S 33 PDM 03 RX3 conn 23
    MSMAudio hw: PM8916 codec rev 1 subtype 1
    MSMAudio hw: SPMI write f0db = 01 failed (-7)    (and 30 more)
    MSMAudio hw: ring b042c000+8000, stage 4, ..., spk 691e83

The contiguous ring worked, every GCC clock came up, and the CPU reads and
writes the LPASS digital codec (no XPU fault). The PM8916 codec answers
reads, but -7 is SPMI_EBLOCKED: shim/src/spmi.c's write whitelist. It now
also allows the codec's two peripherals whole (USID 1, 0xf0 and 0xf1:
codec functions only, no regulators); every other PMIC write stays on the
per-register list.

### Run H1d (2026-12-19): THE SPEAKER WORKS (boot tone); iOS sounds silent

    MSMAudio hw: speaker efff83, 0 SPMI errors
    MSMAudio hw: test tone played; DMA position 1952 then 32416 (ring 32768 bytes at b042c000)

The 750 Hz boot tone was heard: ring -> LPAIF DMA -> MI2S -> digital codec
-> PDM -> PM8916 -> class-D -> speaker all work, driven from the CPU.
iOS's IO then ran on the hardware (DMA position moving, 222 wraps), but the
sounds tried (lock, keyboard clicks, ringtone preview) were silent. Those are
all ringer-category sounds, which iOS mutes if it believes the Ring/Silent
switch is on silent (surnia has no such switch; no ringer driver). To tell
"HAL writes silence" from "HAL's sound does not reach the ring", the Codec
now scans the output ring twice a second during IO and reports the peak
sample and how many scans found sound (status lines now at 30, 90, 180,
300, 420, 600 s). Test with an alarm (Clock timer), which plays on silent.

### Run H1e (2026-12-19, twice): UI froze; the card was full

Not audio: the kernel and the audio status lines ran normally to 180 s.
syslog: SpringBoard "No space left on device", tccd crashing and installd
exiting 255 in a loop. The card's single 555 MB root volume had filled with
crash reports that sd_update.sh moved to *.surnia-seen folders on the card
(locationd crashes every ~3 s, and with the report limit no longer reached
each crash is saved). sd_update.sh now archives reports on the Mac
(out/crash-archive/<time>), deletes them and the old .surnia-seen folders
from the card, and records the card's free space before and after.

### Run H1e retry (2026-12-19): IO ran, the ring stayed all zero

    MSMAudio Codec: 300s: 42 calls, 1 IO starts, 268 ring wraps, running 0, DMA at 28272, peak 0 in 0 scans

Settings sound previews, keyboard clicks and lock/unlock: one IO start of
about 2 minutes, the DMA playing the ring, but every scan read silence.
Either the HAL writes zeros (sounds muted upstream: ringer/silent state) or
its writes never reach the ring's physical pages. start IO now fills the
ring with a one-LSB marker, and the status lines count samples no longer
equal to it ("N of 16384 samples written"): 0 means the HAL's writes do not
land, near 16384 with peak 0 means it writes silence.
Card: 7 MB free before clearing crash reports, 9 MB after; sd_update.sh now
lists the largest folders in card-state.txt.

### Run H1f (2026-12-19): a very loud tone that never stopped

Shortly after iOS came up, IO started and the speaker played a loud,
high-pitched tone until power-off; the logs stop just after "start IO" (the
system or at least its logging stopped). Two faults of the driver:

- The LPAIF DMA loops the ring forever by itself. When the HAL stopped
  writing (stalled or hung) without stopping IO, its last 170 ms looped.
  Now an eraser in the clock thread overwrites what the DMA has just played
  (with the inaudible marker), every 20 ms: a stalled HAL goes silent.
- The volume controls were stored but drove nothing, while the HAL writes
  full scale and leaves volume to the hardware. Master + Speaker volume and
  the master/speaker mutes now set the RX3 digital gain and mute, under a
  fixed -12 dB cap.

Left: a hang of the kernel itself would still loop the ring (nothing runs
to erase it); no hardware timer stops LPAIF.

### Run H1g (2026-12-19): silent, and the hardware was muted

    MSMAudio Codec: 300s: 88 calls, 4 IO starts, 322 ring wraps, running 1, ..., 0 of 16384 samples written
    MSMAudio hw: ..., gain 0 dB muted

No stuck sound (the eraser). But during IO the codec was muted (output
element 0's or 4's mute set; the per-call log had stopped by then), and the
gain read 0 dB: a volume value outside 0..60 had lifted the -12 dB cap. "0
samples written" is not evidence: the kernel read the ring through its
cached view, which the HAL's write-combined writes bypass (H1f's loud tone
showed the HAL's data does reach the ring).

Changes: the kernel uses its own write-combined mapping of the ring for the
marker, eraser and scans (and plays nothing if that mapping fails); each
volume is clamped to its range and the sum to the cap; mute follows the
speaker element only (element 0's is logged, not applied); every
volume/mute set is logged, and the status lines show the values.

### Run H1h (2026-12-19): every control value was setValue's address

    MSMAudio Codec: volume master 2149769777 speaker 2149769777, mute master 0 speaker 2149769777

2149769777 = 0x8022e231 = OSNumber::setValue. Apple's ARMv7 ABI passes a
64-bit argument in the next free registers (r1:r2 after `this`); GCC's
AAPCS skips to an even pair (r2:r3). setValue(this, uint64_t) read r1, which
held its own address. So every control the HAL set (volumes, mutes) stored
garbage, and the speaker mute read "on". kern.h now declares setValue with
the halves as two words (the display kext's backlight property used it
too); every other import has its 64-bit arguments at r0 or r2, where the
two ABIs agree. With real values the HAL set master volume 1 of 60, so the
gain now follows the speaker volume only, under the cap, until it is known
which control tracks the volume buttons.

### Run H1i (2026-12-19): controls right, a quieter tone, the system froze at unlock

    MSMAudio Codec: volume master 1 speaker 60, mute master 0 speaker 0
    ... gain -12 dB
    MSMAudio Codec: set rate 0 bb80        (the last line saved)

The controls now hold real values. At unlock (the first IO with the speaker
unmuted), a high-pitched tone played and everything stopped: surniamon's
last round is at 99 s, the kernel log ends before "start IO". Both freezes
(H1f, H1i) are runs where the output was not muted; the runs that were
muted (H1g, H1h, and H1d/H1e, whose controls were garbage too) ran IO for
minutes. Suspect: the HAL's real-time IO thread spinning on the one active
CPU (core 1 does not start), starving everything, including the eraser, so
the ring loops (the tone). Not proven.

Changes: the clock/eraser thread is time-constraint (20 ms period, 2 ms of
work), so it keeps running beside a real-time HAL thread and keeps the ring
silent; it logs "MSMAudio io <t>s: calls, DMA, written, peak" every 2 s of
IO, which the shim's post-mortem recovers after a power-key warm reset if
user space stalls. The cap is now -18 dB.

### Run H1j (2026-12-19): the same freeze and tone, louder, despite the real-time eraser

The log ends at "set rate" again (surniamon's last round 151 s). The
real-time eraser did not stop the tone, and it was loud at -18 dB: the CPU
as a whole stopped, and the tone does not come through the digital gain.
The runs line up with the ring's fill value, not with what the HAL did:

| runs | ring filled with | speaker | result |
|---|---|---|---|
| H1d, H1e (x2) | 0 | unmuted | IO for minutes, no freeze |
| H1g, H1h | 1 (marker) | muted | IO for minutes, no freeze |
| H1f, H1i, H1j | 1 (marker) | unmuted | freeze + loud tone at the first IO |

H1e and H1f had the same garbage controls (the HAL behaved the same); the
only change between them was the marker. So the marker is 0 again. A
constant offset into the PM8916 speaker path (DC into the class-D) is the
suspect; the electrical mechanism is not known.

Correction (the user, after H1j): the phone did not freeze. It unlocked and
reached the home screen with the tone playing; the logs end early only
because the phone was turned off before surniamon's next save (about once a
minute). So with the system running, the eraser kept the ring at the marker
and the digital gain was in effect, yet the tone played loud: it comes from
the codec/speaker path reacting to the constant input, not from ring data.
That fits the marker (DC) explanation; the fill is 0 again (d1cca8e).

### Run H1k (2026-12-19): no tone (marker 0); the HAL never confirmed the sample rate

The speaker volume follows the volume buttons (45..60; master stays 1).
IO ran twice, the ring stayed zero (uncached scans). syslog:

    SynchronizePropertyData(): timed out waiting 2000 milliseconds for property data to be set for property [nsrt/glob...]
    SetSampleRateSynchronously(): Error 'what' setting sample rate to 48000.000000 Hz on HAL device 40 with UID "Codec"
    <SystemSoundServer> audio device's sample rate is 0; forcing to 44100
    AQMEIO_Base::DoStartIO: timeout
    CA_UISoundClient::StartPlaying: AddRunningClient failed (status = -66681)

So no sound was ever mixed: the HAL sets the nominal rate, then waits for
its listeners, which only a notification from the driver fires. From
10B329: IOAudio2Device slot 213 sends one IOAudio2Notification by Mach
message (word 0 = its r2, 1 = r1, 2 = r3, 3-7 = stack); CoreAudio's
HAL_IOA2PhysicalDevice::ConnectionNotificationPortCallBack reads 32-byte
entries, object ID 0 = the device, and _HandleDeviceNotification switches on
the type: 'prop' (selector, scope, element: fires that property's
listeners), 'conf' (re-read the configuration), 'goin' (running), 'halt'.
set rate now accepts 48 kHz only and sends ('prop', 0, 'nsrt', 'glob', 0).

### Run H1l (2026-12-19): the same timeout; the HAL reads the rate from "sample rate"

The 'prop' nsrt notification did not help: syslog still has the 2 s
timeout and "audio device's sample rate is 0". The rate is read, not just
notified: HAL_IOA2PhysicalDevice::_GetDevicePropertyData answers 'nsrt'
with GetFixed64RegistryProperty(service, "sample rate") (the CFString at
0x394afc20 in the 10B329 cache), a device-level registry key that MSMAudio
never set (the rate was only inside the stream formats). So it read 0 and
never matched 48000. MSMAudio now sets "sample rate" = 48000 << 32 on the
device; the notification stays.

### Run H1m (2026-12-19): iOS SOUND PLAYS, choppy and distorted

With the device "sample rate" published, the rate set succeeds and the HAL
mixes: ring peaks up to 19219 (about -5 dBFS), heard through the speaker.
But the HAL kept only about 1304 samples (650 frames, 14 ms) written ahead
of the DMA. Its device safety offset and latency are read from the device
keys "output safety offset" / "output latency" (and input ones; UInt32,
from _GetDevicePropertyData, 'saft'/'ltnc'), which MSMAudio did not set:
0. On the one slow CPU the HAL's writes then often land after the DMA has
passed, and the eraser clears them unplayed. MSMAudio now publishes a
safety offset of 2048 frames (a quarter ring, 43 ms) and latency 0.

### Run H1n (2026-12-19): still choppy

The safety offset changed nothing visible (written ahead still ~1280
samples). The DMA offsets every "2 s" moved by -4256, -5088, +2896 bytes,
where 2.000 s at 48 kHz is -9216 (mod ring): the ticks are approximate, but
if the hardware does not play at exactly 48 kHz, the computed timestamps
drift from it and the HAL writes in the wrong place. Now the timestamps
come from the DMA itself (its read offset every 20 ms, ring boundaries
interpolated in host time), and each IO line gives the DMA's measured rate
in Hz, since the last line and overall.

### Run H1o (2026-12-19): the DMA plays at exactly 48 kHz; still choppy

    MSMAudio io 8077ms: ..., 47999 Hz (48001 Hz overall), written 1262, peak 2141

Measured against mach time, the DMA reads 48000 +-2 Hz: the clocks are
right, and the timestamps (now from the DMA) are not the problem. The HAL
never set another format (16-bit stereo as published). "written" counts
non-zero samples, not how far ahead the HAL is, so it is replaced by the
lead: right after the eraser, every 100 ms, the farthest ahead of the DMA
that the HAL's data reaches; the IO lines give its min..max during sound.
One line dumps 24 samples just ahead of the DMA, to see whether the
waveform is clean. The advertised IO buffer is 1024 frames (was 512), for
more slack per HAL cycle on the slow CPU.

### Run H1p (2026-12-19): still choppy; paused here

    MSMAudio ring: 74 77 65 54 -806 -1666 -560 1432 2212 1077 -180 -326 262 791 757 496 ...
    MSMAudio io 2030ms: ..., 47999 Hz, lead 0..3843 frames, peak 9033

The waveform the HAL writes looks like clean audio (no format garbage).
Its lead reaches 3131-3843 frames, about safety offset (2048) + IO buffer
(1024): both settings are honoured. But the minimum lead during sound is 0:
at times the HAL's data does not reach past the DMA, i.e. it misses its
deadline (or a sound's tail ends; the metric does not tell these apart).
Most likely the HAL's IO thread is late on the one slow CPU. Next, when
audio resumes: count underruns exactly (e.g. the DMA reaching a span the
HAL has not written since the last wrap), see what holds the CPU (SMP core
1, CPU clock, the real-time eraser's 100 ms full-ring scans), and try a
larger IO buffer / safety offset.
Paused 2026-12-19 at the user's request.

### Audio resumed (2026-12-22): counting the gaps

"Lead" could not tell a missed deadline from a sound's end. The eraser now reads each 64
bytes the DMA has just played and logs, every 2 s of IO, "MSMAudio gaps": silences
under 5, 25 and 100 ms with sound on both sides, the longest, the pieces that arrived
just behind the DMA (iOS late; none with gaps means it skipped its turn), and the
eraser's own longest round. Not yet run.

## 2026-12-23: the ring was never uncached

Two explanations of mine were wrong. "The eraser wipes new sound": its number (7167, then
15359, 14400 frames ahead) was data behind the DMA. "Threads run up to 59 ms late in iOS": the
clock thread sleeps 20.0 ms every time; the other 20 ms were its own IOLog lines, every 2 s,
drawn on the console. With 510 MB for iOS and a 6144-frame safety offset the sound was "still
just as busted" (user), with 0 gaps counted and up to 203 late pieces of 64 bytes.

64 bytes is a cache line. This kernel's pmap_enter goes by the page's own attribute for RAM that
belongs to iOS and ignores the mode the mapping asks for (patches/hooks/poolmap.s describes the
same rule from the other side). So the HAL's "write-combined" view and ours, which the
eraser and the gap counter use, were both cached: the DMA read what the cache had let go
of, and the counter read the cache and saw no gaps. (A real defect, but not what the user
heard: with it fixed the sound was the same. The next section has the cause.)

The ring is now the last 64 KB of the graphics pool's RAM (0x9fff0000), where mappings are
write-combined. At start "SOUND:" in ramoops says how much of what is written through
the ring's view has not reached RAM, read back through a device mapping. On the
phone (LAT build): old ring 2112 of 16384 words not in RAM, new ring 0. Not yet heard.
The clock thread writes its lines straight to ramoops now, not through IOLog.

## 2026-12-23: the cause of the choppy sound: "io buffer frame size" is the ring's size

Measured instead of guessed, in two halves:

- **Hardware.** Stock Android's registers, read while it played a ringtone, against ours:
  the clocks were the same; the amplifier's boost was off in ours, and RX1 + RX2 fed the
  speaker instead of RX1 alone. hw_style(1) now sets Android's values. No difference to the
  user's ear. (`make LAT=4`, msmsd=0: a known tune through the ring without iOS.)
- **iOS.** `make SNDREC=1` records what the DMA is given and where in the ring iOS wrote each
  20 ms; tools/sndrec.py makes a WAV and a list of it. The recording had 1280 frames of
  sound, then 15104 of silence, again and again: iOS wrote only frames 0..1407 of 16384.

CoreAudio: HAL_IOA2PhysicalDevice::_WriteToStream (0x30e9d920) copies to
`ring + (sample time % this[0x94]) * bytes per frame`, and the constructor (0x30e82436) loads
this[0x94] from the device key "io buffer frame size". So the key is the length of the whole
ring. We published 1024 (512 before H1o) as if it were one write. One write is chosen by the
HAL: at most min(4096, 3/8 of that key): 384 frames then, as in the recording, 4096 now.

Fixed: the key is RING_FRAMES. The 6144-frame safety offset was chosen from the wrong
evidence and can probably go down (less delay) once a recording shows the real margin.
Not yet heard.

### The run after that: not choppy any more, still distorted

The user's verdict on out/surnia-rec3.img: "no longer choppy but it is still distorted". The
first recording's pieces are clean waveforms, broken only at their edges, so what iOS mixes
is good, and the rest is on the speaker's side.

What the register comparison had left out: LPASS's own routing at 0x07702000 ("mic-iomux") and
0x07702004 ("spkr-iomux"). Bits 17:16 of the second select the codec's frame sync for primary
MI2S; Linux (apq8016_sbc.c) sets them for this port, stock Android has 00220002 / 00010002, and
hw.c had never touched them. Now it sets Android's values, and the codec's other values from
Android are part of the bring-up. The IO lines count how often the DMA ran dry.
Untested. `make LAT=4` plays the tune with the old routing (plays 1, 3, 5) and Android's
(2, 4, 6), so one listen tells whether this is it.

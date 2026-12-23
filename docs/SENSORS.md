# Sensors and vibrator (kext/msmio)

Status 2026-12-23, first run on the phone: accelerometer (1024 units per g, no
SPI or CRC errors), vibrator, headphones and both camera IDs work. The light
sensor gave 94 to 147 lux. Proximity was not tried. The microphone delivered
samples but iOS refused it.

Second run: the light sensor works (0 to 33000 lux followed the hand and the
lamp). The microphone records, but 18 dB too low: raised. Proximity was never
switched on: `Placement` was missing from the service, because the base class's
handleStart publishes it and ran before the driver knew which sensor it was.
Fixed, not run yet.

Third run: the speaker's loudness is good; iOS shows the headphones and their
volume works.

`org.surnia.driver.MSMIO` is the third kext. It takes AppleVXE380's slot
(0x80c42000, 0x6f000 bytes).

## The hub (hub.c, hubcore.c)

Motorola's STM32L0 owns the accelerometer, the light/proximity sensor and the
headset detection. It sits on BLSP1 QUP3 (SPI mode 0, 3.84 MHz here).

| GPIO | use |
|---|---|
| 8, 9, 10, 11 | data out, data in, select (driven by hand), clock |
| 115 / 113 | interrupt / wake interrupt (rising edges, polled from the TLMM latch) |
| 120, 121 | reset (active low), BSLEN (stays 0: its own program) |
| 4, 38 | ready for a message, last message was good |
| 110 | keep awake |

Messages are 96 bytes both ways, byte pairs swapped, then a CRC-16 (0x1021,
from 0) over the swapped bytes. A read is two transfers. We never write the
hub's firmware.

The units per g are not in Motorola's kernel source, so the driver finds them
from a phone at rest (nearest power of two). iOS's axes are Android's negated.

## The iOS side (sens.c)

Three `MSMSensor` services, subclass of AppleEmbeddedHIDEventService, usage
page 0xff00: 3 accelerometer, 4 light, 8 proximity (Placement must be 1, "near"
is bit 6 of the mask). iOS turns them on with `ReportInterval` (us, 0 = off).
The light sensor is always on at 500 ms.

### Sensor Test (gpu/test/sensortest.c, `make sensortest`)

A Home Screen app for the light and proximity sensors; `sd_update.sh` installs
it from out/apps. For each sensor it shows the driver's reading (`msm-lux`,
`msm-near`, `msm-near-count` on the MSMSensor services) and what iOS makes of it
(screen brightness, `proximityState`). It turns proximity on, vibrates at each
"near" and counts them, as iOS darkens the screen meanwhile. Log:
/private/var/mobile/Documents/surnia-sensortest.txt.

## The vibrator (vib.c, vibcore.c)

CoreMedia looks for a service named "vibrator" and sets
`hertz_millisecs = [how, ms, ...]` and `repeat`; `how` is
`{intensity: 16.16}`, a number or a boolean. The number 0 stops it. The motor
gets 1.8 V, or 2.8 V for pulses up to 100 ms, and always stops after 120 s.

## First run: what to read in the log

- `msmhub: after reset: wake line came (N ms)`, then `running`. "never came"
  or "no init complete" prints the error counts: not ready = pins, zero = data
  line or clock, CRC = clock edge.
- `msmhub: accelerometer: N units per g`, `light N lux`, `proximity N`.
- `msmvib: N steps ...` for each of the first vibrations.

## The microphone (mic.c)

First run: the capture DMA ran, but every recording failed at once. VirtualAudio
threw "Routing database specified a maximum decibel volume above
ioVolumeControl's maximum hardware range" and gave up every route with a
microphone: N94's tables ask for gains up to about +20 dB, and our input volume
ended at 0 dB. It now goes from -60 to +60 dB. iOS asks for 8 dB when it
records; mic.c turns that into the ADC at step 7 (as stock Android) and +5 dB
digitally (range -12..+20 dB).


It lives here because the audio kext is full. The audio kext calls `mic_hook`
when sound I/O starts and stops; mic.c runs the capture DMA (LPAIF 0xB000,
tertiary MI2S at 0x3000) into the "Codec" device's input ring, and powers the
main mic (AMIC1, external bias from L13, ADC1).

- The ring is uncached: 64 KB at 0x9ffe0000, just before the sound ring. The
  graphics pool is 64 KB smaller for it.
- The mic is on whenever sound I/O runs, not only while recording: the driver
  is not told which stream iOS uses. It goes off 1 s after I/O stops.
- Log: `msmmic: ready`, then `start N: DMA at +X, 100 ms later +Y; left a..b,
  right c..d`. Y = X: the port has no clock. All 0: the codec path is closed.
  Left and right should be equal, and larger when somebody talks.

## Headphones (jack.c)

On this board (Styx, 0x46/0x8300: dt13 of the stock table) the sensor hub
watches the jack; the FSA8500 switch of other Motorolas is disabled in the
device tree. While the hub reports a plug, the PM8916 headphone amplifiers play
(left RX1, right RX2) and the speaker's is off. iOS is
told: the "Codec" device has a toggle of
class 'jack' (output, element 0) and a volume on element 1, from which
VirtualAudio makes its headphone port, and `audio_jack` sends CoreAudio the
message ('cval', control ID, value) at each change. The level then follows the
headphones' own volume.
Headset buttons and the headset's microphone are not done.

Log: `msmhub: headset state NN`, then `msmjack: sound on the headphones`.

## Which device tree

The stock boot image has 26 trees for three phones. **Only dt13 is this phone**
("Styx", msm-id 206, board-id 0x46/0x8300, docs/MILESTONE-1.md). dt21 to dt25
are the Moto X Play's; dt08-10 and dt15-20 the Moto G's.

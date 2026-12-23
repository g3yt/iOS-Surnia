# Modem: mobile network, calls, GPS

The modem is a processor of its own inside the MSM8916 (a Hexagon) with 85 MB of
memory at 0x86800000, apart from everything iOS uses. GPS runs on it too.

**State (2026-12-23): step 1 is written and has never run on the phone.** The start
code ran in an emulator with the real firmware (`tests/emu_modem.py`), and the
messages against a stand-in (`tests/host/test_ipccore.c`).

## Step 1: start it and ask questions

- `tools/modemfw.py NON-HLOS.bin fw/modem` takes the firmware out of the stock
  package. `make bootimg ... MODEM=fw/modem` appends it to the boot image (63 MB).
  Without `MODEM` nothing below happens.
- **Shim** (`shim/src/modem.c`): TrustZone takes the modem out of reset, its boot
  ROM runs `mba.mbn`, which checks the signature of `modem.mdt` and the segments.
  On screen: `modem: running (0) after N ms`. If a step fails, the modem goes back
  into reset and iOS starts as usual.
- **Kernel** (`kext/msmio/modem.c`, `ipccore.c`): opens the channel `IPCRTR` and
  answers the modem's requests for its settings (rmtfs, QMI service 14).
- **Settings:** the partitions modemst1, modemst2, fsc and fsg hold the IMEI and the
  radio's calibration. The port **never touches the originals**: it works on
  copies on the card. `tools/android/modemst.py` makes them, with the phone in
  Android with root; `sd_update.sh` puts them on the card. They are private: not
  in the repository, not in logs. Without them the modem should start, but
  probably without a network.
- Log (`msmmdm:`): the list of services, SIM state, registration, signal, number of
  satellites (5 minutes of searching, then GPS off). Never the phone's or SIM's
  numbers, the operator, the cell or the position.

## Step 2: iOS sees the network

CommCenter talks QMI to the 4S's modem (Qualcomm MDM6610), the protocol this modem
speaks as well. In the 4S the messages go over USB (AppleBasebandPDP), wrapped
in QMUX. Ours needs a kernel driver that offers CommCenter the same interface and
passes messages on to the IPC router. Not yet looked into: what the interface looks
like, which messages CommCenter sends that this modem does not know, and its checks
of the modem's firmware and the activation.

## Step 3: calls and data

- Calls: the voice is carried between the modem and the sound hardware by the
  audio side of the same processor (APR over SMD: CVD/CVP/CVS). Needs the earpiece too.
- Data: a network interface over BAM-DMUX.

## Step 4: GPS in iOS

locationd's GPS code expects the 4S's modem as well; positions from QMI service 16
(LOC) have to reach it, or a location provider of our own.

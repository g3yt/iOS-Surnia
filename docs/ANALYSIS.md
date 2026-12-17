# iOS 6 on the Moto E 2015 LTE (surnia): hardware analysis and plan

Written 2026-12-13 at the start of the port. Everything marked *verified* was
checked against a primary source that day. Everything else is a plan, not a
result. Nothing here has run on a phone yet.

## 1. What the reference projects actually are

I read each repository before relying on it. The brief described them only
loosely, and the differences matter for a 32-bit iOS 6 port.

| Project | What it is (from its own README) | What surnia takes from it |
|---|---|---|
| **Maziek123/ios-xnu-combo** | iOS 12.5.7 (arm64, iPhone 6 Plus userland) on the OnePlus 2, **MSM8994**. Qualcomm LK → bare-metal shim → XNU built from source (`xnu-4903`), HFS+ root on eMMC, SpringBoard, Adreno 430 via Mesa. Logs over ramoops and USB CDC. | The Qualcomm boot path (LK boot.img with the stock DTBs, shim, `fastboot boot` only, IMEM restart cookie, PS_HOLD reset), the **sdhci-msm** eMMC driver (same IP block as on 8916), the **Synaptics RMI4** touch handling, the MDP5 framebuffer approach, the test-round discipline. |
| **oosexgang/hakios-xnu-kernel** | XNU 12377 (Darwin 26/27, arm64) on Snapdragon 780G phones and QEMU. Own loader, drivers, AMFI replacement, Mesa/freedreno GPU stack. | Porting methodology and checklists. Its code targets arm64 Darwin 26, so very little carries over to 32-bit iOS 6. |
| **Garysss123/xnu-hd2** | XNU sources with HTC HD2 (QSD8250, ARMv7) board support, derived from the HTC-Leo-Revival tree. Its README says the tree was audited statically only: *"it does not establish that the tree compiles, boots, or runs on hardware"*. | ARMv7 Qualcomm reference code (SDCC, MDP, interrupt/timer setup) to read. Not a base to build on. |
| **akshaynexus/OneiOS** | iOS 27 next to One UI on a rooted Galaxy S24 Ultra (hosted, switched from Android). | Little: a different (hosted, arm64) model. |
| **square3ang/m0xnu** | **Stock 32-bit iOS 9.3.5 kernelcache (iPhone4,1)** patched at build time plus a bare-metal hardware shim, on an Exynos 4412 (Cortex-A9). SpringBoard, Mali-400 through a Mesa Lima OpenGL ES driver bundle. | **The kernel strategy** (§4): patch Apple's ARMv7 kernelcache, inject a shim, generate the device tree and boot_args, ad-hoc code signing and trust caches, and an OpenGL ES driver bundle backed by Mesa. |

The important point is that **no reference runs a 32-bit kernel on Qualcomm**.
The OnePlus 2 port is the Qualcomm template, but it is arm64 and built from
XNU source. m0xnu is the 32-bit template, but it is Exynos. surnia combines
the two.

## 2. Verified hardware facts (MSM8916 / surnia)

Sources: mainline Linux `arch/arm64/boot/dts/qcom/msm8916.dtsi`, `pm8916.dtsi`,
`msm8916-motorola-surnia.dts`, `msm8916-motorola-common.dtsi`, and the drivers
`spmi-pmic-arb.c`, `pm8941-pwrkey.c`, `pm8xxx-vibrator.c`, `pinctrl-msm8916.c`,
`gcc-msm8916.c` and `mdp5_cfg.c` / `mdp5.xml`. Where mainline does not describe
a block, the source is downstream LK/3.10 (marked *downstream*).

| Block | Address / fact | Used in M1 |
|---|---|---|
| DRAM | 1 GiB at `0x80000000`; LK rewrites `/memory` from SMEM | memory map |
| Carve-outs | tz-apps `0x86000000`, smem `0x86300000`, hyp `0x86400000`, tz `0x86500000`, mpss `0x86800000` (+`0x5500000` on Motorola) | memory map |
| PS_HOLD | `0x004AB000` | reboot |
| IMEM restart reason | `0x0860065C`: `0x77665500` fastboot, `0x77665502` recovery (*downstream LK*) | reboot target |
| APSS watchdog | `0x0B017000` (*downstream*) | disabled at entry |
| GIC | QGIC2 (GIC-400 class): distributor `0x0B000000`, CPU interface `0x0B002000` | M3 |
| Timer | ARM generic timer, 19.2 MHz; MMIO frames at `0x0B020000` | M1 delays, M3 tick |
| MDSS / MDP5 v1.6 | MDP `0x01A01000`; pipes VIG0 `+0x4000`, RGB0 `+0x14000`, RGB1 `+0x16000`, DMA0 `+0x24000`; CTL0 `+0x1000`; INTF1 `+0x6A800`; DSI `0x01A98000` | M1 |
| MDSS clocks | GCC AHB/AXI/MDP branches at `0x0184D07C/080/088`, bit 31 = off | M1 safety gate |
| eMMC | SDHC1 `0x07824900` (SDHCI) + `0x07824000` (vendor core): **sdhci-msm, same IP as the OnePlus 2's `0xf9824900`** | M4 |
| microSD | SDHC2 `0x07864900`, card detect GPIO 25 | M4 (root fs, log sink) |
| Debug UART | BLSP1 **UART1** `0x078AF000` is the console on Motorola 8916 (not UART2) | not used: no UART |
| Touch | Synaptics RMI4 at I2C `0x20` on BLSP I2C2 (`0x078B6000`), IRQ GPIO 21 | M5 |
| Keys | Vol+ = GPIO 107 (active low); Vol− = PM8916 RESIN; Power = KPDPWR | M1 |
| PMIC | PM8916 over SPMI arbiter v2 (core `0x0200F000`, chnls `0x02400000`, obsrvr `0x02C00000`, cnfg `0x0200A000`, EE 0). PON at USID0 `0x800`, vibrator at USID1 `0xC000` | M1 |
| USB | ChipIdea HS controller `0x078D9000` (not DWC3 like the OnePlus 2, not DWC2 like m0xnu) | later: USB log |
| GPU | Adreno 306 (`0x01C00000`, a3xx family), behind an IOMMU at `0x01F08000` | M6 |
| CPU | 4× Cortex-A53, **ARMv8-A running AArch32**. The stock 32-bit Android kernel runs at EL1 (SVC) under Qualcomm's EL2/EL3 firmware | all |
| Panel | 540×960 MIPI DSI; **no panel node in mainline** for surnia, so the shim reads what LK programmed instead of assuming a panel | M1 |

## 3. Hardware differences that matter

| | OnePlus 2 (MSM8994) | Galaxy S3 (Exynos 4412) | HD2 (QSD8250) | **surnia (MSM8916)** |
|---|---|---|---|---|
| Kernel ISA | arm64 | ARMv7 (Cortex-A9) | ARMv7 (Scorpion) | **ARMv7 code on Cortex-A53 AArch32** |
| Boot | LK, boot.img + DTB | U-Boot (FIT) | HaRET/MAGLDR | **LK, boot.img + QCDT** |
| IRQ controller | GICv2 | GICv1 → shimmed to AIC | VIC-like | **GICv2** |
| Timer | generic timer | Exynos MCT | GPT/DGT | **generic timer** |
| Display | MDP5 cmd-mode | FIMD + DSIM | MDP (old) | **MDP5 v1.6 (mode read at runtime)** |
| Storage | sdhci-msm | dw_mmc | SDCC | **sdhci-msm** |
| Touch | RMI4 (S3320) | MMS114 | Type2A | **RMI4** |
| GPU | Adreno 430 (a4xx) | Mali-400 | — | **Adreno 306 (a3xx)** |
| Debug | ramoops, USB CDC | fastboot RAM dump | — | **screen, plog, vibrator (no UART)** |

Things that are new to this port and that no reference has solved:

1. **An ARMv7 iOS kernel on a Cortex-A53 in AArch32.** m0xnu runs Apple's
   Cortex-A9 kernel on a Cortex-A9, so it never met these issues:
   - Cortex-A9 implementation-defined CP15 accesses (c15, power/diagnostic
     registers) are UNDEFINED or trapped on A53.
   - Writes to ACTLR may be trapped by EL2/EL3 or ignored.
   - SWP/SWPB do not exist in ARMv8 AArch32.
   - CP15 barrier operations need SCTLR.CP15BEN (the shim already sets it).
   - Cache maintenance written for the A9's L1 plus an outer cache must cover
     the A53's integrated L2.

   Plan (M2/M3): scan the decrypted kernelcache for MCR/MRC to c15, ACTLR and
   SWP, and patch them. Keep an undefined-instruction handler in the shim that
   names the PC and opcode (M1 already reports undefined instructions on
   screen).
2. **A GICv2 under a kernel that expects Apple's interrupt controller.**
   This is the problem m0xnu solved for GICv1. GICv2 differs mainly in
   EOI/deactivate and the CPU interface layout.
3. **1 GiB with carve-outs.** XNU's 32-bit boot_args take one contiguous
   `[physBase, physBase+memSize)`. The modem and TZ carve-outs sit in the
   middle of DRAM, so the largest free block is about 820 MiB above the modem
   region. The shim computes this block at runtime from LK's tree and prints
   it ("free …"). That is more than iOS 6 ever had (512 MiB on the iPhone 4S).
4. **No UART** (the owner has none and will not buy one). The log channels
   are, in order of availability:
   - **(a) Screen console.** M1.
   - **(b) Persistent RAM log ("plog").** 1 MiB at `0xBFF00000`, two slots,
     survives the shim's warm reset, and the next boot shows it. M1.
   - **(c) PMIC vibrator.** Status codes before any display exists. M1.
   - **(d) Raw log region on the microSD card.** Readable on the Mac with
     `dd`, so it survives hard resets and needs no screen. Comes with the SD
     driver in M4.
   - **(e) USB CDC-ACM on the ChipIdea controller.** Later.
5. **Screen geometry.** The iOS 6 iPhone 4/4S framebuffer is 640×960; surnia
   is 540×960. Plan: render at 640×960 and let an MDP pipe scale it on the way
   out. Either 640→540 horizontally (fills the panel, 16% squeeze) or
   aspect-correct 540×810 letterboxed. The VIG pipe has the full scaler;
   whether the RGB pipe's scaler suffices on MDP5 v1.6 must be checked first.
   Scaling costs no CPU, unlike the OnePlus 2's software downsampler.
6. **GPU.** iOS 6 CoreAnimation draws through OpenGL ES (Metal arrived in
   iOS 8), which is m0xnu's model: an OpenGL ES driver bundle backed by Mesa.
   Mesa's freedreno driver supports the a3xx family. The DragonBoard 410c is
   an MSM8916 board, and the Adreno 306 is a freedreno target. Software
   rendering comes first; freedreno comes in M6.

## 4. Kernel strategy: patch the stock iOS 6 kernelcache (the m0xnu pattern)

Apple released XNU source for this era (xnu-2050/2107, Darwin 12/13) **without
the ARM parts**. iOS 6's userland needs closed kexts that exist only as
binaries in the kernelcache:

- the IOMobileFramebuffer family
- IOSurface
- AppleMobileFileIntegrity
- Sandbox
- AppleKeyStore
- the iOS IOHIDFamily

Building XNU from source therefore means re-creating all of these, and the
one source-based 32-bit Qualcomm tree (xnu-hd2) is not known to boot.
m0xnu shows the other route working on ARMv7 all the way to SpringBoard: keep
Apple's kernelcache and kexts, patch what touches hardware, and add a shim
that implements the hardware for them.

**Kernelcache choice:** iOS 6.1.3 (10B329) for **iPhone4,1 (n94ap, A5,
Cortex-A9)**, the same device family m0xnu patches (for iOS 9.3.5). Its
platform code is the closest to what m0xnu's `mkxnu.py` already handles.
The decryption keys must be checked on The Apple Wiki. If they are not
published for 10B329, iPhone3,1 (A4) builds are the fallback: all A4
firmware is decryptable through the limera1n bootrom exploit. You supply the
IPSW; nothing of Apple's is committed here.

## 5. Milestones

Each milestone has an exit criterion you can see on the phone.

| | Milestone | Exit criterion |
|---|---|---|
| **M1** | **Boot shim.** LK → shim; take over the CPU; parse LK's device tree; find the continuous-splash scanout from the MDP registers; calibration pattern plus console; persistent log; keys; vibrator; fault reporting. | A photo of the screen showing the calibration band and the DTB/MDP/memory report, and after a Vol+ reboot and a second boot, the previous boot's log. **Code is written and host-tested; not yet run on the phone.** |
| M2 | **XNU loader.** Kernelcache and device-tree template in the payload; Mach-O segment loading; Apple device tree built from the n94ap template plus surnia's memory and framebuffer; 32-bit `boot_args`; kernel `kprintf` routed into the plog and the screen. | "Darwin Kernel Version 13…" on the screen. |
| M3 | **Platform patches.** GICv2 behind the AIC interface; generic-timer tick; A9→A53 instruction patches; single CPU. | The kernel reaches IOKit matching and waits for a root device. |
| M4 | **Storage.** sdhci-msm (OnePlus 2 driver pattern), microSD first (an HFS+ root there cannot damage the phone's partitions), then eMMC; raw log sink on the SD card. | `launchd` runs as PID 1; logs readable on the Mac from the SD card. |
| M5 | **Display and input.** IOMobileFramebuffer stand-in on the MDP pipe with hardware scaling; RMI4 touch over BLSP I2C; Power, Vol± and Home (bottom-strip gesture, as on the OnePlus 2). | SpringBoard lock screen, rendered in software. |
| M6 | **GPU.** freedreno (a3xx) as an iOS 6 OpenGL ES driver bundle (m0xnu's `ios-gl` structure). | Home screen at a usable frame rate. |

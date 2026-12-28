# surnia: XNU / iOS 6 bring-up for the Moto E 2015 LTE (MSM8916).
#
#   make            build out/shim.bin (the boot shim, milestone 1)
#   make test       host tests (FDT, memory map, framebuffer, console,
#                   plog, payload, MDP selection) + boot image tool tests
#   make check      static checks on the ARM binary (header, no FP/NEON)
#   make payload    out/payload.bin from payload/config + build info
#   make bootimg STOCK=path/to/stock-boot.img [KERNEL=... DEVTREE=...]
#   make xnu-inputs IPSW=... KEYS=...   decrypt + patch the iOS kernel (fw/n94)
#                   out/surnia-shim-boot.img (for `fastboot boot`, never flash)

CROSS     ?= arm-none-eabi-
CC         = $(CROSS)gcc
OBJCOPY    = $(CROSS)objcopy
OBJDUMP    = $(CROSS)objdump
NM         = $(CROSS)nm
HOSTCC    ?= cc
PYTHON    ?= python3

SHIM_BASE ?= 0x80008000
PLOG_BASE ?= 0xBFF00000
VERSION   := m2-$(shell date -u +%Y%m%d-%H%M)

OUT  := out
N94  := fw/n94
SRC  := shim/src
INC  := shim/include

ARCHFLAGS := -march=armv7-a -marm -mfloat-abi=soft -mno-unaligned-access
CFLAGS := $(ARCHFLAGS) -std=c11 -O2 -g -ffreestanding -fno-builtin -nostdlib \
          -fno-common -fno-pic -fno-stack-protector -fno-unwind-tables \
          -fno-asynchronous-unwind-tables -fno-tree-loop-distribute-patterns \
          -Wall -Wextra -Werror -Wno-unused-parameter -Wno-format -I$(INC) \
          -DSHIM_VERSION='"$(VERSION)"' -DPLOG_BASE=$(PLOG_BASE)u
ASFLAGS := $(ARCHFLAGS) -I$(INC)
LDFLAGS := -nostdlib -static -Wl,--defsym=SHIM_BASE=$(SHIM_BASE) -T shim/shim.ld \
           -Wl,--no-warn-rwx-segments -Wl,-Map=$(OUT)/shim.map
LIBGCC := $(shell $(CC) $(ARCHFLAGS) -print-libgcc-file-name)

SHIM_C := main.c smp.c lib.c libc_mem.c fdt.c memmap.c fb.c font8x8.c console.c \
          plog.c log.c mdp.c mdp_pick.c spmi.c pmic.c timer.c payload.c \
          macho.c adt.c xnu_prep.c xnu.c lzss.c lzma.c mmu.c wcnss.c wcnsscore.c modem.c
SHIM_OBJS := $(OUT)/obj/start.o $(addprefix $(OUT)/obj/,$(SHIM_C:.c=.o))

.PHONY: all test check lint payload bootimg clean dtinfo xnuplan xnu-inputs xnu-patch mon keybag hidd gputest gputri gli glestest gldemo sensortest iosurftest FORCE gpufw

# Host LZSS compressor for payload entries (shim/include/lzss.h).
$(OUT)/lzss: tools/host/lzss.c $(SRC)/lzss.c $(SRC)/lib.c $(wildcard $(INC)/*.h)
	mkdir -p $(OUT)
	$(HOSTCC) -std=c11 -O2 -Wall -Wextra -Werror -Wno-unused-parameter -DSHIM_HOST -I$(INC) \
	    tools/host/lzss.c $(SRC)/lzss.c $(SRC)/lib.c -o $@
# Host LZMA wrapper for the root filesystem entry (shim/include/lzma.h):
# checks an xz --format=lzma stream with the shim's decoder, adds the header.
$(OUT)/lzmapack: tools/host/lzmapack.c $(SRC)/lzma.c $(SRC)/lib.c $(wildcard $(INC)/*.h)
	mkdir -p $(OUT)
	$(HOSTCC) -std=c11 -O2 -Wall -Wextra -Werror -Wno-unused-parameter -DSHIM_HOST -I$(INC) \
	    tools/host/lzmapack.c $(SRC)/lzma.c $(SRC)/lib.c -o $@
dtinfo: $(OUT)/dtinfo
xnuplan: $(OUT)/xnuplan
all: $(OUT)/shim.bin

$(OUT)/obj/%.o: $(SRC)/%.c $(wildcard $(INC)/*.h) Makefile | $(OUT)/obj
	$(CC) $(CFLAGS) -c $< -o $@

# Shared with the audio kext and the host tests.
$(OUT)/obj/wcnsscore.o: kext/msmaudio/wcnsscore.c kext/msmaudio/wcnsscore.h | $(OUT)/obj
	$(CC) $(CFLAGS) -c $< -o $@
$(OUT)/obj/wcnss.o $(OUT)/obj/wcnsscore.o: CFLAGS += -Ikext/msmaudio -DWCN_NO_SMD
$(OUT)/obj/wcnss.o $(OUT)/obj/modem.o: kext/msmaudio/wcnsscore.h
$(OUT)/obj/modem.o: CFLAGS += -Ikext/msmaudio -Ikext/msmio
$(OUT)/obj/main.o: CFLAGS += -Ikext/msmio
$(OUT)/obj/modem.o $(OUT)/obj/main.o: kext/msmio/modem.h

$(OUT)/obj/%.o: $(SRC)/%.S | $(OUT)/obj
	$(CC) $(ASFLAGS) -c $< -o $@

$(OUT)/shim.elf: $(SHIM_OBJS) shim/shim.ld Makefile
	$(CC) $(CFLAGS) $(LDFLAGS) $(SHIM_OBJS) $(LIBGCC) -o $@

$(OUT)/shim.bin: $(OUT)/shim.elf
	@# -O binary drops trailing alignment; pad to __image_end so the file
	@# size equals the size in the header at 0x2c (LK finds appended DTBs there).
	$(OBJCOPY) -O binary --pad-to=0x$$($(NM) $< | awk '$$3 == "__image_end" { print $$1 }') $< $@
	@echo "shim: $$(wc -c < $@) bytes, linked at $(SHIM_BASE)"

$(OUT)/obj:
	mkdir -p $@

# ---- surniamon: the in-iOS monitor (mon/), a static armv7 Mach-O ----
# launchd starts it from the root filesystem (tools/build_rootfs.sh step 8);
# it prints processes, threads and their call chains on the console.
MON_C := main.c snap.c sym.c
MON_OBJS := $(OUT)/mon/sys.o $(addprefix $(OUT)/mon/,$(MON_C:.c=.o)) $(OUT)/mon/lib.o $(OUT)/mon/libc_mem.o
MON_CFLAGS := $(filter-out -DSHIM_VERSION=% -DPLOG_BASE=%,$(CFLAGS)) -ffunction-sections -fdata-sections -Imon
mon: $(OUT)/surniamon
$(OUT)/mon:
	mkdir -p $@
$(OUT)/mon/%.o: mon/%.c $(wildcard mon/*.h) $(INC)/lib.h Makefile | $(OUT)/mon
	$(CC) $(MON_CFLAGS) -c $< -o $@
$(OUT)/mon/sys.o: mon/sys.S | $(OUT)/mon
	$(CC) $(ARCHFLAGS) -c $< -o $@
$(OUT)/mon/lib.o: $(SRC)/lib.c $(INC)/lib.h | $(OUT)/mon
	$(CC) $(MON_CFLAGS) -c $< -o $@
$(OUT)/mon/libc_mem.o: $(SRC)/libc_mem.c | $(OUT)/mon
	$(CC) $(MON_CFLAGS) -c $< -o $@
$(OUT)/surniamon.elf: $(MON_OBJS) mon/mon.ld
	$(CC) $(MON_CFLAGS) -nostdlib -static -T mon/mon.ld -Wl,--gc-sections -Wl,--no-warn-rwx-segments \
	    -Wl,-Map=$(OUT)/surniamon.map $(MON_OBJS) $(LIBGCC) -o $@
$(OUT)/surniamon: $(OUT)/surniamon.elf tools/mkmacho.py
	$(PYTHON) -I tools/mkmacho.py $< $@

# ---- surnia_keybag: sets the system key bag at boot (keybag/) ----
# A dyld-loaded armv7 Mach-O for iOS 6, built by the Mac's own clang and
# ld64 against text stubs of the two libraries it uses (keybag/*.tbd); the
# device's shared cache provides them at run time.
KEYBAG_CC := xcrun clang -arch armv7 -target armv7-apple-ios6.0 -nostdlibinc -ffreestanding \
	-fno-stack-protector -fno-builtin -O2 -Wall -Wextra -Werror -Wno-incompatible-sysroot
keybag: $(OUT)/surnia_keybag
$(OUT)/keybag/surnia_keybag.o: keybag/surnia_keybag.c Makefile
	mkdir -p $(OUT)/keybag
	$(KEYBAG_CC) -c $< -o $@
$(OUT)/surnia_keybag: $(OUT)/keybag/surnia_keybag.o keybag/libSystem.tbd keybag/IOKit.tbd
	xcrun ld -arch armv7 -platform_version ios 6.0 6.0 -e _main $^ -o $@

# ---- surnia_hidd: touchscreen and buttons as iOS input events (hid/) ----
# Built like surnia_keybag, against text stubs (hid/*.tbd).
hidd: $(OUT)/surnia_hidd
$(OUT)/hid/%.o: hid/%.c hid/hidcore.h kext/msmfb/tsuser.h Makefile
	mkdir -p $(OUT)/hid
	$(KEYBAG_CC) -c $< -o $@
$(OUT)/surnia_hidd: $(OUT)/hid/surnia_hidd.o $(OUT)/hid/hidcore.o hid/libSystem.tbd hid/IOKit.tbd hid/CoreFoundation.tbd
	xcrun ld -arch armv7 -platform_version ios 6.0 6.0 -e _main $^ -o $@

# ---- surnia_apps, surnia_codeprobe: what Cydia and tweaks need (jb/) ----
# Built like the GPU tests below; CoreFoundation's headers are the Mac's.
jb: $(OUT)/surnia_apps $(OUT)/surnia_codeprobe $(OUT)/SurniaCompat.dylib
$(OUT)/SurniaCompat.dylib: jb/surnia_compat.c gpu/toolchain/ios6-cc Makefile
	mkdir -p $(OUT)/jb
	gpu/toolchain/ios6-cc -O2 -Wall -Wextra -Werror -c $< -o $(OUT)/jb/compat.o
	gpu/toolchain/ios6-cc -dynamiclib -install_name /Library/MobileSubstrate/DynamicLibraries/SurniaCompat.dylib \
	    $(OUT)/jb/compat.o gpu/toolchain/stubs/libobjc.tbd -o $@
$(OUT)/surnia_apps $(OUT)/surnia_codeprobe: $(OUT)/surnia_%: jb/surnia_%.c gpu/toolchain/ios6-cc Makefile
	mkdir -p $(OUT)/jb
	gpu/toolchain/ios6-cc -O2 -Wall -Wextra -Werror \
	    -iframework $$(xcrun --sdk macosx --show-sdk-path)/System/Library/Frameworks -c $< -o $(OUT)/jb/$*.o
	gpu/toolchain/ios6-cc $(OUT)/jb/$*.o gpu/toolchain/stubs/CoreFoundation.tbd -o $@

# ---- surnia_gputest: the GPU user client from user space (gpu/test) ----
# Built with the GPU toolchain (gpu/toolchain/ios6-cc, its libraries from
# `bash gpu/mesa/build.sh`), against the iOS 6 stubs.
gputest: $(OUT)/surnia_gputest
$(OUT)/surnia_gputest: gpu/test/gputest.c kext/msmaudio/msmdrm.h gpu/toolchain/ios6-cc Makefile
	mkdir -p $(OUT)/gpu-test
	gpu/toolchain/ios6-cc -O2 -Wall -Wextra -Werror -c $< -o $(OUT)/gpu-test/gputest.o
	gpu/toolchain/ios6-cc $(OUT)/gpu-test/gputest.o gpu/toolchain/stubs/IOKit.tbd \
	    gpu/toolchain/stubs/CoreFoundation.tbd -o $@

# ---- surnia_gputri: Mesa's freedreno draws a triangle (gpu/test) ----
# Needs `bash gpu/mesa/build.sh` first (Mesa and the libdrm stand-in).
gputri: $(OUT)/surnia_gputri
$(OUT)/surnia_gputri: gpu/test/gputri.c gpu/test/build-gputri.sh gpu/drm/libdrm_surnia.c kext/msmaudio/msmdrm.h FORCE
	bash gpu/test/build-gputri.sh

# ---- surnia's GL engine and its test (gpu/gli, gpu/test/glestest.c; GPU plan step 4) ----
# Needs `bash gpu/mesa/build.sh` first.
gli: $(OUT)/gli/SurniaGL
$(OUT)/gli/SurniaGL: gpu/gli/surniagl.c gpu/gli/apple_ext.c gpu/gli/gli_priv.h gpu/gli/slots.txt tools/gligen.py \
                     gpu/gli/build.sh FORCE
	bash gpu/gli/build.sh
gldemo: $(OUT)/GLDemo
$(OUT)/GLDemo: gpu/test/gldemo.c gpu/test/bench.h
	gpu/toolchain/ios6-cc -O2 -Wall -Werror -std=c11 -I out/mesa/mesa-25.0.7/include $< \
	    $(addprefix gpu/toolchain/stubs/,OpenGLES.tbd libobjc.tbd UIKit.tbd Foundation.tbd CoreFoundation.tbd \
	    QuartzCore.tbd) -o $@
# Sensor Test, a Home Screen app: tools/sd_update.sh installs whatever is in out/apps.
sensortest: $(OUT)/apps/SensorTest.app/SensorTest
$(OUT)/apps/SensorTest.app/SensorTest: gpu/test/sensortest.c gpu/test/SensorTest-Info.plist
	mkdir -p $(@D)
	cp gpu/test/SensorTest-Info.plist $(@D)/Info.plist
	gpu/toolchain/ios6-cc -O2 -Wall -Werror -std=c11 $< \
	    $(addprefix gpu/toolchain/stubs/,libobjc.tbd UIKit.tbd Foundation.tbd CoreFoundation.tbd) -o $@
iosurftest: $(OUT)/surnia_iosurftest
$(OUT)/surnia_iosurftest: gpu/test/iosurftest.c gpu/toolchain/stubs/OpenGLES.tbd
	gpu/toolchain/ios6-cc -O2 -Wall -Werror -std=c11 -I out/mesa/mesa-25.0.7/include $< \
	    $(addprefix gpu/toolchain/stubs/,OpenGLES.tbd libobjc.tbd CoreFoundation.tbd IOSurface.tbd) -o $@
glestest: $(OUT)/surnia_glestest
$(OUT)/surnia_glestest: gpu/test/glestest.c gpu/toolchain/stubs/OpenGLES.tbd
	gpu/toolchain/ios6-cc -O2 -Wall -Werror -std=c11 -I out/mesa/mesa-25.0.7/include $< \
	    gpu/toolchain/stubs/OpenGLES.tbd gpu/toolchain/stubs/libobjc.tbd -o $@

# ---- the MSM8916 kext in the kernelcache (kext/msmfb): display + SD/eMMC ----
# Linked at the address of the prelinked kext it replaces (AppleH4PCLCD,
# tools/kextinject.py), its kernel imports resolved from the kernel's own
# symbol table (tools/kimports.py), packed as a prelinked Mach-O
# (tools/mkkext.py). `make kext` writes fw/n94/kernelcache.display: boot
# that as KERNEL=.
KEXT_BASE := 0x808da000
KEXT_DIR  := kext/msmfb
KEXT_C    := fb.c uc.c kmod.c fbcore.c iomap.c sdcore.c sdhc.c sdblk.c aes.c aesdev.c tscore.c ts.c tsuc.c bat.c rpmcore.c rpm.c \
             qup.c bl.c
KEXT_SHIM := mdp.c mdp_pick.c memmap.c spmi.c lib.c libc_mem.c
KEXT_ARCH := -march=armv7ve -mthumb -mfloat-abi=soft -mno-unaligned-access
KEXT_CFLAGS := $(KEXT_ARCH) -std=c11 -O2 -g -ffreestanding -fno-builtin -nostdlib -fno-common -fno-pic \
               -fno-stack-protector -fno-unwind-tables -fno-asynchronous-unwind-tables \
               -fno-tree-loop-distribute-patterns -mlong-calls -ffixed-r9 -fno-short-enums \
               -Wall -Wextra -Werror -Wno-unused-parameter -Wno-format -I$(KEXT_DIR) -I$(INC)
KEXT_OBJS := $(addprefix $(OUT)/kext/,$(KEXT_C:.c=.o)) $(addprefix $(OUT)/kext/shim_,$(KEXT_SHIM:.c=.o))
# Code off the hot paths is built for size (the prelinked slot is 0xe000 bytes,
# and __DATA starts on a page): setup, control and logging. The frame copy
# (fb.c's put_layer), AES and the SD transfers (sdhc, aesdev) keep -O2. -Os comes
# after -O2 and wins. armv7ve: the A53 divides in hardware, so no libgcc
# __udivsi3/__divsi3 (1.4 KB).
KEXT_SMALL := fb.c uc.c kmod.c iomap.c tscore.c ts.c tsuc.c rpmcore.c rpm.c qup.c bl.c bat.c fbcore.c sdcore.c sdblk.c
$(addprefix $(OUT)/kext/,$(KEXT_SMALL:.c=.o)) $(addprefix $(OUT)/kext/shim_,$(KEXT_SHIM:.c=.o)): KEXT_OPT := -Os
KEXT_LIBGCC := $(shell $(CC) $(KEXT_ARCH) -print-libgcc-file-name)
KEXT_HDRS := $(wildcard $(KEXT_DIR)/*.h) $(INC)/fbmem.h $(INC)/mdp.h $(INC)/soc.h $(INC)/lib.h
# Addresses in prelinked kexts without symbol tables (10B329 N94;
# kextinject.py checks the kernel UUID): IOMobileFramebuffer::gMetaClass
# (IOMobileGraphicsFamily __common), IOBlockStorageDevice::gMetaClass and
# its vtable (IOStorageFamily; see kext/msmfb/sdblk.c), IOAESAccelerator's
# gMetaClass, vtable and constructor (IOCryptoAcceleratorFamily; aesdev.c).
KEXT_EXTRA := IOMobileFramebuffer_gMetaClass=0x808b86f4 IOBlockStorageDevice_gMetaClass=0x805a21e8 \
              IOBlockStorageDevice_vtable=0x8059fa70 IOAESAccelerator_gMetaClass=0x804d66c0 \
              IOAESAccelerator_vtable=0x804d4290 IOAESAccelerator_ctor=0x804cf3b5

.PHONY: kext
kext: $(N94)/kernelcache.display
$(OUT)/kext:
	mkdir -p $@
$(OUT)/kext/%.o: $(KEXT_DIR)/%.c $(KEXT_HDRS) Makefile | $(OUT)/kext
	$(CC) $(KEXT_CFLAGS) $(KEXT_OPT) $(if $(SDTEST),-DSDTEST) -c $< -o $@
$(OUT)/kext/shim_%.o: $(SRC)/%.c $(KEXT_HDRS) Makefile | $(OUT)/kext
	$(CC) $(KEXT_CFLAGS) $(KEXT_OPT) -DSPMI_LOCKED -c $< -o $@
$(OUT)/kext/imports.ld: $(KEXT_OBJS) $(N94)/kernelcache.patched tools/kimports.py
	$(NM) -u $(KEXT_OBJS) > $(OUT)/kext/undefined.txt
	$(NM) --defined-only $(KEXT_OBJS) > $(OUT)/kext/defined.txt
	$(PYTHON) -I tools/kimports.py $(N94)/kernelcache.patched $(OUT)/kext/undefined.txt \
	    $(OUT)/kext/defined.txt $@ $(KEXT_EXTRA)
$(OUT)/msmfb.elf: $(KEXT_OBJS) $(OUT)/kext/imports.ld $(KEXT_DIR)/kext.ld
	$(CC) $(KEXT_CFLAGS) -static -Wl,--defsym=KEXT_BASE=$(KEXT_BASE) -T $(KEXT_DIR)/kext.ld \
	    -Wl,--no-warn-rwx-segments -Wl,--no-enum-size-warning -Wl,-Map=$(OUT)/msmfb.map $(KEXT_OBJS) $(KEXT_LIBGCC) \
	    $(OUT)/kext/imports.ld -o $@
$(OUT)/msmfb.kext: $(OUT)/msmfb.elf tools/mkkext.py
	$(PYTHON) -I tools/mkkext.py $< $@ $(OUT)/msmfb.json
$(OUT)/kernelcache.msmfb: $(N94)/kernelcache.patched $(OUT)/msmfb.kext tools/kextinject.py
	$(PYTHON) -I tools/kextinject.py $(N94)/kernelcache.patched $(OUT)/msmfb.kext $(OUT)/msmfb.json -o $@
$(N94)/kernelcache.display: $(OUT)/kernelcache.msmfb $(OUT)/msmaudio.kext $(OUT)/msmio.kext tools/kextinject.py tools/a53clean.py
	$(PYTHON) -I tools/kextinject.py --kext audio $(OUT)/kernelcache.msmfb $(OUT)/msmaudio.kext \
	    $(OUT)/msmaudio.json -o $(OUT)/kernelcache.audio
	$(PYTHON) -I tools/kextinject.py --kext io $(OUT)/kernelcache.audio $(OUT)/msmio.kext \
	    $(OUT)/msmio.json -o $@
	$(if $(PLAIN_CLEANS),,$(PYTHON) -I tools/a53clean.py $@)

# ---- the audio kext (kext/msmaudio): a second kext, in AppleD1881PMU's slot ----
# (0x18000 bytes; the first slot is full). Built like the one above, with
# kext/msmfb's kern.h and link script; it imports from the kernel only.
AUDIO_BASE := 0x80ae9000
AUDIO_DIR  := kext/msmaudio
AUDIO_C    := kmod.c audio.c hw.c cpu.c gpu.c gpusvc.c gpuuc.c smmu.c import.c $(if $(WCN)$(WIFI),wcnsscore.c wlancore.c a80211.c wpa.c btcore.c)
AUDIO_OBJS := $(addprefix $(OUT)/audio/,$(AUDIO_C:.c=.o))
# IOAudio2Family 1.0 (no symbol table): IOAudio2Device's gMetaClass, vtable
# symbol and constructor, and the family's format/stream dictionary builders
# (docs/AUDIO-PLAN.md; tools/kclasses.py).
AUDIO_EXTRA := IOAudio2Device_gMetaClass=0x8073959c IOAudio2Device_vtable=0x80738100 \
               IOAudio2Device_ctor=0x80734ab9 IOAudio2_formatDict=0x80735ec9 IOAudio2_streamDict=0x80735c55 \
               IOAudio2_rangedFormatDict=0x80735f71 \
               dlil_ifnet_lock=0x80319700
$(OUT)/audio:
	mkdir -p $@
$(OUT)/audio/%.o: $(AUDIO_DIR)/%.c $(wildcard $(AUDIO_DIR)/*.h) $(KEXT_DIR)/kern.h Makefile | $(OUT)/audio
	$(CC) $(KEXT_CFLAGS) -Os $(if $(NO_SMMU),-DGPU_NO_SMMU) $(if $(LAB),-DGPU_LAB) $(if $(REBOOT),-DREC_REBOOT=$(REBOOT)u) $(if $(STRESS),-DSTRESS=$(STRESS)u) $(if $(WEDGE),-DSTRESS_WEDGE=$(WEDGE)u) $(if $(LAT),-DLAT=$(LAT)) $(if $(SNDREC),-DSNDREC) $(if $(GSTRESS),-DGSTRESS=$(GSTRESS)u) $(if $(DEAD),-DGSTRESS_DEAD=$(DEAD)u) $(if $(WCN)$(WIFI),-DWCN=$(or $(WCN),1)) $(if $(WIFI),-DWIFI) -I$(AUDIO_DIR) -I$(OUT)/audio -c $< -o $@
# GPU stage G0b: the Adreno 306 CP microcode (linux-firmware qcom/a300_*.fw),
# embedded as a generated header. fw/ is never committed: `make gpufw` fetches it.
GPU_FW := fw/gpu/a300_pm4.fw fw/gpu/a300_pfp.fw
gpufw:
	mkdir -p fw/gpu
	for f in a300_pm4.fw a300_pfp.fw; do curl -sfL -o fw/gpu/$$f \
	    https://git.kernel.org/pub/scm/linux/kernel/git/firmware/linux-firmware.git/plain/qcom/$$f || exit 1; done
$(GPU_FW):
	@echo "$@ missing: run make gpufw" && exit 1
$(OUT)/audio/gpufw.h: $(GPU_FW) tools/bin2h.py | $(OUT)/audio
	$(PYTHON) -I tools/bin2h.py $@ gpu_pm4=fw/gpu/a300_pm4.fw gpu_pfp=fw/gpu/a300_pfp.fw
$(OUT)/audio/gpu.o: $(OUT)/audio/gpufw.h
# The audio kext calls the display kext's SPMI driver (one arbiter lock for
# both) by address: both kexts are prelinked at fixed addresses.
AUDIO_FB_SYMS := spmi_read spmi_write rpm_vote msm_readl msm_writel smd_get smd_set smd_open fb_scanout_claim fb_scanout_mix fb_scanout_release fb_scanout_fence fb_scanout_wait sd_stats
$(OUT)/audio/imports.ld: $(AUDIO_OBJS) $(N94)/kernelcache.patched tools/kimports.py $(OUT)/msmfb.elf tools/fbsyms.py
	$(NM) -u $(AUDIO_OBJS) > $(OUT)/audio/undefined.txt
	$(NM) --defined-only $(AUDIO_OBJS) > $(OUT)/audio/defined.txt
	$(NM) $(OUT)/msmfb.elf > $(OUT)/audio/fbsyms.txt
	$(PYTHON) -I tools/fbsyms.py $(OUT)/audio/fbsyms.txt $(AUDIO_FB_SYMS) > $(OUT)/audio/fbsyms.args
	$(PYTHON) -I tools/kimports.py $(N94)/kernelcache.patched $(OUT)/audio/undefined.txt \
	    $(OUT)/audio/defined.txt $@ $(AUDIO_EXTRA) `cat $(OUT)/audio/fbsyms.args`
$(OUT)/msmaudio.elf: $(AUDIO_OBJS) $(OUT)/audio/imports.ld $(KEXT_DIR)/kext.ld
	$(CC) $(KEXT_CFLAGS) -static -Wl,--defsym=KEXT_BASE=$(AUDIO_BASE) -T $(KEXT_DIR)/kext.ld \
	    -Wl,--no-warn-rwx-segments -Wl,--no-enum-size-warning -Wl,-Map=$(OUT)/msmaudio.map $(AUDIO_OBJS) \
	    $(KEXT_LIBGCC) $(OUT)/audio/imports.ld -o $@
$(OUT)/msmaudio.kext: $(OUT)/msmaudio.elf tools/mkkext.py
	$(PYTHON) -I tools/mkkext.py $< $@ $(OUT)/msmaudio.json

# ---- the third kext (kext/msmio): sensors, vibrator; in AppleVXE380's slot ----
# (0x6f000 bytes). Built like the audio kext. The extra addresses are
# IOHIDFamily's, which has no symbol table (kext/msmio/sens.c says from where).
IO_BASE := 0x80c42000
IO_DIR  := kext/msmio
IO_C    := kmod.c hubcore.c hub.c sens.c vibcore.c vib.c rtc.c mic.c jack.c cam.c ipccore.c modem.c wcnsscore.c show.c tempcore.c cpufast.c lvl.c snaptest.c
IO_OBJS := $(addprefix $(OUT)/io/,$(IO_C:.c=.o))
IO_EXTRA := AppleEmbeddedHIDEventService_gMetaClass=0x8050ab90 AppleEmbeddedHIDEventService_vtable=0x80508660 \
            AppleEmbeddedHIDEventService_ctor=0x80501fa5 IOHIDEvent_light=0x805003f5 IOHIDEvent_prox=0x8050047d
IO_FB_SYMS := spmi_read spmi_write rpm_vote msm_readl msm_writel rpm_ldo smd_get smd_set smd_open scan_dev scan_pend scan_alt scan_alt_pipe fb_scanout_fence
# and from the audio kext
IO_AUDIO_SYMS := mic_hook hw_ready mic_volume audio_jack gpu_ramlog slots up_phys show_hook gpu_lock gpu_unlock gpu_retired gpu_last_submitted gpu_bo_new
$(OUT)/io:
	mkdir -p $@
$(OUT)/io/%.o: $(IO_DIR)/%.c $(wildcard $(IO_DIR)/*.h) $(AUDIO_DIR)/msmaudio.h $(KEXT_DIR)/kern.h $(INC)/soc.h Makefile | $(OUT)/io
	$(CC) $(KEXT_CFLAGS) -Os $(if $(SNAPTEST),-DSNAPTEST) -I$(IO_DIR) -c $< -o $@
# The shared-memory channels again (wcnsscore.c), for the modem's end: edge 0, host 1.
$(OUT)/io/wcnsscore.o $(OUT)/io/modem.o: KEXT_CFLAGS += -DWCN_SMD_EDGE=0u -DWCN_SMEM_HOST=1u -I$(AUDIO_DIR) -I$(KEXT_DIR)
$(OUT)/io/wcnsscore.o: $(AUDIO_DIR)/wcnsscore.c $(AUDIO_DIR)/wcnsscore.h $(KEXT_DIR)/rpmcore.h Makefile | $(OUT)/io
	$(CC) $(KEXT_CFLAGS) -Os -c $< -o $@
$(OUT)/io/modem.o: $(AUDIO_DIR)/wcnsscore.h
$(OUT)/io/cam.o: $(IO_DIR)/camcap.c $(IO_DIR)/camsvc.c
$(OUT)/io/imports.ld: $(IO_OBJS) $(N94)/kernelcache.patched tools/kimports.py $(OUT)/msmfb.elf $(OUT)/msmaudio.elf tools/fbsyms.py
	$(NM) -u $(IO_OBJS) > $(OUT)/io/undefined.txt
	$(NM) --defined-only $(IO_OBJS) > $(OUT)/io/defined.txt
	$(NM) $(OUT)/msmfb.elf > $(OUT)/io/fbsyms.txt
	$(PYTHON) -I tools/fbsyms.py $(OUT)/io/fbsyms.txt $(IO_FB_SYMS) > $(OUT)/io/fbsyms.args
	$(NM) $(OUT)/msmaudio.elf > $(OUT)/io/audiosyms.txt
	$(PYTHON) -I tools/fbsyms.py $(OUT)/io/audiosyms.txt $(IO_AUDIO_SYMS) >> $(OUT)/io/fbsyms.args
	$(PYTHON) -I tools/kimports.py $(N94)/kernelcache.patched $(OUT)/io/undefined.txt \
	    $(OUT)/io/defined.txt $@ $(IO_EXTRA) `cat $(OUT)/io/fbsyms.args`
$(OUT)/msmio.elf: $(IO_OBJS) $(OUT)/io/imports.ld $(KEXT_DIR)/kext.ld
	$(CC) $(KEXT_CFLAGS) -static -Wl,--defsym=KEXT_BASE=$(IO_BASE) -T $(KEXT_DIR)/kext.ld \
	    -Wl,--no-warn-rwx-segments -Wl,--no-enum-size-warning -Wl,-Map=$(OUT)/msmio.map $(IO_OBJS) \
	    $(KEXT_LIBGCC) $(OUT)/io/imports.ld -o $@
$(OUT)/msmio.kext: $(OUT)/msmio.elf tools/mkkext.py
	$(PYTHON) -I tools/mkkext.py $< $@ $(OUT)/msmio.json

# ---- host tests ----
HOST_SRC := $(addprefix $(SRC)/,lib.c fdt.c memmap.c fb.c font8x8.c console.c plog.c payload.c mdp_pick.c \
            macho.c adt.c xnu_prep.c lzss.c lzma.c mmu.c)
$(OUT)/host/test_host: tests/host/test_host.c $(HOST_SRC) $(wildcard $(INC)/*.h)
	mkdir -p $(OUT)/host
	$(HOSTCC) -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter -fsanitize=address,undefined -fno-sanitize-recover=all -DSHIM_HOST \
	    -I$(INC) tests/host/test_host.c $(HOST_SRC) -o $@

MON_HOST_SRC := mon/snap.c mon/sym.c $(SRC)/lib.c
$(OUT)/host/test_mon: tests/host/test_mon.c $(MON_HOST_SRC) $(wildcard mon/*.h) $(INC)/lib.h
	mkdir -p $(OUT)/host
	$(HOSTCC) -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter -fsanitize=address,undefined -fno-sanitize-recover=all -DSHIM_HOST \
	    -I$(INC) -Imon tests/host/test_mon.c $(MON_HOST_SRC) -o $@

# mon/main.c itself, with its system calls answered by the test (tests/host/mon_render.c).
$(OUT)/host/mon_render: tests/host/mon_render.c mon/main.c $(MON_HOST_SRC) $(wildcard mon/*.h) $(INC)/lib.h
	mkdir -p $(OUT)/host
	$(HOSTCC) -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter -fsanitize=address,undefined -fno-sanitize-recover=all -DSHIM_HOST \
	    -I$(INC) -Imon tests/host/mon_render.c mon/main.c $(MON_HOST_SRC) -o $@

$(OUT)/host/test_fbcore: tests/host/test_fbcore.c $(KEXT_DIR)/fbcore.c $(KEXT_DIR)/fbcore.h $(INC)/fbmem.h
	mkdir -p $(OUT)/host
	$(HOSTCC) -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter -fsanitize=address,undefined -fno-sanitize-recover=all \
	    -I$(KEXT_DIR) -I$(INC) tests/host/test_fbcore.c $(KEXT_DIR)/fbcore.c -o $@

$(OUT)/host/test_sdcore: tests/host/test_sdcore.c $(KEXT_DIR)/sdcore.c $(KEXT_DIR)/sdcore.h
	mkdir -p $(OUT)/host
	$(HOSTCC) -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter -fsanitize=address,undefined -fno-sanitize-recover=all \
	    -I$(KEXT_DIR) tests/host/test_sdcore.c $(KEXT_DIR)/sdcore.c -o $@

$(OUT)/host/test_tscore: tests/host/test_tscore.c $(KEXT_DIR)/tscore.c $(KEXT_DIR)/tscore.h
	mkdir -p $(OUT)/host
	$(HOSTCC) -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter -fsanitize=address,undefined -fno-sanitize-recover=all \
	    -I$(KEXT_DIR) tests/host/test_tscore.c $(KEXT_DIR)/tscore.c -o $@
$(OUT)/host/test_rpmcore: tests/host/test_rpmcore.c $(KEXT_DIR)/rpmcore.c $(KEXT_DIR)/rpmcore.h
	mkdir -p $(OUT)/host
	$(HOSTCC) -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter -fsanitize=address,undefined -fno-sanitize-recover=all \
	    -I$(KEXT_DIR) tests/host/test_rpmcore.c $(KEXT_DIR)/rpmcore.c -o $@

$(OUT)/host/test_wcnsscore: tests/host/test_wcnsscore.c $(KEXT_DIR)/rpmcore.c kext/msmaudio/wcnsscore.c kext/msmaudio/wcnsscore.h
	mkdir -p $(OUT)/host
	$(HOSTCC) -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter -fsanitize=address,undefined -fno-sanitize-recover=all \
	    -Ikext/msmaudio -I$(KEXT_DIR) tests/host/test_wcnsscore.c kext/msmaudio/wcnsscore.c $(KEXT_DIR)/rpmcore.c -o $@

$(OUT)/host/test_a80211: tests/host/test_a80211.c kext/msmaudio/a80211.c $(wildcard kext/msmaudio/*.h)
	mkdir -p $(OUT)/host
	$(HOSTCC) -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
	    -Ikext/msmaudio tests/host/test_a80211.c kext/msmaudio/a80211.c -o $@

$(OUT)/host/test_btcore: tests/host/test_btcore.c kext/msmaudio/btcore.c kext/msmaudio/btcore.h
	mkdir -p $(OUT)/host
	$(HOSTCC) -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
	    -Ikext/msmaudio tests/host/test_btcore.c kext/msmaudio/btcore.c -o $@

$(OUT)/host/test_hubcore: tests/host/test_hubcore.c kext/msmio/hubcore.c kext/msmio/hubcore.h
	mkdir -p $(OUT)/host
	$(HOSTCC) -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
	    -Ikext/msmio tests/host/test_hubcore.c kext/msmio/hubcore.c -o $@

$(OUT)/host/test_vibcore: tests/host/test_vibcore.c kext/msmio/vibcore.c kext/msmio/vibcore.h
	mkdir -p $(OUT)/host
	$(HOSTCC) -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
	    -Ikext/msmio tests/host/test_vibcore.c kext/msmio/vibcore.c -o $@

$(OUT)/host/test_tempcore: tests/host/test_tempcore.c kext/msmio/tempcore.c kext/msmio/tempcore.h
	mkdir -p $(OUT)/host
	$(HOSTCC) -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
	    -Ikext/msmio tests/host/test_tempcore.c kext/msmio/tempcore.c -o $@

$(OUT)/host/test_ipccore: tests/host/test_ipccore.c kext/msmio/ipccore.c kext/msmio/ipccore.h
	mkdir -p $(OUT)/host
	$(HOSTCC) -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
	    -Ikext/msmio tests/host/test_ipccore.c kext/msmio/ipccore.c -o $@

$(OUT)/host/test_wlancore: tests/host/test_wlancore.c kext/msmaudio/wlancore.c kext/msmaudio/wlancore.h
	mkdir -p $(OUT)/host
	$(HOSTCC) -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter -Wno-sign-compare -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Ikext/msmaudio tests/host/test_wlancore.c kext/msmaudio/wlancore.c -o $@

$(OUT)/host/test_wpa: tests/host/test_wpa.c tests/host/wpa_vectors.h kext/msmaudio/wpa.c kext/msmaudio/wpa.h
	mkdir -p $(OUT)/host
	$(HOSTCC) -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
	    -Ikext/msmaudio -Itests/host tests/host/test_wpa.c kext/msmaudio/wpa.c -o $@

$(OUT)/host/test_pixconv: tests/host/test_pixconv.c gpu/gli/pixconv.h
	mkdir -p $(OUT)/host
	$(HOSTCC) -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -Igpu/gli $< -o $@

$(OUT)/host/test_hidcore: tests/host/test_hidcore.c hid/hidcore.c hid/hidcore.h kext/msmfb/tsuser.h
	mkdir -p $(OUT)/host
	$(HOSTCC) -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter -fsanitize=address,undefined -fno-sanitize-recover=all \
	    -Ihid tests/host/test_hidcore.c hid/hidcore.c -lm -o $@

$(OUT)/host/test_aes: tests/host/test_aes.c $(KEXT_DIR)/aes.c $(KEXT_DIR)/aes.h
	mkdir -p $(OUT)/host
	$(HOSTCC) -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter -fsanitize=address,undefined -fno-sanitize-recover=all \
	    -I$(KEXT_DIR) tests/host/test_aes.c $(KEXT_DIR)/aes.c -o $@

# The camera plug-in's own code (user/h2isp); the second with the Mac's CoreMedia.
$(OUT)/host/test_convert: tests/host/test_convert.c user/h2isp/convert.c user/h2isp/convert.h
	@mkdir -p $(@D)
	cc -O2 -Wall -Wextra -o $@ $(filter %.c,$^)
$(OUT)/host/test_h2isp: tests/host/test_h2isp.c user/h2isp/h2isp.c user/h2isp/convert.c user/h2isp/convert.h user/h2isp/cf.h
	@mkdir -p $(@D)
	cc -O1 -g -Wall -Wno-unused-parameter -Wno-incompatible-library-redeclaration -fsanitize=address,undefined -o $@ $(filter %.c,$^) \
	    -framework CoreFoundation -framework CoreMedia -framework CoreVideo

# Texture compression (gpu/gli/squeeze.c)
$(OUT)/host/test_bc3: tests/host/test_bc3.c gpu/gli/bc3.c gpu/gli/bc3.h gpu/gli/widen.h
	@mkdir -p $(@D)
	cc -O2 -Wall -Wextra -fsanitize=address,undefined -fno-sanitize-recover=all -o $@ $(filter %.c,$^) -lm

.PHONY: h2isp
h2isp:
	bash user/h2isp/build.sh

test: $(OUT)/host/test_host $(OUT)/host/test_mon $(OUT)/host/mon_render $(OUT)/host/test_fbcore $(OUT)/host/test_sdcore \
      $(OUT)/host/test_aes $(OUT)/host/test_tscore $(OUT)/host/test_rpmcore $(OUT)/host/test_hidcore \
      $(OUT)/host/test_wcnsscore $(OUT)/host/test_wlancore $(OUT)/host/test_a80211 $(OUT)/host/test_wpa $(OUT)/host/test_pixconv \
      $(OUT)/host/test_btcore $(OUT)/host/test_hubcore $(OUT)/host/test_vibcore $(OUT)/host/test_tempcore $(OUT)/host/test_ipccore \
      $(OUT)/host/test_convert $(OUT)/host/test_h2isp $(OUT)/host/test_bc3
	$(PYTHON) -I tests/make_fixtures.py $(OUT)/host
	$(OUT)/host/test_host $(OUT)/host
	$(OUT)/host/test_mon
	$(OUT)/host/mon_render
	NOSNAPS=1 $(OUT)/host/mon_render
	$(OUT)/host/test_fbcore
	$(OUT)/host/test_sdcore
	$(OUT)/host/test_aes
	$(OUT)/host/test_tscore
	$(OUT)/host/test_rpmcore
	$(OUT)/host/test_hidcore
	$(OUT)/host/test_pixconv
	$(OUT)/host/test_wcnsscore $(wildcard fw/wcnss/wcnss.mdt)
	$(OUT)/host/test_wlancore
	$(OUT)/host/test_a80211
	$(OUT)/host/test_btcore
	$(OUT)/host/test_hubcore
	$(OUT)/host/test_vibcore
	$(OUT)/host/test_tempcore
	$(OUT)/host/test_ipccore
	$(OUT)/host/test_convert
	$(OUT)/host/test_h2isp
	$(OUT)/host/test_bc3
	$(OUT)/host/test_wpa
	$(PYTHON) -I tests/test_tools.py

# GCC's arm-none-eabi uint32_t is `unsigned long`, which trips -Wformat on
# every %x although both are 32 bits; clang's ARM target types it as
# `unsigned int`, so format strings are checked here instead.
lint:
	for f in $(SHIM_C); do clang --target=armv7a-none-eabi -ffreestanding -fsyntax-only -std=c11 \
	    -Wall -Wextra -Werror -Wno-unused-parameter -I$(INC) $(SRC)/$$f || exit 1; done
	for f in $(MON_C); do clang --target=armv7a-none-eabi -ffreestanding -fsyntax-only -std=c11 \
	    -Wall -Wextra -Werror -Wno-unused-parameter -I$(INC) -Imon mon/$$f || exit 1; done

$(OUT)/dtinfo: tools/host/dtinfo.c $(SRC)/fdt.c $(SRC)/memmap.c $(SRC)/lib.c $(wildcard $(INC)/*.h)
	mkdir -p $(OUT)
	$(HOSTCC) -std=c11 -O1 -Wall -Wextra -Werror -Wno-unused-parameter -I$(INC) \
	    tools/host/dtinfo.c $(SRC)/fdt.c $(SRC)/memmap.c $(SRC)/lib.c -o $@

$(OUT)/xnuplan: tools/host/xnuplan.c $(addprefix $(SRC)/,macho.c adt.c xnu_prep.c fdt.c memmap.c lib.c) $(wildcard $(INC)/*.h)
	mkdir -p $(OUT)
	$(HOSTCC) -std=c11 -O1 -Wall -Wextra -Werror -Wno-unused-parameter -fsanitize=address,undefined -fno-sanitize-recover=all -DSHIM_HOST -I$(INC) \
	    tools/host/xnuplan.c $(addprefix $(SRC)/,macho.c adt.c xnu_prep.c fdt.c memmap.c lib.c) -o $@

check: $(OUT)/shim.bin lint
	$(PYTHON) -I tests/check_shim.py $(OUT)/shim.elf $(OUT)/shim.bin $(SHIM_BASE)

# Milestone 2: KERNEL (patched kernelcache Mach-O) and DEVTREE (decrypted
# Apple device tree) go into the payload when given; see `make xnu-inputs`.
# RAMDISK (optional, decrypted HFS+ image) becomes the kernel's md0 root.
# The kernel and RAM disk travel LZSS-compressed: LK puts the payload at
# 0x82000000 whatever the header says, and cont_splash_mem starts at
# 0x83000000 (hardware run 35), so the payload has 16 MiB.
PAYLOAD_XNU := $(if $(KERNEL),kernel=$(OUT)/kernel.lzss) $(if $(DEVTREE),devicetree=$(DEVTREE)) \
               $(if $(RAMDISK),ramdisk=$(OUT)/ramdisk.lzss)

payload: $(OUT)/payload.bin
CONFIG ?= payload/config
LOGO   ?= $(wildcard $(N94)/bootlogo)
IMG    ?= $(OUT)/surnia-shim-boot.img
$(OUT)/kernel.lzss: $(KERNEL) $(OUT)/lzss
	$(OUT)/lzss $(KERNEL) $@
$(OUT)/ramdisk.lzss: $(RAMDISK) $(OUT)/lzss
	$(OUT)/lzss $(RAMDISK) $@

$(OUT)/payload.bin: $(CONFIG) tools/mkpayload.py $(if $(KERNEL),$(OUT)/kernel.lzss) $(DEVTREE) \
                    $(if $(RAMDISK),$(OUT)/ramdisk.lzss) FORCE
	@if [ -n "$(KERNEL)$(DEVTREE)" ] && [ -z "$(KERNEL)" -o -z "$(DEVTREE)" ]; then \
	    echo "KERNEL and DEVTREE go together"; exit 2; fi
	mkdir -p $(OUT)
	printf 'surnia shim %s\n' '$(VERSION)' > $(OUT)/build-info
	$(PYTHON) -I tools/mkpayload.py -o $@ config=$(CONFIG) build-info=$(OUT)/build-info $(PAYLOAD_XNU) \
	    $(foreach f,$(if $(WCNSS),$(wildcard $(WCNSS)/wcnss.mdt $(WCNSS)/wcnss.b[0-9][0-9])),$(notdir $(f))=$(f)) \
	    $(if $(WCNSS),$(addprefix wcnss.nv=,$(wildcard $(WCNSS)/WCNSS_qcom_wlan_nv.bin))) \
	    $(if $(WCNNET),wcnss.net=$(WCNNET)) $(if $(LOGO),logo=$(LOGO))

# Decrypt + patch the iOS 6.1.3 iPhone4,1 kernel and device tree into fw/n94
# (gitignored). IPSW = the restore .ipsw, KEYS = ipsw.me v4 keys JSON.
xnu-inputs:
	@test -n "$(IPSW)" -a -n "$(KEYS)" || { echo "usage: make xnu-inputs IPSW=path.ipsw KEYS=keys.json"; exit 2; }
	mkdir -p fw/ipsw $(N94)
	cd fw/ipsw && unzip -o -q "$(abspath $(IPSW))" kernelcache.release.n94 \
	    Firmware/all_flash/all_flash.n94ap.production/DeviceTree.n94ap.img3 048-2516-005.dmg
	$(PYTHON) -I tools/img3.py decrypt fw/ipsw/kernelcache.release.n94 --keys "$(KEYS)" \
	    --decompress -o $(N94)/kernelcache.macho
	$(PYTHON) -I tools/img3.py decrypt fw/ipsw/Firmware/all_flash/all_flash.n94ap.production/DeviceTree.n94ap.img3 \
	    --keys "$(KEYS)" -o $(N94)/DeviceTree.n94ap.bin
	$(PYTHON) -I tools/img3.py decrypt fw/ipsw/048-2516-005.dmg --keys "$(KEYS)" -o $(N94)/ramdisk.hfs
	cd fw/ipsw && unzip -o -q "$(abspath $(IPSW))" Firmware/all_flash/all_flash.n94ap.production/applelogo@2x.s5l8940x.img3
	$(PYTHON) -I tools/img3.py decrypt fw/ipsw/Firmware/all_flash/all_flash.n94ap.production/applelogo@2x.s5l8940x.img3 \
	    --keys "$(KEYS)" -o $(N94)/applelogo.bin
	$(PYTHON) -I tools/bootlogo.py $(N94)/applelogo.bin $(N94)/bootlogo
	$(MAKE) xnu-patch

# The patch lists applied to the decrypted kernel. A rule of its own, so an edit
# in patches/ reaches every image (2026-12-22: it did not, and two test images
# meant to differ were the same).
$(N94)/kernelcache.patched: patches/10B329-n94.kpatch tools/kpatch.py | $(N94)/kernelcache.macho
	$(PYTHON) -I tools/kpatch.py patches/10B329-n94.kpatch $(N94)/kernelcache.macho -o $@
xnu-patch: $(N94)/kernelcache.patched
	$(PYTHON) -I tools/kpatch.py patches/10B329-n94-uncached.kpatch $(N94)/kernelcache.patched \
	    -o $(N94)/kernelcache.uncached
	@echo "next: make bootimg STOCK=... KERNEL=$(N94)/kernelcache.patched DEVTREE=$(N94)/DeviceTree.n94ap.bin [RAMDISK=$(N94)/ramdisk.hfs]"
	@echo "  (debug: KERNEL=$(N94)/kernelcache.uncached IMG=$(OUT)/surnia-kdebug.img)"

FORCE:

# ROOTFS (optional): a raw HFS+ root filesystem image (tools/build_rootfs.sh
# makes the iOS one). It is LZMA-compressed, checked with the shim's decoder,
# and appended to the boot image, past what LK reads: `fastboot boot` leaves
# the whole file in LK's 256 MiB download buffer, where the shim finds it.
# Takes the place of RAMDISK.
# surniamon goes into the root image before it is packed, again whenever the
# monitor, its job plist or the kernel symbols change (run 52 ran a stale
# monitor: the image was packed after a rebuild without reinstalling it).
$(OUT)/rootfs-mon.stamp: $(OUT)/surniamon mon/org.surnia.mon.plist $(N94)/kernel.syms tools/rootfs_add_mon.sh \
                         $(OUT)/surnia_keybag $(OUT)/surnia_hidd hid/org.surnia.hidd.plist
	tools/rootfs_add_mon.sh $(ROOTFS)
	touch $@
$(OUT)/rootfs.pk: $(ROOTFS) $(OUT)/lzmapack $(OUT)/rootfs-mon.stamp
	xz --format=lzma -9e -T1 -kc $(ROOTFS) > $(OUT)/rootfs.lzma
	$(OUT)/lzmapack $(ROOTFS) $(OUT)/rootfs.lzma $@
	rm -f $(OUT)/rootfs.lzma

bootimg: $(OUT)/shim.bin $(OUT)/payload.bin $(if $(ROOTFS),$(OUT)/rootfs.pk)
	@test -n "$(STOCK)" || { echo "usage: make bootimg STOCK=path/to/stock-boot.img"; exit 2; }
	@test -z "$(ROOTFS)" -o -z "$(RAMDISK)" || { echo "ROOTFS and RAMDISK are alternatives"; exit 2; }
	$(PYTHON) -I tools/surnia_bootimg.py pack --stock "$(STOCK)" --kernel $(OUT)/shim.bin \
	    --ramdisk $(OUT)/payload.bin --kernel-addr $(SHIM_BASE) $(if $(ROOTFS),--rootfs $(OUT)/rootfs.pk) $(if $(MODEM),--modem $(MODEM)) -o $(IMG)

clean:
	rm -rf $(OUT)

# /dev/mem register reader for root on the phone's stock Android
# (tools/android_debug_boot.py); adb push out/peek /data/local/tmp/
android-peek: out/peek
out/peek: tools/android/peek.c
	@mkdir -p out
	arm-none-eabi-gcc -march=armv7-a -marm -Os -static -nostdlib -ffreestanding -fno-builtin -Wl,-e,_start -Wl,-Ttext=0x10000 $< -o $@
	arm-none-eabi-strip $@
.PHONY: android-peek android-bench
# The GPU speed test for stock Android, to compare with GL Demo's.
android-bench:
	tools/android/build-bench.sh

# The GPU lab image (kext/msmaudio/gpulab.c): make LAB=1 fw/n94/kernelcache.display,
# after rm -f out/audio/*.o (and again before the next normal build).

# Apple's own Wi-Fi service code against kext/msmaudio/a80211.c, in an emulator:
# make wifidtest WIFID=/path/to/usr/sbin/wifid [PY=python with the unicorn package]
PY ?= python3
wifidtest:
	@mkdir -p $(OUT)/host
	cc -shared -O1 -g -Wall -Wextra -Ikext/msmaudio tests/wifid/host.c kext/msmaudio/a80211.c kext/msmaudio/wlancore.c \
	    -o $(OUT)/host/a80211.dylib
	$(PY) tests/wifid/run.py $(WIFID) $(OUT)/host/a80211.dylib
.PHONY: wifidtest

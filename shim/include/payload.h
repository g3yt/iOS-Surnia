/*
 * Payload container carried in the boot image's ramdisk slot
 * (tools/mkpayload.py writes it; LK copies it to ramdisk_addr and puts
 * its location in /chosen linux,initrd-start/end).
 *
 * Little-endian:
 *   header (32 bytes): "SRNPAYL1", u32 version (1), u32 count,
 *                      u32 total_size, u32 table_crc, u32 reserved[2]
 *   entry  (48 bytes): char name[32] (NUL padded), u32 offset (from the
 *                      start of the payload), u32 size, u32 crc32, u32 flags
 *
 * Milestone 1 carries "config" (key=value lines for the shim) and
 * "build-info". Milestone 2 adds the kernelcache and the device tree
 * template under their own names, in the same container.
 */
#ifndef SURNIA_PAYLOAD_H
#define SURNIA_PAYLOAD_H

#include <stdint.h>

#define PAYLOAD_HDR_SIZE   32u
#define PAYLOAD_ENT_SIZE   48u
#define PAYLOAD_NAME_LEN   32u
#define PAYLOAD_VERSION    1u

/*
 * Entry flag: the data is LZSS-compressed (lzss.h): "SRNLZSS1", u32 LE size
 * and u32 LE CRC-32 of the uncompressed data, then the stream. The entry's own
 * CRC covers the stored bytes. Set by mkpayload.py for data starting with the
 * magic (tools/host/lzss writes it).
 */
#define PAYLOAD_F_LZSS     0x100u
#define PAYLOAD_LZSS_MAGIC "SRNLZSS1"
#define PAYLOAD_LZSS_HDR   16u

/*
 * Entry flag: the data is LZMA-compressed (lzma.h): "SRNLZMA1", u32 LE size
 * and u32 LE CRC-32 of the uncompressed data, then an xz --format=lzma stream
 * (tools/host/lzmapack writes it). Used for the root filesystem only.
 */
#define PAYLOAD_F_LZMA     0x200u
#define PAYLOAD_LZMA_MAGIC "SRNLZMA1"
#define PAYLOAD_LZMA_HDR   16u

/*
 * The root filesystem is too big for either slot. It goes in its own
 * container (one "ramdisk" entry, LZMA) appended to the boot image after
 * everything LK reads (header, kernel, ramdisk, second, QCDT), 4 KiB aligned.
 * `fastboot boot` downloads the whole file to LK's scratch buffer, which
 * nothing overwrites before the shim runs:
 * 0x90000000, at most 256 MiB (this LK: target_get_scratch_address() and
 * target_get_max_flash_size(), passed to fastboot_init()).
 */
#define FASTBOOT_BUF_BASE    0x90000000u
#define FASTBOOT_BUF_SIZE    0x10000000u

/*
 * A payload too big for LK's ramdisk window (0x82000000 up to cont_splash_mem
 * at 0x83000000) goes in the kernel slot instead, this far past the start of
 * the shim (past its bss and stacks); LK copies the whole slot to kernel_addr.
 * The ramdisk slot then holds an empty container (no entries), and the shim
 * reads the kernel-slot one. tools/surnia_bootimg.py writes both.
 */
#define PAYLOAD_KSLOT_OFFSET 0x100000u

struct payload {
    const uint8_t *base;
    uint32_t size;
    uint32_t count;
};

struct payload_entry {
    char name[PAYLOAD_NAME_LEN + 1];
    const uint8_t *data;
    uint32_t size;
    uint32_t flags;
    uint32_t crc;             /* CRC-32 of the data as stored in the payload */
    int crc_ok;
};

#define PAYLOAD_EMAGIC  (-1)
#define PAYLOAD_EBOUNDS (-2)
#define PAYLOAD_ECRC    (-3)
#define PAYLOAD_EVER    (-4)

int payload_open(struct payload *p, const void *data, uint32_t avail);
int payload_get(const struct payload *p, uint32_t idx, struct payload_entry *e);
/* payload_get without hashing the data: crc_ok is -1 (for the 233 MiB root, checked after decoding). */
int payload_entry_at(const struct payload *p, uint32_t idx, struct payload_entry *e);
/* By name, without checking the CRC (crc_ok = -1); payload_find checks it. */
int payload_lookup(const struct payload *p, const char *name, struct payload_entry *e);
int payload_find(const struct payload *p, const char *name, struct payload_entry *e);

/* ---- shim configuration ("config" entry) ---- */
struct shim_config {
    uint32_t deadline_s;      /* reboot to fastboot after this many seconds; 0 = never */
    uint32_t vibrate;         /* 0 = silent (no haptic status codes) */
    uint32_t prev_log_lines;  /* lines of the previous boot's log shown at start */
    uint32_t xnu;             /* 1 = boot the kernel from the payload when present */
    uint32_t xnu_wait_s;      /* countdown before the jump; any key cancels */
    uint32_t watchdog_s;      /* APSS watchdog bite after the jump; 0 = off */
    uint32_t wdt_test_s;      /* >0: arm the watchdog for this long and wait for it to bite */
    uint32_t peek[4];
    uint32_t fill;            /* word the shim fills kernel RAM with before loading (0 = zero) */
    uint32_t quiet;             /* one line on the screen unless the loader stays */
    /*
     * boot_args Video.v_display: 1 = graphics (the kernel's console stays silent
     * until a panic, hardware runs 36-41), 0 = text (verbose log and /dev/console
     * output drawn from the start).
     */
    uint32_t video_display;
    uint32_t cpus;            /* cores to start and park (shim/include/smp.h); 1 = only this one */
    uint32_t smp_kernel;      /* 1 = hand parked core 1 to iOS (smp.h); needs cpus >= 2 */
    char bootargs[256];       /* kernel command line */
};

void config_defaults(struct shim_config *c);
/* Parses "key=value" lines; '#' starts a comment. Returns unknown-key count. */
int config_parse(struct shim_config *c, const char *text, uint32_t len);

#endif

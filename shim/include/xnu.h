/*
 * Loading the iOS 6 (xnu-2107, 32-bit ARM) kernelcache.
 *
 * Entry contract, read from the kernel's _start (docs/MILESTONE-2.md):
 *   r0 = physical address of boot_args, r1 = 0, SVC, MMU and caches off.
 *   The kernel builds its translation tables at topOfKernelData (16 KiB
 *   aligned, 40 KiB used), identity-maps the 1 MiB section holding its
 *   entry code, then maps [virtBase, virtBase+memSize) -> physBase in
 *   1 MiB sections. RAM must be contiguous; there is no hole support.
 */
#ifndef SURNIA_XNU_H
#define SURNIA_XNU_H
#include <stdint.h>
#include "adt.h"
#include "macho.h"
#include "memmap.h"

#define XNU_SECTION        0x00100000u
#define XNU_PAGE           0x00004000u   /* layout granule (L1 table alignment) */
#define XNU_TABLES_SIZE    0x0000A000u   /* L1 + L2s the kernel clears at top */
#define XNU_MIN_FREE       0x04000000u   /* at least 64 MiB for the kernel to run in */
#define XNU_BOOTARGS_SIZE  0x00000140u   /* through CommandLine[256] plus slack */
#define XNU_CMDLINE_OFF    0x38u
#define XNU_CMDLINE_LEN    256u

/* boot_args (Revision 1) field offsets, from the kernel's own loads. */
#define BA_REVISION   0x00
#define BA_VERSION    0x02
#define XNU_BOOTARGS_EPOCH 18u   /* required boot_args Version (pe_identify_machine) */
#define BA_VIRTBASE   0x04
#define BA_PHYSBASE   0x08
#define BA_MEMSIZE    0x0C
#define BA_TOPKERNEL  0x10
#define BA_VIDEO      0x14   /* baseAddr, display, rowBytes, width, height, depth */
#define BA_MACHTYPE   0x2C
#define BA_DTREE      0x30   /* virtual */
#define BA_DTREE_LEN  0x34

struct xnu_video {
    uint32_t base;      /* physical; 0 = no framebuffer */
    uint32_t display;   /* 1 = graphics */
    uint32_t stride, width, height;
    uint32_t depth;     /* bits per pixel | rotate << 8 | (scale - 1) << 16 */
};

struct xnu_plan {
    uint32_t virt_base, phys_base, mem_size;
    uint32_t entry_phys;
    uint32_t kernel_end;          /* physical, end of the last segment, page aligned */
    uint32_t dt_phys, dt_size;
    uint32_t rd_phys, rd_size;    /* RAM disk (root filesystem image), 0 size = none */
    uint32_t args_phys;
    uint32_t top;                 /* topOfKernelData */
    uint32_t pram_phys, pram_size; /* /pram: panic RAM, just above the kernel's memory */
    uint32_t hole_phys, hole_size; /* inside its memory, never its own (xnu_plan_hole); 0 size = none */
};

/*
 * /pram ("panic RAM"): iBoot reserves it outside the kernel's memory and the
 * kernel maps it at boot (10B329: 0x8027a22c, called from arm_init) to keep
 * its panic log across a reboot. The N94 device tree ships reg = <0 0>, which
 * the kernel maps as nothing and then faults on (hardware run 8).
 */
#define XNU_PRAM_SIZE 0x100000u

#define XNU_ENOROOM (-1)          /* no free range is big enough */
#define XNU_EIMAGE  (-2)          /* segments below virtBase or entry outside the image */
#define XNU_EIDENT  (-3)          /* split layout, but the kernel lacks the identlate patch */
#define XNU_EALIAS  (-4)          /* boot_args or tables fall in the aliased window section */

/*
 * Layout below topOfKernelData, as iBoot's: kernel segments, device tree,
 * RAM disk (rd_size bytes, page aligned; 0 = none), boot_args. The RAM disk
 * is announced as /chosen/memory-map "RAMDisk"; IOFindBSDRoot turns that
 * into md0 (boot-arg rd=md0 roots from it).
 */
int xnu_plan(const struct macho_image *k, const struct memmap *m, uint32_t dt_size,
             uint32_t rd_size, struct xnu_plan *p);

/*
 * The big window: 0xA0000000 to the end of the highest free range (510 MB on
 * surnia, as much as an iPhone 4S has), over the reserved piece that limits
 * xnu_plan to 270. The kernel must carry patches/hooks/holeskip.s, which keeps those
 * pages out of its free memory; the addresses here and there are the same. It starts
 * at 0x80000000 + memSize or above, so the identity section is outside the window.
 */
#define XNU_BIG_BASE 0xA0000000u
#define XNU_HOLE     0xAEFF1000u
#define XNU_HOLE_END 0xAF080000u
/* 1 if the kernel steps over XNU_HOLE (both page functions go to the hook). */
int xnu_has_holeskip(const uint8_t *kernel, uint32_t ksize, const struct macho_image *k);
/* XNU_ENOROOM when anything but the hole is reserved in the window. */
int xnu_plan_hole(const struct macho_image *k, const struct memmap *m, uint32_t dt_size, struct xnu_plan *p);

/*
 * Split layout, for a root filesystem RAM disk too big for one free range
 * (530 MiB on surnia). Two free ranges with only the device tree's reserved
 * carve-outs between them (surnia: 0x8C300000-0xAEFF1000 and
 * 0xAF080000-0xBFF00000 around tzlog/wdog_cpuctx/memreserve): the kernel,
 * device tree and RAM disk fill the low one; boot_args, topOfKernelData and
 * all of the kernel's free memory start at the high one. The carve-outs lie
 * below topOfKernelData, which the kernel only maps and never allocates.
 *
 * Such a window starts far below 0x80000000 + memSize, so the identity
 * section of _start lies inside it: only a kernel with the identlate/idfix
 * patch (patches/10B329-n94.kpatch, "identity map moved") can take it.
 */
struct xnu_split {
    uint32_t lo_base, lo_end, hi_base, hi_end;
};

/* 1 if _start's identity store was moved after the window loop (the patch). */
int xnu_identity_late(const uint8_t *kernel, uint32_t ksize, const struct macho_image *k);

int xnu_plan_split(const struct macho_image *k, const struct xnu_split *s, uint32_t dt_size,
                   uint32_t rd_size, struct xnu_plan *p);

static inline uint32_t xnu_phys(const struct xnu_plan *p, uint32_t va)
{
    return va - p->virt_base + p->phys_base;
}

/*
 * NVRAM image for /chosen/nvram-proxy-data, as iBoot would supply it.
 * IODTNVRAM::initNVRAMImage (10B329 0x80265a78) walks 16-byte partition
 * headers (signature, checksum, native-endian u16 length in 16-byte units
 * including the header, 12-byte name) with offset += length * 16 while
 * offset < 8192. The N94 tree ships 8 KiB of zeros, so the length is 0 and
 * the walk never ends (hardware run 26). This writes a "common" partition
 * (signature 0x70: OF variables, empty) in the first half and free space
 * ("wwwwwwwwwwww", 0x7f) in the rest. len: a multiple of 16, >= 64, < 1 MiB.
 */
int xnu_nvram_image(uint8_t *buf, uint32_t len);
/* CHRP partition header checksum (byte 0 and bytes 2..15, end-around carry). */
uint8_t xnu_nvram_cksum(const uint8_t *hdr);

/*
 * Keep iPhone 4S (N94) drivers off hardware MSM8916 does not have, the
 * device-tree way of status = "disabled". Run 27: AppleSamsungPKE matched
 * /arm-io/pke ("pke-1,samsung"), read its registers and took a bus error. Every
 * node a 10B329 kext can match is listed (IONameMatch against compatible or
 * name, from __PRELINK_INFO); only "/" (AppleARM platform) and "/arm-io"
 * (publishes the children) stay. Matching by compatible: the property is
 * renamed to "compatible~". Matching by name: the first byte of the name and
 * of device_type becomes '~' (IOKit's name match also compares device_type;
 * the node keeps its place, paths to it no longer resolve, so this runs after
 * every other edit). /cpus/cpu1 loses only its device_type (run 28: an
 * imprecise write abort during driver start; AppleARMCPU is one candidate).
 * Returns the number of nodes not found.
 * TODO(M3+): re-enable nodes one by one as surnia drivers replace them.
 */
int xnu_disable_iphone_devices(struct adt *a, uint32_t *disabled);

/*
 * Core 1 to iOS (shim/include/smp.h), after xnu_disable_iphone_devices:
 * /cpus/cpu1's device_type is "cpu" again; on cpu0 and cpu1 the platform
 * functions enable_core and ipi_dispatch(_other) get the kext's arguments
 * (core number; SMP_IPI_SELF | core; 0) and cpu_idle/platform_cache become
 * "...~". Returns the number of edits that could not be made.
 */
int xnu_smp_dt(struct adt *a);

/*
 * Gives /defaults a "no-effaceable-storage" property. Without it, AppleKeyStore
 * waits with no timeout for AppleEffaceableStorage (the NAND's effaceable
 * area, which holds the key that wraps the keybags; surnia has no NAND), and
 * securityd, lockdownd and everything behind them wait on AppleKeyStore
 * (hardware run 55). With it, AppleKeyStore uses a fixed key instead. The
 * tree has no spare property, so an unused one is renamed:
 * kern.hibernation_min_processes, a sysctl default for hibernation, which
 * iOS does not do. AppleKeyStore checks only that the property exists.
 * 0, or the adt error.
 */
int xnu_no_effaceable_storage(struct adt *a);

/* Fill the boot_args block (XNU_BOOTARGS_SIZE bytes, zeroed first). */
void xnu_bootargs(uint8_t *ba, const struct xnu_plan *p, const struct xnu_video *v,
                  const char *cmdline);

struct xnu_dt_params {
    uint32_t timebase_hz;
    uint32_t cpu_hz;
    uint32_t seed;                /* entropy for /chosen/random-seed */
    uint32_t fb_phys, fb_size;    /* /vram */
    uint64_t unique_id;           /* /chosen/unique-chip-id (iBoot: the ECID); 0 leaves it */
};

/*
 * A 64-bit stand-in for the ECID from the phone's serial number (FNV-1a;
 * never 0). 0 for an empty serial. The software AES engine in the kext
 * derives its stand-in UID key from it: device-unique, but not secret.
 */
uint64_t xnu_unique_id(const char *serial);

/* Fill the fields iBoot would. Returns the number of edits that failed. */
int xnu_fix_dt(struct adt *a, const struct xnu_plan *p, const struct macho_image *k,
               const struct xnu_dt_params *dp, void (*note)(const char *what, int rc));

/* ---------------- post-mortem (the boot after a kernel run) ---------------- */

/*
 * Kept next to the persistent log, so it survives the warm reset the
 * watchdog causes when the kernel hangs.
 */
#define XREC_MAGIC     0x52554E58u     /* "XNUR" */
#define XREC_VERSION   2u
#define XREC_JUMPED    1u
#define XREC_REPORTED  2u
#define XNU_MARKER     0xA5A5A5A5u     /* filled at top before the jump */

struct xnu_record {
    uint32_t magic, version, boot_count, state;
    uint32_t virt_base, phys_base, mem_size, top;
    uint32_t entry_phys, dt_phys, args_phys, kernel_end;
    uint32_t watchdog_s;
    uint32_t step;              /* last handoff step reached (XSTEP_*) */
    uint32_t pram_phys, pram_size;
    uint32_t magic_inv;
};

/* Handoff breadcrumbs: memory is uncached, so each store lands in DRAM at once. */
#define XSTEP_RECORD    1u   /* record written */
#define XSTEP_PSHOLD    2u   /* PMIC PS_HOLD -> warm reset */
#define XSTEP_WDT       3u   /* watchdog armed */
#define XSTEP_GIC       4u   /* GIC quiesced */
#define XSTEP_TIMERS    5u   /* arch timers stopped */
#define XSTEP_CACHES    6u   /* xnu_jump: caches cleaned, branching to the kernel */

int xnu_record_valid(const volatile struct xnu_record *r);
const char *xnu_step_name(uint32_t step);

#define MSG_MAGIC 0x063061u            /* bsd/sys/msgbuf.h */

struct xnu_pm {
    uint32_t l1_sections, l1_tables, l1_marker_left;  /* over the 4096 L1 entries at top */
    uint32_t kl1_pa, kl1_entries, kl1_count;           /* xnu_pm_find_l1 */
    int msgbuf_found;
    uint32_t msgbuf_pa, msg_size, msg_bufx, msg_bufr, bufc_va;
};

/*
 * The kernel's live first-level table, found by content rather than by
 * address: every 16 KiB-aligned table in kernel memory whose entries for
 * virt_base and virt_base + 1 MiB are the linear sections to phys_base and
 * phys_base + 1 MiB (the boot table at top, the kernel's runtime copy, and the
 * user pmaps' copies) is a candidate. The one with the most non-fault entries
 * in the kernel half (VA >= 0x80000000) wins. Returns its PA (0 if none);
 * *entries and *count (may be NULL) get its entry count and the candidates.
 */
uint32_t xnu_pm_find_l1(const struct xnu_record *r, const uint8_t *mem, uint32_t *entries, uint32_t *count);

/*
 * mem points at physical address r->phys_base (the shim passes the
 * address itself; the host tests pass a buffer). Only [phys_base,
 * phys_base + mem_size) is read.
 */
void xnu_pm_analyze(const struct xnu_record *r, const uint8_t *mem, struct xnu_pm *pm);
/*
 * What the kernel changed in its own __DATA (initialised data, bss and the
 * boot/exception stacks), found by comparing RAM with the kernel file. Only
 * useful when those writes reached DRAM: always for the uncached debug kernel,
 * only for evicted lines otherwise.
 */
#define XNU_PM_MAXPTR 16
#define XNU_PM_MAXSTR 6
#define XNU_PM_MAXFRAME 2
#define XNU_PM_MAXCALLER 12
/*
 * Kernel-mode exception frame, as xnu-2107's ARM vectors build it on the SVC
 * stack (10B329: undef 0x8008424c, pabt 0x80084654, dabt 0x80084818, irq,
 * fiq): sub sp,#0x170; stm {r0-r12}; [+0x34] = sp + 0x170 (the interrupted
 * sp); [+0x38] lr; [+0x3c] pc; [+0x40] cpsr; [+0x44] FSR; [+0x48] FAR.
 */
#define XNU_KFRAME_SIZE 0x170u
struct xnu_pm_frame {
    uint32_t va;
    uint32_t r[13], sp, lr, pc, cpsr, fsr, far;
    uint32_t ncaller;               /* code pointers just above the frame: the interrupted call chain */
    uint32_t caller[XNU_PM_MAXCALLER];
};
struct xnu_pm_diff {
    uint32_t seg_va, seg_size;      /* __DATA */
    uint32_t changed, pages;        /* words that differ from the file; 4 KiB pages with any */
    uint32_t stack_lo, stack_hi;    /* longest zero run in __DATA's file data (VA), 0 if none */
    uint32_t stack_low;             /* lowest changed word in it (deepest stack use), 0 if none */
    uint32_t text_ptrs;             /* changed words anywhere in __DATA pointing into code */
    uint32_t stack_ptrs;            /* ... of which inside the stack area */
    uint32_t nptr;                  /* the first XNU_PM_MAXPTR of those, lowest address first */
    struct { uint32_t va, val; } ptr[XNU_PM_MAXPTR];
    uint32_t nstr;                  /* new printable text (>= 16 chars, >= 8 of them changed) */
    struct { uint32_t va, len; } str[XNU_PM_MAXSTR];
    uint32_t nframe;                /* exception frames on the stacks, highest address (oldest) first */
    struct xnu_pm_frame frame[XNU_PM_MAXFRAME];
};
/* 0, or -1 if the kernel file does not parse or __DATA is outside the record's RAM. */
int xnu_pm_diff(const struct xnu_record *r, const uint8_t *mem, const uint8_t *kernel, uint32_t ksize,
                struct xnu_pm_diff *d);

/*
 * Whole-RAM search of the kernel's memory [phys_base, phys_base + mem_size)
 * after a run: exception frames (wherever the stack was) and "panic(" text
 * (wherever the kernel composed it). The shim zeroes that memory before every
 * jump, so anything found is from the last run.
 */
#define XNU_PM_MAXPANIC 2
struct xnu_pm_scan {
    uint32_t nframe;
    struct xnu_pm_frame frame[XNU_PM_MAXFRAME];
    uint32_t npanic;
    struct { uint32_t pa, len; } panic[XNU_PM_MAXPANIC];
    uint32_t pram_nonzero;          /* bytes != 0 in /pram */
    uint32_t pram_first;            /* offset of the first one, or pram_size */
};
/*
 * kernel: the Mach-O (for telling code pointers apart), or NULL. mem and
 * pram must be 4-byte aligned. progress (may be NULL) is called every 16 MiB.
 */
void xnu_pm_scan(const struct xnu_record *r, const uint8_t *mem, const uint8_t *pram,
                 const uint8_t *kernel, uint32_t ksize, struct xnu_pm_scan *s,
                 void (*progress)(uint32_t done, uint32_t total));

/*
 * Short-descriptor page-table walk of one VA through the L1 table at l1_pa,
 * reading only kernel memory (mem = physical r->phys_base). The kernel's
 * boot L1 is at r->top; arm_vm_init copies it to r->top + 0x4000 and runs on
 * that copy.
 */
#define XNU_WALK_NONE    0   /* fault entry */
#define XNU_WALK_SECTION 1
#define XNU_WALK_PAGE    2   /* small or large page via an L2 table */
#define XNU_WALK_L2_OUT  3   /* L2 table outside kernel memory: not readable here */
#define XNU_WALK_L1_OUT  4   /* L1 itself outside kernel memory */
struct xnu_walk {
    uint32_t kind, l1e, l2e, pa;
};
void xnu_va_walk(const struct xnu_record *r, const uint8_t *mem, uint32_t l1_pa, uint32_t va,
                 struct xnu_walk *w);

/*
 * A kernel VA read: through the kernel's linear map when VA is in [virt_base,
 * virt_base + mem_size) (no tables needed), otherwise through the L1 at
 * l1_pa (xnu_pm_find_l1; 0 = none). 0, or -1 if not readable.
 */
int xnu_pm_read32(const struct xnu_record *r, const uint8_t *mem, uint32_t l1_pa, uint32_t va, uint32_t *out);

/*
 * The previous run's processes, from `kernproc` (its VA from the kernel's
 * symbol table). struct proc in 10B329 (proc_pid 0x801d8da4, proc_ppid,
 * proc_find 0x801d872c, proc_name 0x801d8e5c): p_list {le_next +0, le_prev
 * +4}, p_pid +8, task +0xc, p_ppid +0x14, p_stat +0x48 (byte), p_comm +0x170.
 * allproc is LIST_INSERT_HEAD, so kernproc is last: le_prev leads back to
 * the newer ones (it points at the previous entry's le_next, at +0) and
 * finally at allproc itself, inside the kernel image.
 */
#define XNU_PROC_PREV  0x04u
#define XNU_PROC_PID   0x08u
#define XNU_PROC_TASK  0x0Cu
#define XNU_PROC_PPID  0x14u
#define XNU_PROC_STAT  0x48u
#define XNU_PROC_COMM  0x170u
#define XNU_COMM_LEN   16u
struct xnu_proc {
    uint32_t va, pid, ppid, stat, task;
    char comm[XNU_COMM_LEN + 1];
};
#define XNU_PROCS_EREAD  (-1)   /* kernproc or a proc's fields not readable */
#define XNU_PROCS_ELOOP  (-2)   /* more than max entries: a cycle or garbage */
/*
 * Fills out[0, max) oldest (kernproc, pid 0) first; returns the count, or a
 * negative error with *n (may be NULL) the entries read before it.
 */
int xnu_pm_procs(const struct xnu_record *r, const uint8_t *mem, uint32_t l1_pa, uint32_t kernproc_va,
                 struct xnu_proc *out, uint32_t max, uint32_t *n);

/* Printable runs (>= minlen) in buf[0, n): offsets and lengths, at most max. */
struct xnu_text_run { uint32_t off, len; };
uint32_t xnu_text_runs(const uint8_t *buf, uint32_t n, uint32_t minlen, struct xnu_text_run *out, uint32_t max);

/*
 * The kernel's panic log in /pram (PESavePanicInfo, 0x8027a49c in 10B329):
 * +0 'OOPS' (0x4F4F5053), +4 a checksum, +8 the log packed by XNU's packA:
 * each 8 characters become 7 bytes, character k in bits 7k..7k+6 of a
 * little-endian 56-bit group.
 */
#define XNU_PANIC_MAGIC 0x4F4F5053u
#define XNU_PANIC_HDR   8u
/*
 * Unpacks in[0, n) into out (NUL-terminated, at most outmax - 1 characters).
 * Stops at the first NUL character. Returns the number of characters.
 */
uint32_t xnu_unpack7(const uint8_t *in, uint32_t n, char *out, uint32_t outmax);
/*
 * As xnu_unpack7, but through all of in[0, n): each run of NUL characters
 * becomes one '~' line break marker ("\n~~\n"). *first_nul (may be NULL) gets
 * the byte offset in `in` of the group holding the first NUL, or n if none.
 */
uint32_t xnu_unpack7_all(const uint8_t *in, uint32_t n, char *out, uint32_t outmax, uint32_t *first_nul);

/* The message buffer's text, oldest first, NULs skipped; returns length. */
uint32_t xnu_pm_msgbuf_text(const struct xnu_record *r, const uint8_t *mem, const struct xnu_pm *pm,
                            char *out, uint32_t max);

#endif

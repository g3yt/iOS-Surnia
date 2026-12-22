/*
 * Starting the Wi-Fi/Bluetooth processor (WCNSS, "Pronto") of MSM8916: the
 * parts without a kernel or hardware dependency, tested on the Mac
 * (tests/host/test_wcnsscore.c). Not linked into the kext yet: docs/WIFI-PLAN.md.
 *
 * After mainline Linux: drivers/soc/qcom/mdt_loader.c and wcnss_ctrl.c,
 * drivers/remoteproc/qcom_wcnss.c (v6.6).
 */
#ifndef SURNIA_WCNSSCORE_H
#define SURNIA_WCNSSCORE_H

#include <stdint.h>

/* The stock device tree of board 0x46/0x8300. */
#define WCN_MEM_BASE    0x8bd00000u   /* peripheral_mem */
#define WCN_MEM_SIZE    0x00600000u
#define WCN_PAS_ID      6u            /* qcom,pas-id */
#define WCN_SMD_EDGE    6u
#define WCN_IPC_SMD     (1u << 17)    /* APCS IPC bit (qcom,smd-irq-bitmask) */
#define WCN_PMU_BASE    0x0a21b000u
#define WCN_PMU_CFG     (WCN_PMU_BASE + 0x1004u)
#define WCN_SPARE       (WCN_PMU_BASE + 0x1088u)

/* Shim to kext, in the SMP mailbox's page (shim/include/smp.h, +0xb0). */
#define WCN_STAGED        0xbfffffb0u   /* SMP_MBOX_PHYS + 0xb0 */
#define WCN_STAGED_MAGIC  0x314e4357u   /* "WCN1" */

#define WCN_EFORMAT  (-1)   /* not a split 32-bit ELF image */
#define WCN_EHASH    (-2)   /* no hash segment, or not in the .mdt */
#define WCN_EROOM    (-3)   /* does not fit its memory, or fixed elsewhere */
#define WCN_EMANY    (-4)
#define WCN_ETIMEOUT (-5)

#define WCN_MAX_SEGS 16u
struct wcn_seg {
    unsigned index;          /* file wcnss.b<index> */
    uint32_t phys;           /* where it goes */
    uint32_t file, mem;      /* bytes from the file; the rest up to mem is zeroed */
};
struct wcn_plan {
    uint32_t lo, size;       /* the span of the image as linked */
    uint32_t entry;          /* physical, after relocation */
    unsigned n;
    struct wcn_seg seg[WCN_MAX_SEGS];
};

/* wcnss.mdt (ELF header, program headers, hash segment) to a load plan. The
 * whole .mdt is also the metadata TZ's PAS init_image call takes. */
int wcn_plan(const uint8_t *mdt, uint32_t len, uint32_t base, uint32_t room, struct wcn_plan *p);

/* The radio chip's (IRIS) reset and clock choice through Pronto's PMU, with
 * its supplies and RF clock already on. 19.2 MHz crystal (WCN3620). */
struct wcn_bus {
    uint32_t (*rd)(uint32_t phys);
    void (*wr)(uint32_t phys, uint32_t v);
    void (*sleep_ms)(unsigned ms);
};
int wcn_iris(const struct wcn_bus *b, unsigned timeout_ms);

/* Messages on the SMD channel WCNSS_CTRL. */
#define WCN_VERSION_REQ   0x01000000u
#define WCN_VERSION_RESP  0x01000001u
#define WCN_NV_REQ        0x01000002u
#define WCN_NV_RESP       0x01000003u
#define WCN_CBC_COMPLETE  0x0100000cu
#define WCN_NV_FRAG       3072u
#define WCN_NV_PKT_MAX    (16u + WCN_NV_FRAG)

uint32_t wcn_version_req(uint8_t *out);
/* Fragment seq of the calibration file; the packet's length, 0 past the end. */
uint32_t wcn_nv_req(uint8_t *out, const uint8_t *nv, uint32_t len, uint32_t seq);

struct wcn_event {
    uint32_t type;
    uint8_t version[4];      /* VERSION_RESP: major, minor, version, revision */
    uint8_t status;          /* NV_RESP: 1 done, 2 cold boot goes on (wait for CBC_COMPLETE) */
};
int wcn_parse(const uint8_t *pkt, uint32_t len, struct wcn_event *e);

#endif

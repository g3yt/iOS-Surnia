/*
 * MSM8916 SDHCI (sdhci-msm v4) host and SD/eMMC card driver, polled,
 * PIO. Slot 1 is the eMMC (sdhc_1, 8-bit), slot 2 the microSD card
 * (sdhc_2, 4-bit). All calls for one slot come from one thread
 * (sdblk.c's worker); nothing here takes locks.
 */
#ifndef MSMFB_SDHC_H
#define MSMFB_SDHC_H

#include <stdint.h>
#include "sdcore.h"

#define SDHC_SLOT_EMMC 1
#define SDHC_SLOT_SD   2

struct sdhc {
    int slot;
    uint32_t hc, core;              /* physical bases of the two register regions */
    volatile uint32_t *data_port;   /* SDHCI_BUFFER, for PIO */
    int mmc;                        /* card is (e)MMC, not SD */
    int byte_addr;                  /* standard-capacity card: byte addresses */
    uint32_t rca;
    uint64_t sectors;               /* 512-byte sectors */
    uint32_t cid[4], csd[4];
    struct sd_ident id;
    unsigned bus_width;
    uint32_t clock;
    uint32_t short_block;           /* bytes of a single block that is not a sector (CMD6) */
    uint32_t *desc, desc_phys;      /* ADMA2 descriptors, 16 bytes; kept by sdhc_init */
    void *dma_va;                   /* the buffer DMA may use, and its physical address (0: PIO) */
    uint32_t dma_phys;
};

/* Brings up the controller and the card; 0 on success (logs why not). */
int sdhc_init(struct sdhc *h, int slot);

/* Whole-sector I/O; 0 on success. `count` may be any size. */
int sdhc_read(struct sdhc *h, uint64_t lba, uint32_t count, void *buf);
int sdhc_write(struct sdhc *h, uint64_t lba, uint32_t count, const void *buf);

#endif

/*
 * MSMGPU internals shared by the service (gpusvc.c) and its user client
 * (gpuuc.c). The hardware layer is gpu.c (msmaudio.h).
 */
#ifndef GPUSVC_H
#define GPUSVC_H

#include "kern.h"

/* A buffer object: physically contiguous pages from the pool. */
struct gbo {
    uint32_t phys, size, flags;
    uint32_t fence;         /* last submit that used it (0 = never) */
    uint8_t *va;            /* the pool's cached kernel mapping; only for zeroing and the self-test
                               (NULL for external memory) */
    uint32_t external;      /* memory not from the pool (a flip buffer): never freed to it */
    uint32_t scan;          /* 1 + the flip buffer it is */
    uint32_t import;        /* 1 + its slot in import.c: phys is then only a GPU address */
    struct gbo *next;       /* the zombie list, once closed while busy */
};

/* import.c: surfaces the GPU draws into */
#define NSLOT 16u
struct import_slot {
    void *surf, *md;
    uint32_t sid, refs, pages, off;
    uint32_t w, h;              /* the picture in it, as whoever draws it said */
    uint32_t up;                /* upright(): 1 + the picture memory used instead of the surface */
};

void gpu_lock(void);
void gpu_unlock(void);
int gpu_ready(void);

/* Both take the lock themselves. */
struct gbo *gpu_bo_new(uint32_t size, uint32_t flags);
void gpu_bo_put(struct gbo *bo);        /* freed once its last submit retires */
struct gbo *gpu_bo_wrap(uint32_t phys, uint32_t size);   /* external memory the GPU may use */

/* With the lock held: n command buffers (bo, byte offset, byte size; already
 * validated), and every buffer the submit uses (their fences are set).
 * Returns the seqno, or 0 if the ring would not take it. */
uint32_t gpu_submit_locked(struct gbo *const *ib, const uint32_t *off, const uint32_t *bytes, unsigned n,
                           struct gbo *const *bos, unsigned nbos);

int gpu_retired(uint32_t seq);
uint32_t gpu_last_submitted(void);
int gpu_pool_tight(void);
/* Waits for seq until the absolute deadline (ns of mach_absolute_time, the
 * clock behind CLOCK_MONOTONIC on surnia); kIOReturnSuccess or kIOReturnTimeout. */
IOReturn gpu_wait(uint32_t seq, uint64_t deadline_ns);
uint64_t gpu_now_ns(void);

/* import.c */
struct msmgpu_import;
IOReturn gpu_import(struct msmgpu_import *r, struct gbo **out);
void gpu_import_put(uint32_t import);   /* gpu_lock held, the GPU done with it */
void gpu_import_init(void);

/* gpuuc.c */
void *gpuuc_alloc(void);
void gpuuc_meta_init(void);
void gpuuc_meta_fini(void);

#endif

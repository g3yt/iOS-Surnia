/*
 * IOSurface import (GPU plan N2 and N4): an app's GL frame is drawn by the
 * GPU straight into its layer's surface, and backboardd's GPU samples it
 * there. Before, the app read it back (~7 ms) and backboardd uploaded it
 * again (32 ms, half of its time; run of 2026-12-22).
 *
 * A surface's pages are scattered, so they are mapped into the GPU's address
 * space (smmu.c), each surface in a 4 MB slot of a window below RAM. The
 * slot holds a reference to the surface, and is shared by every client that
 * imports it. Its pages are cleaned out of the data cache once, when mapped:
 * from then on only the GPU touches them.
 */
#include "kern.h"
#include "msmaudio.h"
#include "gpusvc.h"
#include "msmdrm.h"

#define LOG(fmt, ...) IOLog("msmgpu: import: " fmt "\n", ##__VA_ARGS__)

int gpu_smmu_on(void);
int gpu_smmu_map(uint32_t va, const uint32_t *pa, uint32_t n);
void gpu_smmu_unmap(uint32_t va, uint32_t n);

#define WINDOW     0x60000000u
#define SLOT       (4u << 20)
#define MAXPAGES   (SLOT / 4096u)
#define VT_MD_GETPHYSSEG 33     /* IOMemoryDescriptor::getPhysicalSegment(off, *len) */
#define RAM_FROM   0x80000000u

struct import_slot slots[NSLOT];
static void *import_lock;       /* one import at a time; taken before gpu_lock */
static void *root;
static uint32_t pa[MAXPAGES];   /* under import_lock */
static uint32_t joined;         /* pages that follow the one before in RAM too */

void gpu_import_init(void) { import_lock = IOLockAlloc(); }

static uint32_t fld(const void *o, uint32_t off) { return *(const uint32_t *)((const uint8_t *)o + off); }

/*
 * Pictures of a game that fills the screen, drawn upright at the panel's size
 * into memory in one piece: the display can show them by itself (msmio's show.c).
 * Kept once made: one may still be on screen when its app is gone.
 */
uint32_t up_phys[UP_N];

static IOReturn upright(struct import_slot *s, void *surf)
{
    uint32_t n = 0, used = 0;
    for (uint32_t k = 0; k < NSLOT; k++)
        used |= slots[k].sid && slots[k].up ? 1u << (slots[k].up - 1u) : 0;
    while (used & (1u << n))
        n++;
    if (n >= UP_N)
        return kIOReturnNoMemory;
    if (!up_phys[n]) {
        struct gbo *bo = gpu_bo_new(UP_PITCH * UP_H, MSM_BO_WC);
        if (!bo)
            return kIOReturnNoMemory;
        up_phys[n] = bo->phys;
    }
    s->surf = surf;
    s->up = n + 1u;
    return kIOReturnSuccess;
}

void gpu_import_put(uint32_t import)
{
    struct import_slot *s = &slots[import - 1u];
    if (--s->refs)
        return;
    if (!s->up) {
        gpu_smmu_unmap(WINDOW + (import - 1u) * SLOT, s->pages);
        VCALL(s->md, VT_MD_COMPLETE, IOReturn (*)(void *, uint32_t))(s->md, kIODirectionInOut);
    }
    s->up = 0;
    os_release(s->surf);
    s->surf = 0;
    s->sid = 0;
}

/* The surface's pages into slot k. The caller holds import_lock; the slot is
 * free, and stays invisible to others (sid 0) until this succeeds. */
static IOReturn fill(uint32_t k, void *surf, void *md, uint32_t bytes)
{
    struct import_slot *s = &slots[k];
    uint32_t off = fld(surf, IOSURF_OFFSET), len = VCALL(md, VT_MD_GETLENGTH, uint32_t (*)(void *))(md);
    if (off > len || bytes > len - off || (off & 127u))
        return kIOReturnBadArgument;
    IOReturn rc = VCALL(md, VT_MD_PREPARE, IOReturn (*)(void *, uint32_t))(md, kIODirectionInOut);
    if (rc)
        return rc;
    uint32_t n = 0, end = off + bytes, first = off & ~4095u;
    joined = 0;
    rc = kIOReturnBadArgument;
    for (uint32_t at = first; at < end; at += 4096u, n++) {
        uint32_t seg = 0;
        if (n == MAXPAGES)
            goto fail;
        pa[n] = VCALL(md, VT_MD_GETPHYSSEG, uint32_t (*)(void *, uint32_t, uint32_t *))(md, at, &seg);
        if (pa[n] < RAM_FROM || (pa[n] & 4095u) || (seg < 4096u && seg < end - at))
            goto fail;
        joined += n && pa[n] == pa[n - 1] + 4096u;
    }
    void *map = IOMemoryDescriptor_map(md, 0);
    if (!map) {
        rc = kIOReturnNoMemory;
        goto fail;
    }
    flush_dcache((uint32_t)IOMemoryMap_getVirtualAddress(map) + first, n * 4096u, 0);
    __asm__ volatile("dsb sy" ::: "memory");
    os_release(map);
    if (gpu_smmu_map(WINDOW + k * SLOT, pa, n)) {
        gpu_smmu_unmap(WINDOW + k * SLOT, n);
        rc = kIOReturnNoMemory;
        goto fail;
    }
    s->surf = surf;
    s->md = md;
    s->pages = n;
    s->off = off - first;
    return kIOReturnSuccess;
fail:
    VCALL(md, VT_MD_COMPLETE, IOReturn (*)(void *, uint32_t))(md, kIODirectionInOut);
    return rc;
}

IOReturn gpu_import(struct msmgpu_import *r, struct gbo **out)
{
    if (!gpu_smmu_on() || !r->surface_id)
        return kIOReturnUnsupported;
    lck_mtx_lock(import_lock);
    if (!root) {
        struct mach_timespec t = { 1, 0 };
        root = IOService_waitForService(IOService_nameMatching("IOCoreSurfaceRoot", 0), &t);
    }
    /* Only a surface the calling task has. */
    void *surf = root ? VCALL(root, VT_SURFROOT_LOOKUP, void *(*)(void *, uint32_t, task_t))(
                            root, r->surface_id, current_task()) : 0;
    IOReturn rc = kIOReturnNotFound;
    if (!surf)
        goto out;
    uint32_t w = fld(surf, IOSURF_WIDTH), h = fld(surf, IOSURF_HEIGHT), bpr = fld(surf, IOSURF_BPR);
    uint32_t k, free = NSLOT;
    gpu_lock();
    for (k = 0; k < NSLOT && slots[k].sid != r->surface_id; k++)
        if (!slots[k].sid && free == NSLOT)
            free = k;
    if (k < NSLOT)
        slots[k].refs++;
    gpu_unlock();
    if (k < NSLOT) {
        os_release(surf);       /* the slot has its own reference */
    } else {
        static uint32_t said;
        void *md = 0;
        if (!r->write)
            rc = kIOReturnNotFound;
        else if (free == NSLOT)
            rc = kIOReturnNoMemory;
        else if (r->write == 2u)
            rc = r->width == UP_W && r->height == UP_H ? upright(&slots[free], surf) : kIOReturnBadArgument;
        else if (fld(surf, IOSURF_PIXFMT) != 0x42475241u /* 'BGRA' */ || !w || !h || w > 4096u || h > 4096u ||
                 bpr < w * 4u || (bpr & 127u) || bpr > SLOT / h ||
                 !(md = VCALL(surf, VT_SURF_GETMD, void *(*)(void *, void *))(surf, 0)))
            rc = kIOReturnBadArgument;
        else
            rc = fill(free, surf, md, bpr * h);
        if (r->write && said++ < 24)
            LOG("surface %u, %ux%u, %u a row, cache mode %x: %s (%x), slot %u, first page %08x, %u joined", r->surface_id, w, h,
                bpr, fld(surf, IOSURF_CACHEMODE), rc ? "refused" : "the GPU draws into it", rc, free, pa[0], joined);
        if (rc) {
            os_release(surf);
            goto out;
        }
        k = free;
        gpu_lock();
        slots[k].refs = 1;
        slots[k].sid = r->surface_id;
        slots[k].w = r->width && r->width < w ? r->width : w;
        slots[k].h = r->height && (r->height < h || slots[k].up) ? r->height : h;
        gpu_unlock();
    }
    r->write = slots[k].up ? 2u : r->write & 1u;
    if (slots[k].up)
        bpr = UP_PITCH, h = UP_H;
    struct gbo *bo = gpu_bo_wrap(slots[k].up ? up_phys[slots[k].up - 1u] : WINDOW + k * SLOT + slots[k].off, bpr * h);
    if (!bo) {
        gpu_lock();
        gpu_import_put(k + 1u);
        gpu_unlock();
        rc = kIOReturnNoMemory;
        goto out;
    }
    bo->import = k + 1u;
    r->pitch = bpr;
    r->width = slots[k].w;
    r->height = slots[k].h;
    *out = bo;
    rc = kIOReturnSuccess;
out:
    lck_mtx_unlock(import_lock);
    return rc;
}

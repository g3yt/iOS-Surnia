/*
 * MSMGPUClient: MSMGPU's user client, the msm DRM ABI of msmdrm.h.
 *
 * Each client owns a table of buffer handles (1-based indices). Submits copy
 * the bo and cmd arrays in from the caller's task (copyin; the pointers are
 * 64-bit fields holding 32-bit addresses). Buffers are mapped through
 * clientMemoryForType(handle): a physical memory descriptor of the buffer,
 * mapped write-combined by the caller (msmdrm.h).
 *
 * Closing a client closes all its buffers; busy ones are freed when their
 * last submit retires (gpusvc.c).
 */
#include "kern.h"
#include "msmaudio.h"
#include "gpusvc.h"
#include "msmdrm.h"
#include "fbmem.h"

#define LOG(fmt, ...) IOLog("msmgpu: " fmt "\n", ##__VA_ARGS__)

/* IOExternalMethodArguments (version 1, 32-bit kernel), as kext/msmfb/uc.c. */
struct gargs {
    uint32_t version, selector;
    ipc_port_t async_wake_port;
    void *async_reference;
    uint32_t async_reference_count;
    const uint64_t *scalar_in;
    uint32_t scalar_in_count;
    const void *struct_in;
    uint32_t struct_in_size;
    void *struct_in_desc;
    uint64_t *scalar_out;
    uint32_t scalar_out_count;
    void *struct_out;
    uint32_t struct_out_size;
    void *struct_out_desc;
};

struct guc {
    vfn *vptr;
    uint8_t base[SIZEOF_IOUSERCLIENT - sizeof(vfn *)];
    void *owner;            /* MSMGPU, while started */
    struct gbo **tab;       /* handle h is tab[h - 1] */
    uint32_t cap;
    uint32_t submits;
    int scanout;            /* claimed flip buffers (released at close) */
    uint32_t early, early_ms;
};

#define MAX_HANDLES 65536u
#define MAX_BOS     4096u
#define MAX_CMDS    64u
#define MAX_BO_SIZE (64u << 20)
/* Submits on their way before the next one waits. Without a limit a program
 * that draws faster than the GPU (the speed test's "clear only", 2026-12-22)
 * piled up unfinished frames until the 64 MB pool was gone, and Mesa crashed
 * on the refused buffer. Mesa reuses its buffers once their frame is done. */
#define MAX_AHEAD   8u

/* Minimum struct-in size (the uapi struct up to its last field) and whether
 * the struct is copied back out (Linux DRM_IOWR). 0 = no such selector. */
static const struct { uint8_t in, out; } shape[MSMGPU_SEL_COUNT] = {
    [DRM_MSM_GET_PARAM] = { sizeof(struct drm_msm_param), 1 },
    [DRM_MSM_SET_PARAM] = { sizeof(struct drm_msm_param), 0 },
    [DRM_MSM_GEM_NEW] = { sizeof(struct drm_msm_gem_new), 1 },
    [DRM_MSM_GEM_INFO] = { sizeof(struct drm_msm_gem_info), 1 },
    [DRM_MSM_GEM_CPU_PREP] = { sizeof(struct drm_msm_gem_cpu_prep), 0 },
    [DRM_MSM_GEM_CPU_FINI] = { sizeof(struct drm_msm_gem_cpu_fini), 0 },
    [DRM_MSM_GEM_SUBMIT] = { sizeof(struct drm_msm_gem_submit), 1 },
    [DRM_MSM_WAIT_FENCE] = { sizeof(struct drm_msm_wait_fence), 0 },
    [DRM_MSM_GEM_MADVISE] = { sizeof(struct drm_msm_gem_madvise), 1 },
    [DRM_MSM_SUBMITQUEUE_NEW] = { sizeof(struct drm_msm_submitqueue), 1 },
    [DRM_MSM_SUBMITQUEUE_CLOSE] = { sizeof(uint32_t), 0 },
    [DRM_MSM_SUBMITQUEUE_QUERY] = { sizeof(struct drm_msm_submitqueue_query), 1 },
    [MSMGPU_SEL_GEM_CLOSE] = { sizeof(struct drm_gem_close), 0 },
    [MSMGPU_SEL_VERSION] = { 0, 1 },
    [MSMGPU_SEL_GEM_SCANOUT] = { sizeof(struct msmgpu_scanout), 1 },
    [MSMGPU_SEL_SCANOUT_SYNC] = { sizeof(struct msmgpu_scanout_sync), 0 },
    [MSMGPU_SEL_GEM_IMPORT] = { sizeof(struct msmgpu_import), 1 },
};

IOReturn (*show_hook)(uint32_t index, uint32_t op);     /* kext/msmio/show.c */

static struct gbo *lookup(struct guc *u, uint32_t h)
{
    return (h && h <= u->cap) ? u->tab[h - 1] : 0;
}

static uint64_t deadline(const struct drm_msm_timespec *t)
{
    if (t->tv_sec < 0)
        return 0;
    if (t->tv_sec > 1000000000ll)          /* ~31 years: as good as never (and no overflow) */
        return ~0ull;
    return (uint64_t)t->tv_sec * 1000000000ull + (uint64_t)t->tv_nsec;
}

/* Table edits happen under gpu_lock, so a submit on another thread of the
 * same task never sees a half-grown table. */
static IOReturn handle_new(struct guc *u, struct gbo *bo, uint32_t *handle)
{
    for (;;) {
        gpu_lock();
        for (uint32_t i = 0; i < u->cap; i++)
            if (!u->tab[i]) {
                u->tab[i] = bo;
                gpu_unlock();
                *handle = i + 1u;
                return kIOReturnSuccess;
            }
        uint32_t ocap = u->cap, ncap = ocap ? ocap * 2u : 256u;
        gpu_unlock();
        if (ncap > MAX_HANDLES)
            return kIOReturnNoMemory;
        /* Allocated unlocked (IOMalloc may block); used only if no other
         * thread grew the table meanwhile, else tried again. */
        struct gbo **nt = IOMalloc(ncap * sizeof(*nt));
        if (!nt)
            return kIOReturnNoMemory;
        bzero(nt, ncap * sizeof(*nt));
        gpu_lock();
        if (u->cap != ocap) {
            gpu_unlock();
            IOFree(nt, ncap * sizeof(*nt));
            continue;
        }
        struct gbo **old = u->tab;
        if (ocap)
            memcpy(nt, old, ocap * sizeof(*nt));
        nt[ocap] = bo;
        u->tab = nt;
        u->cap = ncap;
        gpu_unlock();
        if (old)
            IOFree(old, ocap * sizeof(*old));
        *handle = ocap + 1u;
        return kIOReturnSuccess;
    }
}

static IOReturn get_param(struct drm_msm_param *p)
{
    if (p->pipe != MSM_PIPE_3D0)
        return kIOReturnBadArgument;
    switch (p->param) {
    case MSM_PARAM_GPU_ID:
        p->value = 306;
        return kIOReturnSuccess;
    case MSM_PARAM_GMEM_SIZE:
        p->value = 128u * 1024u;           /* Linux a3xx_catalog.c: A306 SZ_128K */
        return kIOReturnSuccess;
    case MSM_PARAM_CHIP_ID:
        p->value = 0x03000600u;            /* RBBM_HW_VERSION 00060000; Mesa patch 0001 */
        return kIOReturnSuccess;
    case MSM_PARAM_MAX_FREQ:
        p->value = gpu_hw_freq();          /* 400 MHz after gpu.c's clock_up, else XO */
        return kIOReturnSuccess;
    case MSM_PARAM_GMEM_BASE:
        p->value = 0x100000u;              /* as Linux for everything but a650 */
        return kIOReturnSuccess;
    case MSM_PARAM_PRIORITIES:
        p->value = 1;
        return kIOReturnSuccess;
    case 0x53550001u:                      /* ours: busy cycles so far, all programs (surniagl.c) */
        p->value = gpu_hw_busy_cycles();
        return kIOReturnSuccess;
#ifdef REC_REBOOT               /* test images: eight characters at a time into the crash-safe log (gpu/test/rdbench.c) */
    case 0x53550010u: {
        static char l[121];
        static unsigned n;
        for (unsigned i = 0; i < 8; i++) {
            char c = (char)(p->value >> (8u * i));
            if (c)
                l[n++] = c;
            if (n && (c == '\n' || n == sizeof l - 1u)) {
                l[n] = 0;
                gpu_ramlog(l);
                n = 0;
            }
        }
        return kIOReturnSuccess;
    }
#endif
    case MSM_PARAM_PP_PGTABLE:
    case MSM_PARAM_FAULTS:
    case MSM_PARAM_SUSPENDS:
        p->value = 0;
        return kIOReturnSuccess;
    }
    return kIOReturnBadArgument;           /* TIMESTAMP: a3xx has none in Linux either */
}

static IOReturn gem_info(struct guc *u, struct drm_msm_gem_info *r)
{
    struct gbo *bo = lookup(u, r->handle);
    if (!bo)
        return kIOReturnNotFound;
    switch (r->info) {
    case MSM_INFO_GET_OFFSET:
        r->value = (uint64_t)r->handle << MSMGPU_MMAP_SHIFT;
        return kIOReturnSuccess;
    case MSM_INFO_GET_IOVA:
        r->value = bo->phys;
        return kIOReturnSuccess;
    case MSM_INFO_GET_FLAGS:
        r->value = bo->flags;
        return kIOReturnSuccess;
    case MSM_INFO_SET_NAME:                /* debug names are not kept */
        return kIOReturnSuccess;
    }
    return kIOReturnBadArgument;
}

/*
 * Before a submit that draws into a flip buffer: that buffer is off the
 * screen. The engine asks for this at a frame's end (SCANOUT_SYNC op 0),
 * but Mesa also submits in the middle of one (a texture it must update is
 * in use, a batch is full), and that part of the frame was drawn over the
 * picture still being shown. Handles are looked up again by submit().
 */
static void wait_scanout(struct guc *u, const struct drm_msm_gem_submit_bo *ubo, uint32_t n)
{
    uint32_t want = 0;
    gpu_lock();
    for (uint32_t i = 0; i < n; i++) {
        struct gbo *bo = (ubo[i].flags & MSM_SUBMIT_BO_WRITE) ? lookup(u, ubo[i].handle) : 0;
        if (bo && bo->scan)
            want |= 1u << (bo->scan - 1u);
    }
    gpu_unlock();
    for (uint32_t k = 0; k < 2; k++) {
        if (!(want & (1u << k)))
            continue;
        uint64_t t0 = gpu_now_ns();
        fb_scanout_wait(k);
        uint32_t us = (uint32_t)((gpu_now_ns() - t0) / 1000u);
        if (us < 500u)
            continue;           /* it was off the screen already */
        u->early_ms += us / 1000u;
        if (++u->early <= 3 || u->early % 200 == 0)
            LOG("scan-out: %u submits would have drawn on the visible frame; held back %u ms in all", u->early,
                u->early_ms);
    }
}

static IOReturn submit(struct guc *u, struct drm_msm_gem_submit *s)
{
    if ((s->flags & MSM_PIPE_ID_MASK) != MSM_PIPE_3D0 ||
        (s->flags & (MSM_SUBMIT_FENCE_FD_IN | MSM_SUBMIT_FENCE_FD_OUT | MSM_SUBMIT_SYNCOBJ_IN |
                     MSM_SUBMIT_SYNCOBJ_OUT | MSM_SUBMIT_FENCE_SN_IN | MSM_SUBMIT_SUDO)) ||
        !s->nr_cmds || s->nr_cmds > MAX_CMDS || s->nr_bos > MAX_BOS)
        return kIOReturnBadArgument;
    uint32_t bo_bytes = s->nr_bos * sizeof(struct drm_msm_gem_submit_bo);
    uint32_t cmd_bytes = s->nr_cmds * sizeof(struct drm_msm_gem_submit_cmd);
    uint32_t ptr_bytes = s->nr_bos * sizeof(struct gbo *);
    struct drm_msm_gem_submit_bo *ubo = bo_bytes ? IOMalloc(bo_bytes) : 0;
    struct drm_msm_gem_submit_cmd *ucmd = IOMalloc(cmd_bytes);
    struct gbo **bos = ptr_bytes ? IOMalloc(ptr_bytes) : 0;
    IOReturn rc = kIOReturnNoMemory;
    if ((bo_bytes && (!ubo || !bos)) || !ucmd)
        goto out;
    rc = kIOReturnBadArgument;
    if ((s->bos >> 32) || (s->cmds >> 32) || (bo_bytes && copyin((uint32_t)s->bos, ubo, bo_bytes)) ||
        copyin((uint32_t)s->cmds, ucmd, cmd_bytes))
        goto out;
    if (u->scanout)
        wait_scanout(u, ubo, s->nr_bos);
    /* One submit can be 16 merged frames, each with its own uploads: with the
     * pool over half full, only one may be on its way. */
    uint32_t last = gpu_last_submitted(), ahead = gpu_pool_tight() ? 1u : MAX_AHEAD;
    if (last > ahead && !gpu_retired(last - ahead))
        gpu_wait(last - ahead, gpu_now_ns() + 1000000000ull);   /* 1 s, then on regardless */

    struct gbo *ib[MAX_CMDS];
    uint32_t off[MAX_CMDS], bytes[MAX_CMDS];
    unsigned n = 0;
    gpu_lock();
    for (uint32_t i = 0; i < s->nr_bos; i++) {
        bos[i] = lookup(u, ubo[i].handle);
        if (!bos[i]) {
            gpu_unlock();
            rc = kIOReturnNotFound;
            goto out;
        }
    }
    for (uint32_t i = 0; i < s->nr_cmds; i++) {
        const struct drm_msm_gem_submit_cmd *c = &ucmd[i];
        if (c->type == MSM_SUBMIT_CMD_IB_TARGET_BUF)
            continue;               /* reached through IBs inside the stream, as Linux */
        if ((c->type != MSM_SUBMIT_CMD_BUF && c->type != MSM_SUBMIT_CMD_CTX_RESTORE_BUF) || c->nr_relocs ||
            c->submit_idx >= s->nr_bos || (c->submit_offset | c->size) & 3u || !c->size) {
            gpu_unlock();
            goto out;
        }
        struct gbo *bo = bos[c->submit_idx];
        if (c->submit_offset >= bo->size || c->size > bo->size - c->submit_offset) {
            gpu_unlock();
            goto out;
        }
        ib[n] = bo;
        off[n] = c->submit_offset;
        bytes[n] = c->size;
        n++;
    }
    uint32_t seq = gpu_submit_locked(ib, off, bytes, n, bos, s->nr_bos);
    gpu_unlock();
    if (!seq) {
        rc = kIOReturnBusy;
        goto out;
    }
    u->submits++;
    s->fence = seq;
    s->fence_fd = -1;
    rc = kIOReturnSuccess;
out:
    if (ubo)
        IOFree(ubo, bo_bytes);
    if (ucmd)
        IOFree(ucmd, cmd_bytes);
    if (bos)
        IOFree(bos, ptr_bytes);
    return rc;
}

static IOReturn guc_externalMethod(struct guc *u, uint32_t sel, struct gargs *a, void *dispatch, void *target,
                                   void *reference)
{
    if (!u->owner || !gpu_ready())
        return kIOReturnNotReady;
    if (sel >= MSMGPU_SEL_COUNT || (!shape[sel].in && !shape[sel].out))
        return kIOReturnUnsupported;
    union {
        struct drm_msm_param param;
        struct drm_msm_gem_new gem_new;
        struct drm_msm_gem_info info;
        struct drm_msm_gem_cpu_prep prep;
        struct drm_msm_gem_cpu_fini fini;
        struct drm_msm_gem_submit submit;
        struct drm_msm_wait_fence wait;
        struct drm_msm_gem_madvise madv;
        struct drm_msm_submitqueue queue;
        struct drm_msm_submitqueue_query query;
        struct drm_gem_close close;
        struct msmgpu_version version;
        struct msmgpu_scanout scanout;
        struct msmgpu_scanout_sync ssync;
        struct msmgpu_import import;
        uint32_t id;
    } r;
    uint32_t in = shape[sel].in;
    if (a->scalar_in_count || a->struct_in_size < in || (in && !a->struct_in))
        return kIOReturnBadArgument;
    uint32_t len = sel == MSMGPU_SEL_GEM_SCANOUT ? sizeof(r.scanout) : in ? in : sizeof(r.version);
    bzero(&r, sizeof(r));
    if (in)
        memcpy(&r, a->struct_in, in);

    IOReturn rc = kIOReturnUnsupported;
    switch (sel) {
    case DRM_MSM_GET_PARAM:
        rc = get_param(&r.param);
        break;
    case DRM_MSM_SET_PARAM:                 /* SYSPROF, COMM, CMDLINE: nothing to keep */
        rc = kIOReturnSuccess;
        break;
    case DRM_MSM_GEM_NEW: {
        if (!r.gem_new.size || r.gem_new.size > MAX_BO_SIZE) {
            rc = kIOReturnBadArgument;
            break;
        }
        if (r.gem_new.flags & MSM_BO_CACHED_COHERENT) {
            rc = kIOReturnBadArgument;      /* a6xx+ only, and Mesa probes for it */
            break;
        }
        struct gbo *bo = gpu_bo_new((uint32_t)r.gem_new.size, r.gem_new.flags);
        if (!bo) {
            rc = kIOReturnNoMemory;
            break;
        }
        rc = handle_new(u, bo, &r.gem_new.handle);
        if (rc)
            gpu_bo_put(bo);
        break;
    }
    case DRM_MSM_GEM_INFO:
        rc = gem_info(u, &r.info);
        break;
    case DRM_MSM_GEM_CPU_PREP: {
        struct gbo *bo = lookup(u, r.prep.handle);
        if (!bo) {
            rc = kIOReturnNotFound;
            break;
        }
        uint32_t fence = bo->fence;
        if (r.prep.op & MSM_PREP_NOSYNC)
            rc = gpu_retired(fence) ? kIOReturnSuccess : kIOReturnBusy;
        else
            rc = gpu_wait(fence, deadline(&r.prep.timeout));
        break;
    }
    case DRM_MSM_GEM_CPU_FINI:
        rc = lookup(u, r.fini.handle) ? kIOReturnSuccess : kIOReturnNotFound;
        break;
    case DRM_MSM_GEM_SUBMIT:
        rc = submit(u, &r.submit);
        break;
    case DRM_MSM_WAIT_FENCE:
        if ((int32_t)(r.wait.fence - gpu_last_submitted()) > 0)
            rc = kIOReturnBadArgument;      /* never submitted */
        else
            rc = gpu_wait(r.wait.fence, deadline(&r.wait.timeout));
        break;
    case DRM_MSM_GEM_MADVISE:                /* nothing is purged: always retained */
        rc = lookup(u, r.madv.handle) ? kIOReturnSuccess : kIOReturnNotFound;
        r.madv.retained = 1;
        break;
    case DRM_MSM_SUBMITQUEUE_NEW:            /* one ring, one queue */
        r.queue.id = 1;
        rc = kIOReturnSuccess;
        break;
    case DRM_MSM_SUBMITQUEUE_CLOSE:
        rc = kIOReturnSuccess;
        break;
    case DRM_MSM_SUBMITQUEUE_QUERY:          /* MSM_SUBMITQUEUE_PARAM_FAULTS: none counted */
        rc = kIOReturnBadArgument;
        break;
    case MSMGPU_SEL_GEM_CLOSE: {
        gpu_lock();
        struct gbo *bo = lookup(u, r.close.handle);
        if (bo)
            u->tab[r.close.handle - 1] = 0;
        gpu_unlock();
        if (!bo) {
            rc = kIOReturnNotFound;
            break;
        }
        gpu_bo_put(bo);
        rc = kIOReturnSuccess;
        break;
    }
    case MSMGPU_SEL_GEM_SCANOUT: {
        uint32_t o[5] = { 0, 0, r.scanout.width, r.scanout.height, r.scanout.index };
        static struct gbo *mix;     /* the display driver's from now on, never freed */
        if (!mix && (mix = gpu_bo_new(2u * FB_FLIP_SLOT, MSM_BO_WC))) {
            LOG("scan-out: frames of several layers are mixed at %08x", mix->phys);
            fb_scanout_mix(mix->phys);
        }
        if (fb_scanout_claim(r.scanout.surface_id, o)) {
            rc = kIOReturnNotFound;
            break;
        }
        struct gbo *bo = gpu_bo_wrap(o[0], o[1] * o[3]);
        if (!bo) {
            rc = kIOReturnNoMemory;
            break;
        }
        rc = handle_new(u, bo, &r.scanout.handle);
        if (rc) {
            gpu_bo_put(bo);
            break;
        }
        bo->scan = o[4] + 1u;
        u->scanout = 1;
        LOG("scan-out: surface %u renders into flip buffer %u at %08x (pitch %u, %ux%u), handle %u",
            r.scanout.surface_id, o[4], o[0], o[1], o[2], o[3], r.scanout.handle);
        r.scanout.pitch = o[1];
        r.scanout.width = o[2];
        r.scanout.height = o[3];
        r.scanout.index = o[4];
        break;
    }
    case MSMGPU_SEL_SCANOUT_SYNC:
        if (r.ssync.op > 1u) {
            rc = show_hook ? show_hook(r.ssync.index, r.ssync.op) : kIOReturnUnsupported;
            break;
        }
        if (!u->scanout || r.ssync.index > 1u) {
            rc = kIOReturnBadArgument;
            break;
        }
        if (r.ssync.op == 0) {
            fb_scanout_wait(r.ssync.index);
        } else {
            fb_scanout_fence(r.ssync.index, gpu_last_submitted(), gpu_retired);
        }
        rc = kIOReturnSuccess;  /* run C20: left unset, so the engine saw a refusal */
        break;
    case MSMGPU_SEL_GEM_IMPORT: {
        struct gbo *bo = 0;
        rc = gpu_import(&r.import, &bo);
        if (rc)
            break;
        rc = handle_new(u, bo, &r.import.handle);
        if (rc)
            gpu_bo_put(bo);
        break;
    }
    case MSMGPU_SEL_VERSION:
        r.version.major = MSMGPU_VERSION_MAJOR;
        r.version.minor = MSMGPU_VERSION_MINOR;
        r.version.patch = MSMGPU_VERSION_PATCH;
        rc = kIOReturnSuccess;
        break;
    }

    a->scalar_out_count = 0;
    if (rc == kIOReturnSuccess && shape[sel].out) {
        if (!a->struct_out || a->struct_out_size < len)
            return kIOReturnBadArgument;
        memcpy(a->struct_out, &r, len);
        a->struct_out_size = len;
    } else {
        a->struct_out_size = 0;
    }
    return rc;
}

static IOReturn guc_clientMemoryForType(struct guc *u, uint32_t type, IOOptionBits *options, void **memory)
{
    gpu_lock();
    struct gbo *bo = u->owner ? lookup(u, type) : 0;
    if (bo && bo->import)
        bo = 0;                 /* its address means nothing to the CPU */
    uint32_t phys = bo ? bo->phys : 0, size = bo ? bo->size : 0;
    gpu_unlock();
    if (!bo)
        return kIOReturnNotFound;
    void *md = IOMemoryDescriptor_withPhysicalAddress(phys, size, kIODirectionInOut);
    if (!md)
        return kIOReturnNoMemory;
    *options = kIOMapWriteCombineCache;    /* the caller's cache bits replace these (msmdrm.h) */
    *memory = md;                          /* released by IOUserClient::mapClientMemory */
    return kIOReturnSuccess;
}

static void close_all(struct guc *u)
{
    if (u->scanout) {
        fb_scanout_release();
        u->scanout = 0;
    }
    gpu_lock();
    struct gbo **tab = u->tab;
    uint32_t cap = u->cap;
    u->tab = 0;
    u->cap = 0;
    gpu_unlock();
    for (uint32_t i = 0; i < cap; i++)
        gpu_bo_put(tab[i]);
    if (tab)
        IOFree(tab, cap * sizeof(*tab));
}

static IOReturn guc_clientClose(struct guc *u)
{
    close_all(u);
    u->owner = 0;
    IOService_terminate(u, 0);
    return kIOReturnSuccess;
}

static int guc_start(struct guc *u, void *provider)
{
    if (!IOService_start(u, provider))
        return 0;
    u->owner = provider;
    return 1;
}

static void guc_free(struct guc *u)
{
    close_all(u);
    IOUserClient_free(u);
}

/* ---- class plumbing ---- */

static struct { vfn *vptr; uint32_t fields[5]; } guc_meta;
static vfn guc_meta_vt[VT_META_SLOTS];
static vfn guc_vt[VT_IOUSERCLIENT_SLOTS];

static const void *guc_getMetaClass(const void *self) { return &guc_meta; }

static struct guc *guc_d1(struct guc *u)
{
    IOUserClient_dtor(u);
    return u;
}

static void guc_d0(struct guc *u)
{
    IOUserClient_dtor(u);
    OSObject_delete(u, sizeof(*u));
}

void *gpuuc_alloc(void)
{
    struct guc *u = OSObject_new(sizeof(*u));
    if (!u)
        return 0;
    bzero(u, sizeof(*u));
    IOUserClient_ctor(u, &guc_meta);
    u->vptr = guc_vt;
    OSMetaClass_instanceConstructed(&guc_meta);
    return u;
}

static void *guc_meta_alloc(const void *meta) { return gpuuc_alloc(); }

void gpuuc_meta_init(void)
{
    vfn *base = VT_SLOTS(IOUserClient_vtable);
    for (int i = 0; i < VT_IOUSERCLIENT_SLOTS; i++)
        guc_vt[i] = base[i];
    guc_vt[VT_D1] = (vfn)guc_d1;
    guc_vt[VT_D0] = (vfn)guc_d0;
    guc_vt[VT_GETMETACLASS] = (vfn)guc_getMetaClass;
    guc_vt[VT_FREE] = (vfn)guc_free;
    guc_vt[VT_START] = (vfn)guc_start;
    guc_vt[VT_EXTERNALMETHOD] = (vfn)guc_externalMethod;
    guc_vt[VT_CLIENTCLOSE] = (vfn)guc_clientClose;
    guc_vt[VT_CLIENTMEMORYFORTYPE] = (vfn)guc_clientMemoryForType;

    vfn *mvt = VT_SLOTS(OSMetaClass_vtable);
    for (int i = 0; i < VT_META_SLOTS; i++)
        guc_meta_vt[i] = mvt[i];
    guc_meta_vt[VT_META_ALLOC] = (vfn)guc_meta_alloc;
    OSMetaClass_ctor(&guc_meta, "MSMGPUClient", IOUserClient_gMetaClass, sizeof(struct guc));
    guc_meta.vptr = guc_meta_vt;
}

void gpuuc_meta_fini(void)
{
    OSMetaClass_dtor(&guc_meta);
}

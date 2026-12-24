/*
 * MSMGPU's user-client ABI (GPU plan step 2): Linux's msm DRM ioctls, so
 * that Mesa's freedreno msm backend runs unchanged over a thin libdrm
 * stand-in (gpu/drm, step 3).
 *
 * IOConnectCallStructMethod(conn, selector, &req, sizeof req, &req, &size):
 *   selector = the DRM_MSM_* command number (0x00-0x0C), or one of the two
 *   generic DRM ioctls freedreno uses (MSMGPU_SEL_*), and req = the uapi
 *   struct below. Commands that only write (Linux DRM_IOW) take no struct out.
 *   The IOReturn carries the errno: kIOReturnBadArgument EINVAL,
 *   kIOReturnNoMemory ENOMEM, kIOReturnNotFound ENOENT, kIOReturnBusy EBUSY,
 *   kIOReturnTimeout ETIMEDOUT, kIOReturnUnsupported EINVAL.
 * Buffers are mapped with IOConnectMapMemory(conn, handle, mach_task_self(),
 * &addr, &size, kIOMapAnywhere | kIOMapWriteCombineCache): the GPU is not
 * cache coherent, so the mapping must be write-combined (uncached).
 * MSM_INFO_GET_OFFSET returns handle << 12, the token the stand-in's mmap
 * turns back into the handle.
 *
 * The structs and constants are those of Linux's include/uapi/drm/msm_drm.h
 * (MIT, Copyright (C) 2013 Red Hat), with 64-bit fields 4-byte aligned:
 * Apple's armv7 ABI, which Mesa is built with. Only the trailing padding of
 * drm_msm_wait_fence differs from Linux's (28 bytes here, 32 there), and the
 * kernel accepts either size.
 *
 * Plain C, fixed sizes: shared by the kext (arm-none-eabi-gcc) and user
 * space (Apple clang).
 */
#ifndef MSMDRM_H
#define MSMDRM_H

#include <stdint.h>

typedef uint64_t msm_u64 __attribute__((aligned(4)));
typedef int64_t msm_s64 __attribute__((aligned(4)));

#define MSMGPU_CLASS          "MSMGPU"
#define MSMGPU_DRIVER_NAME    "msm"
#define MSMGPU_VERSION_MAJOR  1
#define MSMGPU_VERSION_MINOR  7     /* Mesa: >= 4 softpin submits (no relocs), >= 3 submit queues */
#define MSMGPU_VERSION_PATCH  0

/* Selectors past the msm commands: the generic DRM ioctls freedreno uses. */
#define MSMGPU_SEL_GEM_CLOSE  0x40  /* struct drm_gem_close, in */
#define MSMGPU_SEL_VERSION    0x41  /* struct msmgpu_version, out */
#define MSMGPU_SEL_GEM_SCANOUT 0x42 /* struct msmgpu_scanout, in/out */
#define MSMGPU_SEL_SCANOUT_SYNC 0x43 /* struct msmgpu_scanout_sync, in */
#define MSMGPU_SEL_GEM_IMPORT 0x44  /* struct msmgpu_import, in/out */
#define MSMGPU_SEL_COUNT      0x45

#define MSMGPU_MMAP_SHIFT     12    /* MSM_INFO_GET_OFFSET = handle << 12 */

struct msmgpu_version {
    uint32_t major, minor, patch;
};

/* A display surface (IOSurface id) rendered straight into a flip buffer:
 * a buffer handle for that memory, its row pitch and size (kext/msmfb's
 * fb_scanout_claim; GPU plan step 5). */
struct msmgpu_scanout {
    uint32_t surface_id;                    /* in */
    uint32_t handle, pitch;                 /* out */
    uint32_t width, height;                 /* in: the surface's size, which must be the display's */
    uint32_t index;                         /* in: the buffer wanted if new; out: the flip buffer */
};

/* Pipelined scan-out frames: op 0 waits until flip buffer `index` is off
 * the screen (its previous flip done); op 1 marks the frame just submitted
 * for it: msmfb flips to it once the GPU has finished what was submitted. */
struct msmgpu_scanout_sync {
    uint32_t index, op;
};

/* An IOSurface's own pages as a GPU buffer (GPU plan N2, N4; import.c).
 * write 1: the caller's GPU will draw into it. write 0: only a surface that
 * a GPU draws into (someone holds a write import): the others are written by
 * the CPU through its cache, and are copied. kIOReturnNotFound otherwise. */
#define UP_W 540u
#define UP_H 960u
#define UP_PITCH 2176u
#define UP_N 4u
struct msmgpu_import {
    uint32_t surface_id, write;             /* in; write 2: a UP_W x UP_H picture, turned upright, in memory the
                                             * display can show. Out: 2 for such a one, also to readers. */
    uint32_t handle, pitch, width, height;  /* out; width, height with write: also in, the size of the
                                             * picture drawn into the surface (0: the surface's). Out: that. */
};

#ifndef _DRM_H_                 /* Linux's drm.h (Mesa's drm-uapi) has the same struct */
struct drm_gem_close {
    uint32_t handle;
    uint32_t pad;
};
#endif

#define MSM_PIPE_NONE        0x00
#define MSM_PIPE_2D0         0x01
#define MSM_PIPE_2D1         0x02
#define MSM_PIPE_3D0         0x10
#define MSM_PIPE_ID_MASK     0xffff

struct drm_msm_timespec {
    msm_s64 tv_sec;
    msm_s64 tv_nsec;
};

#define MSM_PARAM_GPU_ID     0x01
#define MSM_PARAM_GMEM_SIZE  0x02
#define MSM_PARAM_CHIP_ID    0x03
#define MSM_PARAM_MAX_FREQ   0x04
#define MSM_PARAM_TIMESTAMP  0x05
#define MSM_PARAM_GMEM_BASE  0x06
#define MSM_PARAM_PRIORITIES 0x07
#define MSM_PARAM_PP_PGTABLE 0x08
#define MSM_PARAM_FAULTS     0x09
#define MSM_PARAM_SUSPENDS   0x0a
#define MSM_PARAM_SYSPROF    0x0b
#define MSM_PARAM_COMM       0x0c
#define MSM_PARAM_CMDLINE    0x0d
#define MSM_PARAM_VA_START   0x0e
#define MSM_PARAM_VA_SIZE    0x0f

struct drm_msm_param {
    uint32_t pipe;
    uint32_t param;
    msm_u64 value;
    uint32_t len;
    uint32_t pad;
};

#define MSM_BO_SCANOUT         0x00000001
#define MSM_BO_GPU_READONLY    0x00000002
#define MSM_BO_CACHE_MASK      0x000f0000
#define MSM_BO_CACHED          0x00010000
#define MSM_BO_WC              0x00020000
#define MSM_BO_UNCACHED        0x00040000
#define MSM_BO_CACHED_COHERENT 0x00080000

struct drm_msm_gem_new {
    msm_u64 size;
    uint32_t flags;
    uint32_t handle;
};

#define MSM_INFO_GET_OFFSET   0x00
#define MSM_INFO_GET_IOVA     0x01
#define MSM_INFO_SET_NAME     0x02
#define MSM_INFO_GET_NAME     0x03
#define MSM_INFO_SET_IOVA     0x04
#define MSM_INFO_GET_FLAGS    0x05
#define MSM_INFO_SET_METADATA 0x06
#define MSM_INFO_GET_METADATA 0x07

struct drm_msm_gem_info {
    uint32_t handle;
    uint32_t info;
    msm_u64 value;
    uint32_t len;
    uint32_t pad;
};

#define MSM_PREP_READ   0x01
#define MSM_PREP_WRITE  0x02
#define MSM_PREP_NOSYNC 0x04
#define MSM_PREP_BOOST  0x08

struct drm_msm_gem_cpu_prep {
    uint32_t handle;
    uint32_t op;
    struct drm_msm_timespec timeout;
};

struct drm_msm_gem_cpu_fini {
    uint32_t handle;
};

#define MSM_SUBMIT_CMD_BUF             0x0001
#define MSM_SUBMIT_CMD_IB_TARGET_BUF   0x0002
#define MSM_SUBMIT_CMD_CTX_RESTORE_BUF 0x0003

struct drm_msm_gem_submit_cmd {
    uint32_t type;
    uint32_t submit_idx;
    uint32_t submit_offset;
    uint32_t size;          /* bytes */
    uint32_t pad;
    uint32_t nr_relocs;
    msm_u64 relocs;
};

#define MSM_SUBMIT_BO_READ        0x0001
#define MSM_SUBMIT_BO_WRITE       0x0002
#define MSM_SUBMIT_BO_DUMP        0x0004
#define MSM_SUBMIT_BO_NO_IMPLICIT 0x0008

struct drm_msm_gem_submit_bo {
    uint32_t flags;
    uint32_t handle;
    msm_u64 presumed;
};

#define MSM_SUBMIT_NO_IMPLICIT   0x80000000
#define MSM_SUBMIT_FENCE_FD_IN   0x40000000
#define MSM_SUBMIT_FENCE_FD_OUT  0x20000000
#define MSM_SUBMIT_SUDO          0x10000000
#define MSM_SUBMIT_SYNCOBJ_IN    0x08000000
#define MSM_SUBMIT_SYNCOBJ_OUT   0x04000000
#define MSM_SUBMIT_FENCE_SN_IN   0x02000000

struct drm_msm_gem_submit {
    uint32_t flags;
    uint32_t fence;
    uint32_t nr_bos;
    uint32_t nr_cmds;
    msm_u64 bos;
    msm_u64 cmds;
    int32_t fence_fd;
    uint32_t queueid;
    msm_u64 in_syncobjs;
    msm_u64 out_syncobjs;
    uint32_t nr_in_syncobjs;
    uint32_t nr_out_syncobjs;
    uint32_t syncobj_stride;
    uint32_t pad;
};

struct drm_msm_wait_fence {
    uint32_t fence;
    uint32_t flags;
    struct drm_msm_timespec timeout;   /* absolute, CLOCK_MONOTONIC (mach_absolute_time in ns) */
    uint32_t queueid;
};

#define MSM_MADV_WILLNEED 0
#define MSM_MADV_DONTNEED 1

struct drm_msm_gem_madvise {
    uint32_t handle;
    uint32_t madv;
    uint32_t retained;
};

struct drm_msm_submitqueue {
    uint32_t flags;
    uint32_t prio;
    uint32_t id;
};

struct drm_msm_submitqueue_query {
    msm_u64 data;
    uint32_t id;
    uint32_t param;
    uint32_t len;
    uint32_t pad;
};

#define DRM_MSM_GET_PARAM         0x00
#define DRM_MSM_SET_PARAM         0x01
#define DRM_MSM_GEM_NEW           0x02
#define DRM_MSM_GEM_INFO          0x03
#define DRM_MSM_GEM_CPU_PREP      0x04
#define DRM_MSM_GEM_CPU_FINI      0x05
#define DRM_MSM_GEM_SUBMIT        0x06
#define DRM_MSM_WAIT_FENCE        0x07
#define DRM_MSM_GEM_MADVISE       0x08
#define DRM_MSM_SUBMITQUEUE_NEW   0x0A
#define DRM_MSM_SUBMITQUEUE_CLOSE 0x0B
#define DRM_MSM_SUBMITQUEUE_QUERY 0x0C

_Static_assert(sizeof(struct drm_msm_param) == 24, "param");
_Static_assert(sizeof(struct drm_msm_gem_new) == 16, "gem_new");
_Static_assert(sizeof(struct drm_msm_gem_info) == 24, "gem_info");
_Static_assert(sizeof(struct drm_msm_gem_cpu_prep) == 24, "cpu_prep");
_Static_assert(sizeof(struct drm_msm_gem_submit_cmd) == 32, "submit_cmd");
_Static_assert(sizeof(struct drm_msm_gem_submit_bo) == 16, "submit_bo");
_Static_assert(sizeof(struct drm_msm_gem_submit) == 72, "submit");
_Static_assert(sizeof(struct drm_msm_wait_fence) == 28, "wait_fence");
_Static_assert(sizeof(struct drm_msm_submitqueue_query) == 24, "submitqueue_query");

#endif

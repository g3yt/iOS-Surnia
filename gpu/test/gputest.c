/*
 * gputest: MSMGPU's user client from user space (GPU plan step 2), run once
 * at boot by launchd (org.surnia.gputest.plist), the results in
 * /private/var/surnia-gputest.txt (tools/sd_update.sh collects it).
 *
 *  1. the version and the params Mesa reads (GPU id, chip id, GMEM);
 *  2. two buffers, mapped write-combined into this process;
 *  3. a command stream written from here (two CP_MEM_WRITEs into the second
 *     buffer), submitted, its fence waited for, the writes read back;
 *  4. 1000 submits of a one-NOP stream, then one wait: submit cost and GPU
 *     turnaround;
 *  5. an 8 MB buffer (allocation, zeroing, mapping);
 *  6. buffers closed; a closed handle must be refused.
 *
 * Built by gpu/toolchain/ios6-cc against the iOS 6 stubs (make gputest).
 * IOKit has no headers here, so its few calls are declared below.
 */
#include <errno.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "../../kext/msmaudio/msmdrm.h"

typedef mach_port_t io_object_t;
typedef const void *CFMutableDictionaryRef;
extern const mach_port_t kIOMasterPortDefault;
CFMutableDictionaryRef IOServiceMatching(const char *name);
io_object_t IOServiceGetMatchingService(mach_port_t master, CFMutableDictionaryRef matching);
kern_return_t IOServiceOpen(io_object_t service, task_port_t task, uint32_t type, mach_port_t *conn);
kern_return_t IOServiceClose(mach_port_t conn);
kern_return_t IOObjectRelease(io_object_t o);
kern_return_t IOConnectCallStructMethod(mach_port_t conn, uint32_t selector, const void *in, size_t in_size,
                                        void *out, size_t *out_size);
kern_return_t IOConnectMapMemory(mach_port_t conn, uint32_t type, task_port_t task, vm_address_t *addr,
                                 vm_size_t *size, uint32_t options);
kern_return_t IOConnectUnmapMemory(mach_port_t conn, uint32_t type, task_port_t task, vm_address_t addr);
#define kIOMapAnywhere          0x1u
#define kIOMapWriteCombineCache 0x400u

#define LOGFILE "/private/var/surnia-gputest.txt"
static FILE *out;
static int failures;

static void say(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(out, fmt, ap);
    va_end(ap);
    fputc('\n', out);
    fflush(out);
}

#define CHECK(cond, ...)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            failures++;                                                                            \
            say("FAIL %s:%d: " #cond, __FILE__, __LINE__);                                         \
            say(__VA_ARGS__);                                                                      \
        }                                                                                          \
    } while (0)

static mach_port_t conn;

static kern_return_t call(uint32_t sel, void *req, size_t in, int out_too)
{
    size_t osize = out_too ? in : 0;
    return IOConnectCallStructMethod(conn, sel, req, in, out_too ? req : NULL, out_too ? &osize : NULL);
}

static uint64_t now_ns(void)
{
    static mach_timebase_info_data_t tb;
    if (!tb.denom)
        mach_timebase_info(&tb);
    uint64_t t = mach_absolute_time();
    return t / tb.denom * tb.numer + (t % tb.denom) * tb.numer / tb.denom;
}

static uint64_t param(uint32_t p)
{
    struct drm_msm_param r = { .pipe = MSM_PIPE_3D0, .param = p };
    kern_return_t kr = call(DRM_MSM_GET_PARAM, &r, sizeof r, 1);
    if (kr) {
        say("param %u: error %08x", p, kr);
        return ~0ull;
    }
    return r.value;
}

struct buf {
    uint32_t handle, iova, size;
    volatile uint32_t *map;
};

static int buf_new(struct buf *b, uint32_t size)
{
    memset(b, 0, sizeof *b);
    struct drm_msm_gem_new n = { .size = size, .flags = MSM_BO_WC };
    kern_return_t kr = call(DRM_MSM_GEM_NEW, &n, sizeof n, 1);
    if (kr) {
        say("GEM_NEW %u: error %08x", size, kr);
        return -1;
    }
    b->handle = n.handle;
    b->size = size;
    struct drm_msm_gem_info i = { .handle = n.handle, .info = MSM_INFO_GET_IOVA };
    kr = call(DRM_MSM_GEM_INFO, &i, sizeof i, 1);
    if (kr) {
        say("GET_IOVA: error %08x", kr);
        return -1;
    }
    b->iova = (uint32_t)i.value;
    vm_address_t addr = 0;
    vm_size_t len = 0;
    kr = IOConnectMapMemory(conn, b->handle, mach_task_self(), &addr, &len,
                            kIOMapAnywhere | kIOMapWriteCombineCache);
    if (kr) {
        say("map handle %u: error %08x", b->handle, kr);
        return -1;
    }
    b->map = (volatile uint32_t *)addr;
    return 0;
}

static void buf_close(struct buf *b)
{
    if (b->map)
        IOConnectUnmapMemory(conn, b->handle, mach_task_self(), (vm_address_t)b->map);
    struct drm_gem_close c = { .handle = b->handle };
    call(MSMGPU_SEL_GEM_CLOSE, &c, sizeof c, 0);
    b->map = NULL;
}

static uint32_t submit(struct buf *ib, uint32_t bytes, struct buf *other)
{
    struct drm_msm_gem_submit_bo bos[2] = { { MSM_SUBMIT_BO_READ, ib->handle, 0 },
                                            { MSM_SUBMIT_BO_WRITE, other ? other->handle : 0, 0 } };
    struct drm_msm_gem_submit_cmd cmd = { .type = MSM_SUBMIT_CMD_BUF, .submit_idx = 0, .size = bytes };
    struct drm_msm_gem_submit s = {
        .flags = MSM_PIPE_3D0,
        .nr_bos = other ? 2 : 1,
        .nr_cmds = 1,
        .bos = (uintptr_t)bos,
        .cmds = (uintptr_t)&cmd,
        .queueid = 1,
    };
    kern_return_t kr = call(DRM_MSM_GEM_SUBMIT, &s, sizeof s, 1);
    if (kr) {
        say("SUBMIT: error %08x", kr);
        return 0;
    }
    return s.fence;
}

static kern_return_t wait_fence(uint32_t fence, uint64_t ms)
{
    uint64_t d = now_ns() + ms * 1000000ull;
    struct drm_msm_wait_fence w = { .fence = fence, .queueid = 1 };
    w.timeout.tv_sec = (int64_t)(d / 1000000000ull);
    w.timeout.tv_nsec = (int64_t)(d % 1000000000ull);
    return call(DRM_MSM_WAIT_FENCE, &w, sizeof w, 0);
}

#define PKT3(op, n) (0xC0000000u | (((n) - 1u) << 16) | ((op) << 8))
#define CP_NOP       0x10u
#define CP_MEM_WRITE 0x3du

int main(void)
{
    out = fopen(LOGFILE, "w");
    if (!out)
        return 1;
    say("gputest: MSMGPU user client (GPU plan step 2)");

    io_object_t svc = IOServiceGetMatchingService(kIOMasterPortDefault, IOServiceMatching(MSMGPU_CLASS));
    if (!svc) {
        say("FAIL: no MSMGPU service");
        return 1;
    }
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
    IOObjectRelease(svc);
    if (kr) {
        say("FAIL: IOServiceOpen %08x", kr);
        return 1;
    }

    /* 1 */
    struct msmgpu_version v = { 0 };
    size_t vs = sizeof v;
    kr = IOConnectCallStructMethod(conn, MSMGPU_SEL_VERSION, NULL, 0, &v, &vs);
    say("1. version %08x: %s %u.%u.%u; gpu id %llu, chip id %08llx, gmem %llu KB, max freq %llu Hz", kr,
        MSMGPU_DRIVER_NAME, v.major, v.minor, v.patch, param(MSM_PARAM_GPU_ID), param(MSM_PARAM_CHIP_ID),
        param(MSM_PARAM_GMEM_SIZE) / 1024, param(MSM_PARAM_MAX_FREQ));
    CHECK(!kr && v.major == 1 && param(MSM_PARAM_CHIP_ID) == 0x03000600u, "version or chip id");

    /* 2 */
    struct buf ib, dst;
    if (buf_new(&ib, 4096) || buf_new(&dst, 4096)) {
        say("FAIL: buffers");
        return 1;
    }
    say("2. ib handle %u iova %08x map %p; dst handle %u iova %08x map %p; dst[0] %08x (new buffers are zeroed)",
        ib.handle, ib.iova, (void *)ib.map, dst.handle, dst.iova, (void *)dst.map, dst.map[0]);
    CHECK(dst.map[0] == 0 && dst.map[1023] == 0, "dst not zeroed");

    /* 3 */
    uint32_t n = 0;
    ib.map[n++] = PKT3(CP_MEM_WRITE, 2u);
    ib.map[n++] = dst.iova + 16u;
    ib.map[n++] = 0xABCD0001u;
    ib.map[n++] = PKT3(CP_MEM_WRITE, 2u);
    ib.map[n++] = dst.iova + 4092u;
    ib.map[n++] = 0xABCD0002u;
    __asm__ volatile("dsb sy" ::: "memory");
    uint64_t t0 = now_ns();
    uint32_t f = submit(&ib, n * 4u, &dst);
    kr = f ? wait_fence(f, 1000) : 1;
    uint64_t t1 = now_ns();
    say("3. fence %u, wait %08x after %llu us: dst[4] %08x dst[1023] %08x", f, kr, (t1 - t0) / 1000,
        dst.map[4], dst.map[1023]);
    CHECK(f && !kr && dst.map[4] == 0xABCD0001u && dst.map[1023] == 0xABCD0002u, "GPU writes from a user stream");

    /* 4 */
    ib.map[0] = PKT3(CP_NOP, 1u);
    ib.map[1] = 0;
    __asm__ volatile("dsb sy" ::: "memory");
    uint32_t last = 0;
    t0 = now_ns();
    for (int i = 0; i < 1000; i++)
        if (!(last = submit(&ib, 8, NULL)))
            break;
    t1 = now_ns();
    kr = last ? wait_fence(last, 5000) : 1;
    uint64_t t2 = now_ns();
    say("4. 1000 submits in %llu us (%llu us each), last fence %u retired %llu us later (%08x)", (t1 - t0) / 1000,
        (t1 - t0) / 1000000, last, (t2 - t1) / 1000, kr);
    CHECK(last && !kr, "1000 submits");

    /* 5 */
    struct buf big;
    t0 = now_ns();
    int bigok = !buf_new(&big, 8u << 20);
    t1 = now_ns();
    if (bigok) {
        uint32_t sum = 0;
        for (uint32_t i = 0; i < (8u << 20) / 4u; i += 1024)
            sum |= big.map[i];
        say("5. 8 MB buffer at %08x in %llu us, zeroed %s", big.iova, (t1 - t0) / 1000, sum ? "NO" : "yes");
        CHECK(!sum, "8 MB buffer zeroed");
        buf_close(&big);
    } else {
        CHECK(bigok, "8 MB buffer");
    }

    /* 6 */
    uint32_t closed = dst.handle;
    buf_close(&ib);
    buf_close(&dst);
    struct drm_msm_gem_info i = { .handle = closed, .info = MSM_INFO_GET_IOVA };
    kr = call(DRM_MSM_GEM_INFO, &i, sizeof i, 1);
    say("6. closed handle %u: %08x", closed, kr);
    CHECK(kr != 0, "closed handle still answers");

    IOServiceClose(conn);
    say("gputest: %s (%d failures)", failures ? "FAILED" : "ALL OK", failures);
    fclose(out);
    return failures != 0;
}

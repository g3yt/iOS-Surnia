/*
 * libdrm for surnia (GPU plan step 3): the libdrm calls Mesa's freedreno
 * makes, served by MSMGPU's user client (kext/msmaudio/gpuuc.c) through
 * IOKit. The kernel speaks Linux's msm DRM ABI (msmdrm.h), so this layer is
 * thin:
 *
 *  - an fd stands for a connection: drmSurniaOpen opens MSMGPU and a pipe,
 *    whose read end is the fd. Connections are found by the pipe's
 *    identity (fstat st_dev/st_ino), not the fd number: Mesa works on a
 *    dup() of the fd it is given (fd_device_new_dup; run G3a failed on the
 *    number), and every dup of the pipe has the same identity;
 *  - drmIoctl / drmCommandWrite[Read]: DRM_COMMAND_BASE + n is selector n,
 *    the generic GEM_CLOSE is MSMGPU_SEL_GEM_CLOSE, the struct goes in (and
 *    back out for IOWR ioctls); the IOReturn becomes an errno;
 *  - drmGetVersion from the kernel (msm 1.7);
 *  - buffer mapping (drmSurniaMap/Unmap, Mesa patch 0005): the mmap offset
 *    is handle << 12; IOConnectMapMemory write-combined (the GPU is not
 *    cache coherent);
 *  - what iOS has no counterpart for (dma-buf, syncobjs, device nodes)
 *    fails with the errno Linux gives for a kernel without it.
 */
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioccom.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "xf86drm.h"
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

#define kIOReturnNoMemory     0xe00002bdu
#define kIOReturnBadArgument  0xe00002c2u
#define kIOReturnNotFound     0xe00002f0u
#define kIOReturnBusy         0xe00002d5u
#define kIOReturnTimeout      0xe00002d6u
#define kIOReturnUnsupported  0xe00002c7u
#define kIOReturnNotReady     0xe00002d8u

#define DRM_GEM_CLOSE_NR  0x09
#define DRM_CMD_BASE      0x40

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct { dev_t dev; ino_t ino; mach_port_t conn; } conns[8];
struct mapping { vm_address_t addr; uint32_t handle; mach_port_t conn; };
static struct mapping *maps;
static unsigned nmaps, capmaps;

static mach_port_t conn_of(int fd)
{
    struct stat st;
    if (fstat(fd, &st))
        return 0;
    mach_port_t c = 0;
    pthread_mutex_lock(&lock);
    for (unsigned i = 0; i < sizeof conns / sizeof conns[0]; i++)
        if (conns[i].conn && conns[i].dev == st.st_dev && conns[i].ino == st.st_ino)
            c = conns[i].conn;
    pthread_mutex_unlock(&lock);
    return c;
}

static int to_errno(kern_return_t kr)
{
    switch ((uint32_t)kr) {
    case 0: return 0;
    case kIOReturnNoMemory: return ENOMEM;
    case kIOReturnNotFound: return ENOENT;
    case kIOReturnBusy: return EBUSY;
    case kIOReturnTimeout: return ETIMEDOUT;
    case kIOReturnNotReady: return ENODEV;
    default: return EINVAL;
    }
}

/* One call; returns 0 or -errno. */
static int call(int fd, uint32_t sel, void *data, size_t size, int out)
{
    mach_port_t c = conn_of(fd);
    if (!c)
        return -EBADF;
    size_t osize = size;
    kern_return_t kr = IOConnectCallStructMethod(c, sel, data, size, out ? data : NULL, out ? &osize : NULL);
    return -to_errno(kr);
}

int drmSurniaOpen(void)
{
    io_object_t svc = IOServiceGetMatchingService(kIOMasterPortDefault, IOServiceMatching(MSMGPU_CLASS));
    if (!svc) {
        errno = ENODEV;
        return -1;
    }
    mach_port_t c = 0;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &c);
    IOObjectRelease(svc);
    if (kr) {
        errno = to_errno(kr);
        return -1;
    }
    int p[2];
    struct stat st;
    if (pipe(p)) {
        IOServiceClose(c);
        return -1;
    }
    close(p[1]);
    int fd = p[0];
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    if (fstat(fd, &st)) {
        close(fd);
        IOServiceClose(c);
        return -1;
    }
    pthread_mutex_lock(&lock);
    for (unsigned i = 0; i < sizeof conns / sizeof conns[0]; i++)
        if (!conns[i].conn) {
            conns[i].dev = st.st_dev;
            conns[i].ino = st.st_ino;
            conns[i].conn = c;
            pthread_mutex_unlock(&lock);
            return fd;
        }
    pthread_mutex_unlock(&lock);
    close(fd);
    IOServiceClose(c);
    errno = EMFILE;
    return -1;
}

int drmOpenWithType(const char *name, const char *busid, int type)
{
    (void)busid;
    (void)type;
    if (name && strcmp(name, MSMGPU_DRIVER_NAME)) {
        errno = ENODEV;
        return -1;
    }
    return drmSurniaOpen();
}

int drmIoctl(int fd, unsigned long request, void *arg)
{
    unsigned nr = request & 0xff;
    size_t size = IOCPARM_LEN(request);
    int out = (request & IOC_OUT) != 0, rc;
    if (nr >= DRM_CMD_BASE)
        rc = call(fd, nr - DRM_CMD_BASE, arg, size, out);
    else if (nr == DRM_GEM_CLOSE_NR)
        rc = call(fd, MSMGPU_SEL_GEM_CLOSE, arg, sizeof(struct drm_gem_close), 0);
    else
        rc = -EINVAL;           /* GEM_OPEN, GEM_FLINK, ...: no sharing between processes yet */
    if (rc) {
        errno = -rc;
        return -1;
    }
    return 0;
}

int drmCommandWrite(int fd, unsigned long index, void *data, unsigned long size)
{
    return call(fd, (uint32_t)index, data, size, 0);
}

int drmCommandWriteRead(int fd, unsigned long index, void *data, unsigned long size)
{
    return call(fd, (uint32_t)index, data, size, 1);
}

drmVersionPtr drmGetVersion(int fd)
{
    struct msmgpu_version v;
    size_t vs = sizeof v;
    mach_port_t c = conn_of(fd);
    if (!c || IOConnectCallStructMethod(c, MSMGPU_SEL_VERSION, NULL, 0, &v, &vs)) {
        errno = ENODEV;
        return NULL;
    }
    drmVersionPtr r = calloc(1, sizeof(*r));
    if (!r)
        return NULL;
    r->version_major = (int)v.major;
    r->version_minor = (int)v.minor;
    r->version_patchlevel = (int)v.patch;
    r->name = strdup(MSMGPU_DRIVER_NAME);
    r->name_len = (int)strlen(MSMGPU_DRIVER_NAME);
    r->date = strdup("20261219");
    r->date_len = 8;
    r->desc = strdup("surnia MSMGPU (Adreno 306)");
    r->desc_len = (int)strlen(r->desc);
    return r;
}

void drmFreeVersion(drmVersionPtr v)
{
    if (!v)
        return;
    free(v->name);
    free(v->date);
    free(v->desc);
    free(v);
}

int drmGetCap(int fd, uint64_t capability, uint64_t *value)
{
    (void)fd;
    (void)capability;
    *value = 0;                 /* DRM_CAP_SYNCOBJ and the rest: not there */
    return 0;
}

int drmGetMagic(int fd, drm_magic_t *magic)
{
    (void)fd;
    *magic = 0;
    return -EINVAL;
}

/* ---- buffer mappings ---- */

void *drmSurniaMap(int fd, uint64_t offset, size_t size)
{
    mach_port_t c = conn_of(fd);
    if (!c) {
        errno = EBADF;
        return MAP_FAILED;
    }
    uint32_t handle = (uint32_t)(offset >> MSMGPU_MMAP_SHIFT);
    vm_address_t addr = 0;
    vm_size_t len = 0;
    kern_return_t kr = IOConnectMapMemory(c, handle, mach_task_self(), &addr, &len,
                                          kIOMapAnywhere | kIOMapWriteCombineCache);
    if (kr || len < size) {
        if (!kr)
            IOConnectUnmapMemory(c, handle, mach_task_self(), addr);
        errno = kr ? to_errno(kr) : EINVAL;
        return MAP_FAILED;
    }
    pthread_mutex_lock(&lock);
    if (nmaps == capmaps) {
        unsigned ncap = capmaps ? capmaps * 2 : 64;
        struct mapping *m = realloc(maps, ncap * sizeof(*m));
        if (!m) {
            pthread_mutex_unlock(&lock);
            IOConnectUnmapMemory(c, handle, mach_task_self(), addr);
            errno = ENOMEM;
            return MAP_FAILED;
        }
        maps = m;
        capmaps = ncap;
    }
    maps[nmaps++] = (struct mapping){ addr, handle, c };
    pthread_mutex_unlock(&lock);
    return (void *)addr;
}

int drmSurniaUnmap(int fd, void *addr, size_t size)
{
    (void)fd;
    (void)size;
    pthread_mutex_lock(&lock);
    for (unsigned i = 0; i < nmaps; i++)
        if (maps[i].addr == (vm_address_t)addr) {
            struct mapping m = maps[i];
            maps[i] = maps[--nmaps];
            pthread_mutex_unlock(&lock);
            return IOConnectUnmapMemory(m.conn, m.handle, mach_task_self(), m.addr) ? -1 : 0;
        }
    pthread_mutex_unlock(&lock);
    errno = EINVAL;
    return -1;
}

/* ---- no counterpart on iOS: dma-buf, syncobjs, device nodes ---- */

int drmPrimeHandleToFD(int fd, uint32_t handle, uint32_t flags, int *prime_fd)
{
    (void)fd; (void)handle; (void)flags; (void)prime_fd;
    return -ENOSYS;
}

int drmPrimeFDToHandle(int fd, int prime_fd, uint32_t *handle)
{
    (void)fd; (void)prime_fd; (void)handle;
    return -ENOSYS;
}

int drmSyncobjDestroy(int fd, uint32_t handle) { (void)fd; (void)handle; return -ENOSYS; }
int drmSyncobjFDToHandle(int fd, int obj_fd, uint32_t *handle) { (void)fd; (void)obj_fd; (void)handle; return -ENOSYS; }
int drmSyncobjImportSyncFile(int fd, uint32_t handle, int sync_file_fd)
{
    (void)fd; (void)handle; (void)sync_file_fd;
    return -ENOSYS;
}
int drmSyncobjExportSyncFile(int fd, uint32_t handle, int *sync_file_fd)
{
    (void)fd; (void)handle; (void)sync_file_fd;
    return -ENOSYS;
}
int drmSyncobjReset(int fd, const uint32_t *handles, uint32_t handle_count)
{
    (void)fd; (void)handles; (void)handle_count;
    return -ENOSYS;
}

int drmGetDevice2(int fd, uint32_t flags, drmDevicePtr *device)
{
    (void)fd; (void)flags;
    *device = NULL;
    return -ENODEV;
}
int drmGetDevices2(uint32_t flags, drmDevicePtr devices[], int max_devices)
{
    (void)flags; (void)devices; (void)max_devices;
    return 0;
}
int drmGetDeviceFromDevId(dev_t dev_id, uint32_t flags, drmDevicePtr *device)
{
    (void)dev_id; (void)flags;
    *device = NULL;
    return -ENODEV;
}
void drmFreeDevice(drmDevicePtr *device) { if (device) *device = NULL; }
void drmFreeDevices(drmDevicePtr devices[], int count) { (void)devices; (void)count; }
char *drmGetDeviceNameFromFd2(int fd) { (void)fd; return NULL; }

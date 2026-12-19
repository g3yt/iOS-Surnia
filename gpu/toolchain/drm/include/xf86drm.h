/*
 * xf86drm.h for surnia: the part of libdrm's API that Mesa freedreno calls
 * (listed from Mesa 25.0.7 src/freedreno/drm, src/gallium/{drivers,winsys}/
 * freedreno, src/util), implemented by surnia's libdrm stand-in over the
 * GPU kernel service's user client (GPU plan step 3). The types follow
 * Mesa's own no-libdrm fallback, src/util/libdrm.h (MIT, Copyright 2023
 * Google, Inc.); the kernel structures and ioctl numbers are Mesa's
 * include/drm-uapi/drm.h and msm_drm.h.
 */
#ifndef SURNIA_XF86DRM_H
#define SURNIA_XF86DRM_H

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "drm-uapi/drm.h"

#ifdef __cplusplus
extern "C" {
#endif

#define DRM_NODE_PRIMARY 0
#define DRM_NODE_CONTROL 1
#define DRM_NODE_RENDER  2
#define DRM_NODE_MAX     3

#define DRM_BUS_PCI       0
#define DRM_BUS_USB       1
#define DRM_BUS_PLATFORM  2
#define DRM_BUS_HOST1X    3

#define DRM_RDWR    O_RDWR
#define DRM_CLOEXEC O_CLOEXEC

typedef unsigned int drm_magic_t;

typedef struct _drmVersion {
    int version_major;
    int version_minor;
    int version_patchlevel;
    int name_len;
    char *name;
    int date_len;
    char *date;
    int desc_len;
    char *desc;
} drmVersion, *drmVersionPtr;

typedef struct _drmPciDeviceInfo {
    uint16_t vendor_id;
    uint16_t device_id;
    uint16_t subvendor_id;
    uint16_t subdevice_id;
    uint8_t revision_id;
} drmPciDeviceInfo, *drmPciDeviceInfoPtr;

#define DRM_PLATFORM_DEVICE_NAME_LEN 512

typedef struct _drmPlatformBusInfo {
    char fullname[DRM_PLATFORM_DEVICE_NAME_LEN];
} drmPlatformBusInfo, *drmPlatformBusInfoPtr;

typedef struct _drmPlatformDeviceInfo {
    char **compatible;
} drmPlatformDeviceInfo, *drmPlatformDeviceInfoPtr;

#define DRM_HOST1X_DEVICE_NAME_LEN 512

typedef struct _drmHost1xBusInfo {
    char fullname[DRM_HOST1X_DEVICE_NAME_LEN];
} drmHost1xBusInfo, *drmHost1xBusInfoPtr;

typedef struct _drmPciBusInfo {
    uint16_t domain;
    uint8_t bus;
    uint8_t dev;
    uint8_t func;
} drmPciBusInfo, *drmPciBusInfoPtr;

typedef struct _drmDevice {
    char **nodes;
    int available_nodes;
    int bustype;
    union {
        drmPciBusInfoPtr pci;
        drmPlatformBusInfoPtr platform;
        drmHost1xBusInfoPtr host1x;
    } businfo;
    union {
        drmPciDeviceInfoPtr pci;
        drmPlatformDeviceInfoPtr platform;
    } deviceinfo;
} drmDevice, *drmDevicePtr;

#define DRM_DEVICE_GET_PCI_REVISION (1 << 0)

/* The calls (gpu/drm, step 3). */
int drmIoctl(int fd, unsigned long request, void *arg);
int drmCommandWrite(int fd, unsigned long drmCommandIndex, void *data, unsigned long size);
int drmCommandWriteRead(int fd, unsigned long drmCommandIndex, void *data, unsigned long size);
drmVersionPtr drmGetVersion(int fd);
void drmFreeVersion(drmVersionPtr v);
int drmGetCap(int fd, uint64_t capability, uint64_t *value);
int drmGetMagic(int fd, drm_magic_t *magic);
int drmOpenWithType(const char *name, const char *busid, int type);
int drmPrimeHandleToFD(int fd, uint32_t handle, uint32_t flags, int *prime_fd);
int drmPrimeFDToHandle(int fd, int prime_fd, uint32_t *handle);
int drmSyncobjDestroy(int fd, uint32_t handle);
int drmSyncobjFDToHandle(int fd, int obj_fd, uint32_t *handle);
int drmSyncobjImportSyncFile(int fd, uint32_t handle, int sync_file_fd);
int drmSyncobjExportSyncFile(int fd, uint32_t handle, int *sync_file_fd);
int drmSyncobjReset(int fd, const uint32_t *handles, uint32_t handle_count);
int drmGetDevice2(int fd, uint32_t flags, drmDevicePtr *device);
int drmGetDevices2(uint32_t flags, drmDevicePtr devices[], int max_devices);
int drmGetDeviceFromDevId(dev_t dev_id, uint32_t flags, drmDevicePtr *device);
void drmFreeDevice(drmDevicePtr *device);
void drmFreeDevices(drmDevicePtr devices[], int count);
char *drmGetDeviceNameFromFd2(int fd);

/* surnia: the DRM fd is no file the kernel can mmap. freedreno maps buffers
 * through these instead (Mesa patch 0005): IOConnectMapMemory of the handle
 * that the mmap offset (MSM_INFO_GET_OFFSET) encodes. */
void *drmSurniaMap(int fd, uint64_t offset, size_t size);
int drmSurniaUnmap(int fd, void *addr, size_t size);
/* Opens MSMGPU's user client; the fd stands for the connection. */
int drmSurniaOpen(void);

#ifdef __cplusplus
}
#endif

#endif

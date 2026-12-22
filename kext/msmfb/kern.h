/*
 * The iOS 6.1.3 (10B329, N94) kernel interface this driver links against,
 * declared for a C compiler.
 *
 * Every symbol is resolved at link time from the kernel's own symbol table
 * (tools/kimports.py writes out/kext/imports.ld from imports.txt, with the
 * Thumb bit set from each symbol's N_ARM_THUMB_DEF). The ELF name of a
 * Mach-O symbol is the same string without its first underscore. All calls
 * go through a register (-mlong-calls), so ARM and Thumb targets both work.
 *
 * ABI (Darwin armv7 vs. the AAPCS GCC generates): r9 is not preserved by the
 * kernel, so it is reserved (-ffixed-r9); enums are full words
 * (-fno-short-enums); no FP/NEON in the kernel (-mgeneral-regs-only).
 * Darwin does not align 64-bit arguments to an even register pair; every
 * 64-bit argument passed here already sits on one (checked per prototype).
 *
 * C++ objects are handled through their vtables: a vtable pointer points
 * at slot 0, after two header words (offset-to-top, RTTI). Constructors and
 * destructors return `this` (ARM C++ ABI). Slot numbers are from the
 * kernel's __ZTV9IOService / __ZTV12IOUserClient / __ZTV18IOMemoryDescriptor.
 */
#ifndef MSMFB_KERN_H
#define MSMFB_KERN_H

#include <stddef.h>
#include <stdint.h>

typedef int IOReturn;
typedef uint32_t IOOptionBits;
typedef void *task_t;
typedef void *ipc_port_t;

#define kIOReturnSuccess        0
#define kIOReturnError          ((IOReturn)0xe00002bc)
#define kIOReturnNoMemory       ((IOReturn)0xe00002bd)
#define kIOReturnNoResources    ((IOReturn)0xe00002be)
#define kIOReturnBadArgument    ((IOReturn)0xe00002c2)
#define kIOReturnUnsupported    ((IOReturn)0xe00002c7)
#define kIOReturnNotReady       ((IOReturn)0xe00002d8)
#define kIOReturnNotFound       ((IOReturn)0xe00002f0)
#define kIOReturnTimeout        ((IOReturn)0xe00002d6)
#define kIOReturnBusy           ((IOReturn)0xe00002d5)
#define kIOReturnIOError        ((IOReturn)0xe00002ca)
#define kIOReturnNotWritable    ((IOReturn)0xe00002cf)

#define kIODirectionIn          1u
#define kIODirectionOut         2u
#define kIODirectionInOut       3u
#define kIOMapInhibitCache      0x100u     /* kIOInhibitCache << kIOMapCacheShift */
#define kIOMapWriteCombineCache 0x400u     /* kIOWriteCombineCache << kIOMapCacheShift */

/* ---- vtable slots ---- */
enum {
    VT_D1 = 0, VT_D0 = 1, VT_RETAIN = 4, VT_RELEASE = 5, VT_GETMETACLASS = 7, VT_FREE = 13,
    VT_GETPROPERTY_CSTR = 34,
    VT_SETPROPERTIES = 43,           /* IORegistryEntry::setProperties(OSObject *) */
    VT_START = 88, VT_STOP = 89, VT_TERMINATE = 96,
    VT_CALLPLATFORMFUNCTION = 120,   /* (const OSSymbol *, bool, void *, void *, void *, void *) */
    VT_NEWUSERCLIENT4 = 144,
    VT_IOSERVICE_SLOTS = 206,
    /* IOUserClient */
    VT_EXTERNALMETHOD = 206, VT_INITWITHTASK3 = 209, VT_CLIENTCLOSE = 210,
    VT_REGNOTIFYPORT32 = 213,
    VT_CLIENTMEMORYFORTYPE = 216,    /* (UInt32 type, IOOptionBits *, IOMemoryDescriptor **) */
    VT_IOUSERCLIENT_SLOTS = 225,
    /* IOMobileFramebuffer (family kext): length of its vtable */
    VT_IOMFB_SLOTS = 270,
    /* IOMemoryDescriptor */
    VT_MD_GETDIRECTION = 27, VT_MD_GETLENGTH = 28, VT_MD_PREPARE = 35, VT_MD_COMPLETE = 36,
    /* OSMetaClass */
    VT_META_ALLOC = 12, VT_META_SLOTS = 13,
    /* IOSurfaceRoot (IOSurface kext, vtable at 0x808c46c8):
     * slot 210 = lookup(surfaceID, task), returns the IOSurface retained */
    VT_SURFROOT_LOOKUP = 210,
    /* IOSurface: slot 25 = getMemoryDescriptor(IOService *), not retained */
    VT_SURF_GETMD = 25,
};

/* Instance sizes (OSMetaClass constructor arguments in the kernel). */
#define SIZEOF_IOSERVICE       80u
#define SIZEOF_IOUSERCLIENT    120u
#define SIZEOF_IOMFB           740u       /* IOMobileFramebuffer */

/* IOSurface fields (offsets used by IOSurface::serialize in 10B329). */
#define IOSURF_MD          0x24u   /* IOMemoryDescriptor * */
#define IOSURF_WIDTH       0x60u
#define IOSURF_HEIGHT      0x64u
#define IOSURF_BPR         0x68u
#define IOSURF_BPE         0x6cu   /* uint16_t */
#define IOSURF_OFFSET      0x70u
#define IOSURF_PIXFMT      0x74u
/* Map cache mode from the IOSurfaceCacheMode property (bits 0x700, as
 * kIOMap*Cache); 0 = default (cached). IOSurface::init 0x808bc560. */
#define IOSURF_CACHEMODE   0x88u

typedef void (*vfn)(void);

static inline vfn *vtbl(const void *obj) { return *(vfn *const *)obj; }
#define VCALL(obj, slot, type) ((type)vtbl(obj)[slot])

static inline void os_retain(void *o) { VCALL(o, VT_RETAIN, void (*)(void *))(o); }
static inline void os_release(void *o) { VCALL(o, VT_RELEASE, void (*)(void *))(o); }

/* ---- libkern / osfmk / IOKit C functions ---- */
int IOLog(const char *fmt, ...);
void panic(const char *fmt, ...) __attribute__((noreturn));
void *IOMalloc(size_t);
void IOFree(void *, size_t);
void IOSleep(unsigned ms);
void IODelay(unsigned us);
void *IOLockAlloc(void);
void IOLockFree(void *);
void lck_mtx_lock(void *);
void lck_mtx_unlock(void *);
void bzero(void *, size_t);
void *memcpy(void *, const void *, size_t);      /* shim/src/libc_mem.c, linked in */
uint32_t ml_io_map(uint32_t phys, uint32_t size);
uint64_t mach_absolute_time(void);
void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *abs);     /* r0:r1, r2 */
void absolutetime_to_nanoseconds(uint64_t abs, uint64_t *ns);     /* r0:r1, r2 */
/* From the current task. 0 = copied. The user address is 32-bit here (r0;
 * 10B329's copyin: r0 user address, r1 kernel buffer, r2 length; run G2a
 * failed every submit with the user_addr_t 64-bit prototype). */
int copyin(uint32_t uaddr, void *kaddr, uint32_t len);
int copyout(const void *kaddr, uint32_t uaddr, uint32_t len);
int mach_msg_send_from_kernel_with_options_legacy(void *msg, uint32_t size,
                                                  uint32_t options, uint32_t timeout);
void ipc_port_release_send(ipc_port_t);
task_t current_task(void);
int PE_parse_boot_argn(const char *name, void *val, int size);
int snprintf(char *, size_t, const char *, ...);
int IOLockSleep(void *lock, void *event, int interruptible);
void IOLockWakeup(void *lock, void *event, int one_thread);
#define THREAD_UNINT 0
typedef void (*thread_continue_t)(void *parameter, int wait_result);
int kernel_thread_start(thread_continue_t fn, void *parameter, void **thread);
/* flavor 2 = THREAD_TIME_CONSTRAINT_POLICY: { period, computation, constraint, preemptible }, abs time */
int thread_policy_set(void *thread, int flavor, uint32_t *info, uint32_t count);
void thread_deallocate(void *thread);
int thread_terminate(void *thread);
void *current_thread(void);

#define MACH_SEND_TIMEOUT 0x10u

/* ---- C++ (declared with their Itanium names, minus Mach-O's '_') ---- */
#define KSYM(s) __asm__(s)

/* OSMetaClass */
void *OSMetaClass_ctor(void *self, const char *name, const void *super, unsigned size)
    KSYM("_ZN11OSMetaClassC2EPKcPKS_j");
void *OSMetaClass_getMetaClassWithName(const void *symbol) KSYM("_ZN11OSMetaClass20getMetaClassWithNameEPK8OSSymbol");
void *OSMetaClass_dtor(void *self) KSYM("_ZN11OSMetaClassD2Ev");
void OSMetaClass_instanceConstructed(const void *self) KSYM("_ZNK11OSMetaClass19instanceConstructedEv");
void *OSMetaClassBase_safeMetaCast(const void *obj, const void *meta)
    KSYM("_ZN15OSMetaClassBase12safeMetaCastEPKS_PK11OSMetaClass");
/* OSObject */
void *OSObject_new(size_t) KSYM("_ZN8OSObjectnwEm");
void OSObject_delete(void *, size_t) KSYM("_ZN8OSObjectdlEPvm");
/* OSData */
const void *OSData_getBytesNoCopy(const void *self) KSYM("_ZNK6OSData14getBytesNoCopyEv");
unsigned OSData_getLength(const void *self) KSYM("_ZNK6OSData9getLengthEv");
void *OSData_withCapacity(unsigned capacity) KSYM("_ZN6OSData12withCapacityEj");
/* OSSymbol (uniqued: equal strings give the same object) */
const void *OSSymbol_withCStringNoCopy(const char *s) KSYM("_ZN8OSSymbol17withCStringNoCopyEPKc");
void cxa_pure_virtual(void) KSYM("__cxa_pure_virtual");
/* OSNumber */
uint32_t OSNumber_unsigned32BitValue(const void *self) KSYM("_ZNK8OSNumber18unsigned32BitValueEv");
void *OSNumber_withNumber(uint64_t v, unsigned bits) KSYM("_ZN8OSNumber10withNumberEyj");
/* Apple's ARMv7 ABI passes a 64-bit argument in the next free registers
 * (here r1:r2); GCC's AAPCS skips to an even pair (r2:r3). So setValue is
 * declared with the halves as two words (run H1h: through a uint64_t
 * prototype every control value read back as setValue's own address, from
 * r1). Every other import here has its 64-bit arguments at r0 or r2, where
 * the two agree; a new one must keep to that or split them likewise. */
void OSNumber_setValue_words(void *self, uint32_t lo, uint32_t hi) KSYM("_ZN8OSNumber8setValueEy");
static inline void OSNumber_setValue(void *self, uint64_t v)
{
    OSNumber_setValue_words(self, (uint32_t)v, (uint32_t)(v >> 32));
}
/* OSDictionary */
void *OSDictionary_withCapacity(unsigned capacity) KSYM("_ZN12OSDictionary12withCapacityEj");
int OSDictionary_setObject(void *self, const char *key, const void *obj)
    KSYM("_ZN12OSDictionary9setObjectEPKcPK15OSMetaClassBase");
void *OSDictionary_getObject(const void *self, const char *key) KSYM("_ZNK12OSDictionary9getObjectEPKc");
/* IORegistryEntry */
void *IORegistryEntry_fromPath(const char *path, const void *plane, char *residual, int *reslen,
                               void *from) KSYM("_ZN15IORegistryEntry8fromPathEPKcPK15IORegistryPlanePcPiPS_");
void *IORegistryEntry_getProperty(const void *self, const char *key)
    KSYM("_ZNK15IORegistryEntry11getPropertyEPKc");
int IORegistryEntry_setPropertyNum(void *self, const char *key, uint64_t v, unsigned bits)
    KSYM("_ZN15IORegistryEntry11setPropertyEPKcyj");     /* r0, r1, r2:r3 (even pair), [sp] */
int IORegistryEntry_setPropertyBool(void *self, const char *key, int v)
    KSYM("_ZN15IORegistryEntry11setPropertyEPKcb");
int IORegistryEntry_setPropertyObj(void *self, const char *key, void *obj)
    KSYM("_ZN15IORegistryEntry11setPropertyEPKcP8OSObject");
int IORegistryEntry_setPropertyStr(void *self, const char *key, const char *v)
    KSYM("_ZN15IORegistryEntry11setPropertyEPKcS1_");
/* IOService */
void *IOService_ctor(void *self, const void *meta) KSYM("_ZN9IOServiceC2EPK11OSMetaClass");
void *IOService_dtor(void *self) KSYM("_ZN9IOServiceD2Ev");
int IOService_start(void *self, void *provider) KSYM("_ZN9IOService5startEPS_");
void IOService_stop(void *self, void *provider) KSYM("_ZN9IOService4stopEPS_");
void IOService_free(void *self) KSYM("_ZN9IOService4freeEv");
int IOService_attach(void *self, void *provider) KSYM("_ZN9IOService6attachEPS_");
void IOService_detach(void *self, void *provider) KSYM("_ZN9IOService6detachEPS_");
int IOService_terminate(void *self, IOOptionBits) KSYM("_ZN9IOService9terminateEm");
void IOService_registerService(void *self, IOOptionBits) KSYM("_ZN9IOService15registerServiceEm");
void *IOService_nameMatching(const char *name, void *table) KSYM("_ZN9IOService12nameMatchingEPKcP12OSDictionary");
struct mach_timespec { uint32_t tv_sec; int32_t tv_nsec; };
void *IOService_waitForService(void *matching, struct mach_timespec *timeout)
    KSYM("_ZN9IOService14waitForServiceEP12OSDictionaryP13mach_timespec");
void *IOService_serviceMatching(const char *cls, void *table)
    KSYM("_ZN9IOService15serviceMatchingEPKcP12OSDictionary");
void *IOService_copyMatchingService(void *matching) KSYM("_ZN9IOService19copyMatchingServiceEP12OSDictionary");
uint32_t IOService_getState(const void *self) KSYM("_ZNK9IOService8getStateEv");
uint32_t IOService_getBusyState(void *self) KSYM("_ZN9IOService12getBusyStateEv");
void *IOService_getServiceRoot(void) KSYM("_ZN9IOService14getServiceRootEv");
/* IORegistryIterator (an OSObject: os_release when done) */
#define kIORegistryIterateRecursively 1u
void *IORegistryIterator_iterateOver(const void *plane, IOOptionBits opts)
    KSYM("_ZN18IORegistryIterator11iterateOverEPK15IORegistryPlanem");
void *IORegistryIterator_getNextObject(void *it) KSYM("_ZN18IORegistryIterator13getNextObjectEv");
const char *IORegistryEntry_getName(const void *self, const void *plane)
    KSYM("_ZNK15IORegistryEntry7getNameEPK15IORegistryPlane");
unsigned IORegistryEntry_getDepth(const void *self, const void *plane)
    KSYM("_ZNK15IORegistryEntry8getDepthEPK15IORegistryPlane");
const char *OSMetaClass_getClassName(const void *meta) KSYM("_ZNK11OSMetaClass12getClassNameEv");
extern void *gIOServicePlane;
/* IOUserClient */
void *IOUserClient_ctor(void *self, const void *meta) KSYM("_ZN12IOUserClientC2EPK11OSMetaClass");
void *IOUserClient_dtor(void *self) KSYM("_ZN12IOUserClientD2Ev");
int IOUserClient_initWithTask(void *self, task_t, void *security, uint32_t type)
    KSYM("_ZN12IOUserClient12initWithTaskEP4taskPvm");
void IOUserClient_free(void *self) KSYM("_ZN12IOUserClient4freeEv");
/* static: kIOReturnSuccess when the client task has the privilege ("root") */
IOReturn IOUserClient_clientHasPrivilege(void *security, const char *privilege)
    KSYM("_ZN12IOUserClient18clientHasPrivilegeEPvPKc");
void IOUserClient_setAsyncReference(uint32_t ref[8], ipc_port_t port, void *callback, void *refcon)
    KSYM("_ZN12IOUserClient17setAsyncReferenceEPjP8ipc_portPvS3_");
/* IOWorkLoop / IOTimerEventSource */
void *IOWorkLoop_workLoop(void) KSYM("_ZN10IOWorkLoop8workLoopEv");
IOReturn IOWorkLoop_addEventSource(void *wl, void *es) KSYM("_ZN10IOWorkLoop14addEventSourceEP13IOEventSource");
IOReturn IOWorkLoop_removeEventSource(void *wl, void *es)
    KSYM("_ZN10IOWorkLoop17removeEventSourceEP13IOEventSource");
typedef void (*timer_action)(void *owner, void *sender);
void *IOTimerEventSource_timerEventSource(void *owner, timer_action)
    KSYM("_ZN18IOTimerEventSource16timerEventSourceEP8OSObjectPFvS1_PS_E");
IOReturn IOTimerEventSource_setTimeoutUS(void *t, uint32_t us) KSYM("_ZN18IOTimerEventSource12setTimeoutUSEm");
void IOTimerEventSource_cancelTimeout(void *t) KSYM("_ZN18IOTimerEventSource13cancelTimeoutEv");
/* IOMemoryDescriptor / IOMemoryMap (IOByteCount is 32-bit on this kernel) */
void *IOMemoryDescriptor_withPhysicalAddress(uint32_t phys, uint32_t len, uint32_t dir)
    KSYM("_ZN18IOMemoryDescriptor19withPhysicalAddressEmm11IODirection");
void *IOMemoryDescriptor_map(void *md, IOOptionBits opts) KSYM("_ZN18IOMemoryDescriptor3mapEm");
uint32_t IOMemoryDescriptor_readBytes(void *md, uint32_t off, void *dst, uint32_t len)
    KSYM("_ZN18IOMemoryDescriptor9readBytesEmPvm");
uint32_t IOMemoryDescriptor_writeBytes(void *md, uint32_t off, const void *src, uint32_t len)
    KSYM("_ZN18IOMemoryDescriptor10writeBytesEmPKvm");
uint32_t IOMemoryMap_getVirtualAddress(void *map) KSYM("_ZN11IOMemoryMap17getVirtualAddressEv");

/* ---- data ---- */
extern void *gIODTPlane;
extern vfn OSMetaClass_vtable[] KSYM("_ZTV11OSMetaClass");
extern vfn IOService_vtable[] KSYM("_ZTV9IOService");
extern vfn IOUserClient_vtable[] KSYM("_ZTV12IOUserClient");
extern char IOService_gMetaClass[] KSYM("_ZN9IOService10gMetaClassE");
extern char IOUserClient_gMetaClass[] KSYM("_ZN12IOUserClient10gMetaClassE");
extern char OSData_gMetaClass[] KSYM("_ZN6OSData10gMetaClassE");
extern char OSNumber_gMetaClass[] KSYM("_ZN8OSNumber10gMetaClassE");
extern char OSDictionary_gMetaClass[] KSYM("_ZN12OSDictionary10gMetaClassE");
/* IOPMPowerSource (IOKit): an instance is made and fed as it is, no subclass */
extern char IOPMPowerSource_gMetaClass[] KSYM("_ZN15IOPMPowerSource10gMetaClassE");
void *IOPMPowerSource_alloc(const void *meta) KSYM("_ZNK15IOPMPowerSource9MetaClass5allocEv");
int IOPMPowerSource_init(void *self) KSYM("_ZN15IOPMPowerSource4initEv");
void IOPMPowerSource_updateStatus(void *self) KSYM("_ZN15IOPMPowerSource12updateStatusEv");
void IOPMPowerSource_setCurrentCapacity(void *self, unsigned v) KSYM("_ZN15IOPMPowerSource18setCurrentCapacityEj");
void IOPMPowerSource_setMaxCapacity(void *self, unsigned v) KSYM("_ZN15IOPMPowerSource14setMaxCapacityEj");
void IOPMPowerSource_setIsCharging(void *self, int v) KSYM("_ZN15IOPMPowerSource13setIsChargingEb");
void IOPMPowerSource_setExternalConnected(void *self, int v) KSYM("_ZN15IOPMPowerSource20setExternalConnectedEb");
void IOPMPowerSource_setExternalChargeCapable(void *self, int v) KSYM("_ZN15IOPMPowerSource24setExternalChargeCapableEb");
void IOPMPowerSource_setBatteryInstalled(void *self, int v) KSYM("_ZN15IOPMPowerSource19setBatteryInstalledEb");
void IOPMPowerSource_setVoltage(void *self, unsigned mv) KSYM("_ZN15IOPMPowerSource10setVoltageEj");
void IOPMPowerSource_setAmperage(void *self, int ma) KSYM("_ZN15IOPMPowerSource11setAmperageEi");
/* IOMobileGraphicsFamily's IOMobileFramebuffer::gMetaClass (in the family
 * kext's __common; the kext has no symbol table): see imports.txt. */
extern char IOMobileFramebuffer_gMetaClass[];
/* IOStorageFamily's IOBlockStorageDevice (no symbol table either): its
 * gMetaClass (from the kext's mod_init) and its vtable symbol address
 * (two header words before slot 0; from IOBlockStorageDevice's
 * constructor), passed to the link like the one above. */
extern char IOBlockStorageDevice_gMetaClass[];
extern vfn IOBlockStorageDevice_vtable[];
/* IOCryptoAcceleratorFamily's IOAESAccelerator (no symbol table): its
 * gMetaClass, vtable symbol and constructor IOAESAccelerator(const
 * OSMetaClass *) (Thumb), from AppleCDMA's subclass (kext/msmfb/aesdev.c). */
extern char IOAESAccelerator_gMetaClass[];
extern vfn IOAESAccelerator_vtable[];
void *IOAESAccelerator_ctor(void *self, const void *meta);

/* OSArray, IOBufferMemoryDescriptor (kernel symbols) */
void *OSArray_withCapacity(unsigned capacity) KSYM("_ZN7OSArray12withCapacityEj");
int OSArray_setObject(void *self, const void *obj) KSYM("_ZN7OSArray9setObjectEPK15OSMetaClassBase");
unsigned OSArray_getCount(const void *self) KSYM("_ZNK7OSArray8getCountEv");
void *OSArray_getObject(const void *self, unsigned i) KSYM("_ZNK7OSArray9getObjectEj");
void *OSString_withCString(const char *s) KSYM("_ZN8OSString11withCStringEPKc");
void *IOBufferMemoryDescriptor_withOptions(IOOptionBits options, uint32_t capacity, uint32_t alignment)
    KSYM("_ZN24IOBufferMemoryDescriptor11withOptionsEmjj");
/* Physically contiguous below the mask (audio DMA), and a segment's physical address. */
extern void *kernel_task;
void *IOBufferMemoryDescriptor_inTaskWithPhysicalMask(void *task, IOOptionBits options, uint64_t capacity,
                                                      uint64_t mask)
    KSYM("_ZN24IOBufferMemoryDescriptor22inTaskWithPhysicalMaskEP4taskmyy");
uint32_t IOGeneralMemoryDescriptor_getPhysicalSegment(void *self, uint32_t offset, uint32_t *length,
                                                      IOOptionBits options)
    KSYM("_ZN25IOGeneralMemoryDescriptor18getPhysicalSegmentEmPmm");
#define kIOMemoryMapperNone 0x800u
void *IOMallocContiguous(uint32_t size, uint32_t alignment, uint32_t *phys);   /* wired, contiguous, cached */
void IOFreeContiguous(void *va, uint32_t size);
void flush_dcache(uint32_t addr, uint32_t length, int phys);   /* clean + invalidate (by VA when phys = 0) */
/* Apple's routine counts (length - 1) / 32 lines: for length 0 that is 4 GB,
 * and it panics at the first unmapped page (the freezes of 2026-12-22). */
#define flush_dcache(addr, length, phys)                 \
    do {                                                 \
        uint32_t len_ = (length);                        \
        if (len_)                                        \
            (flush_dcache)((addr), len_, (phys));        \
    } while (0)
void *IOBufferMemoryDescriptor_getBytesNoCopy(void *self) KSYM("_ZN24IOBufferMemoryDescriptor14getBytesNoCopyEv");
#define kIOMemoryKernelUserShared 0x00010000u

/* IOAudio2Family's IOAudio2Device (no symbol table): gMetaClass, vtable
 * symbol and constructor IOAudio2Device(const OSMetaClass *) (Thumb), plus
 * the family's dictionary builders (non-virtual helpers; Thumb):
 *   format(rate 32.32, format ID, flags, bytes/packet, frames/packet,
 *          bytes/frame, channels/frame, bits/channel)
 *   stream(stream ID, starting channel, terminal type, current format,
 *          available formats)
 * Found with tools/kclasses.py (docs/AUDIO-PLAN.md); used by kext/msmaudio. */
extern char IOAudio2Device_gMetaClass[];
extern vfn IOAudio2Device_vtable[];
void *IOAudio2Device_ctor(void *self, const void *meta);
void *IOAudio2_formatDict(uint64_t rate, uint32_t fmt, uint32_t flags, uint32_t bpp, uint32_t fpp, uint32_t bpf,
                          uint32_t cpf, uint32_t bpc);
/* The same with "min sample rate" / "max sample rate" (an AudioStreamRangedDescription). */
void *IOAudio2_rangedFormatDict(uint64_t min_rate, uint64_t max_rate, uint32_t fmt, uint32_t flags, uint32_t bpp,
                                uint32_t fpp, uint32_t bpf, uint32_t cpf, uint32_t bpc);
void *IOAudio2_streamDict(uint32_t id, uint32_t first_channel, uint32_t terminal, void *current, void *available);

/* First slot of a kernel vtable symbol (skip offset-to-top and RTTI). */
#define VT_SLOTS(sym) ((sym) + 2)

#endif

/*
 * iOS's camera plug-in (user/h2isp) on the Mac: its real code with the Mac's CoreMedia
 * and CoreVideo, against a pretend kernel service and a small copy of the private
 * object classes. Goes the way Celestial goes: device, streams, formats, start,
 * pictures, still picture, stop, the other camera, release.
 */
#include <dlfcn.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "../../kext/msmio/camuser.h"
#include "../../user/h2isp/cf.h"

#define CFSTR(s) ((CFStringRef)__builtin___CFStringMakeConstantString(s))

/* ---- names ---- */
#define NAMES(X) \
    X(kFigCaptureDeviceProperty_Clock) \
    X(kFigCaptureDeviceProperty_StreamArray) \
    X(kFigCapturePortType_Camera) \
    X(kFigCapturePortType_FrontFacingCamera) \
    X(kFigCapturePropertyReadWriteStatusKey) \
    X(kFigCapturePropertyReadWriteStatus_ReadOnly) \
    X(kFigCapturePropertyReadWriteStatus_ReadWrite) \
    X(kFigCapturePropertyTypeKey) \
    X(kFigCapturePropertyType_Boolean) \
    X(kFigCapturePropertyType_BufferQueue) \
    X(kFigCapturePropertyType_Collection) \
    X(kFigCapturePropertyType_Number) \
    X(kFigCapturePropertyType_String) \
    X(kFigCapturePropertyValue_ModuleIntegratorInfo) \
    X(kFigCapturePropertyValue_SensorID) \
    X(kFigCaptureProperty_SupportedPropertiesDictionary) \
    X(kFigCaptureSampleBufferAttachmentKey_MetadataDictionary) \
    X(kFigCaptureStreamMetadata_AELimitsReached) \
    X(kFigCaptureStreamMetadata_AEStable) \
    X(kFigCaptureStreamMetadata_AGC) \
    X(kFigCaptureStreamMetadata_AWBStable) \
    X(kFigCaptureStreamMetadata_ExposureTime) \
    X(kFigCaptureStreamMetadata_SensorID) \
    X(kFigCaptureStreamNotification_StillImageCaptureFailure) \
    X(kFigCaptureStreamNotification_StreamStarted) \
    X(kFigCaptureStreamNotification_StreamStopped) \
    X(kFigCaptureStreamProperty_AdditionalPTSOffset) \
    X(kFigCaptureStreamProperty_AttachRAW) \
    X(kFigCaptureStreamProperty_BufferAllocator) \
    X(kFigCaptureStreamProperty_BufferQueue) \
    X(kFigCaptureStreamProperty_FastSwitchMode) \
    X(kFigCaptureStreamProperty_FormatDescription) \
    X(kFigCaptureStreamProperty_FormatIndex) \
    X(kFigCaptureStreamProperty_MaximumFrameRate) \
    X(kFigCaptureStreamProperty_MinimumFrameRate) \
    X(kFigCaptureStreamProperty_ModuleInfo) \
    X(kFigCaptureStreamProperty_PortType) \
    X(kFigCaptureStreamProperty_StillImageBufferQueue) \
    X(kFigCaptureStreamProperty_StillImageCaptureNow) \
    X(kFigCaptureStreamProperty_SupportedFormatsArray) \
    X(kFigSupportedFormat_FormatDescription) \
    X(kFigSupportedFormat_VideoIsBinned) \
    X(kFigSupportedFormat_VideoMaxFrameRate) \
    X(kFigSupportedFormat_VideoScaleFactor)
#define DEF(n) CFStringRef n;
NAMES(DEF)
static void names(void)
{
#define SET(n) n = CFSTR(#n);
    NAMES(SET)
}

/* ---- the private object classes ---- */
struct base { uint32_t version, storage; void *equal; int (*invalidate)(CFTypeRef); void (*finalize)(CFTypeRef); void *debug;
              int (*copy)(CFTypeRef, CFStringRef, CFAllocatorRef, void *); int (*set)(CFTypeRef, CFStringRef, CFTypeRef); };
struct scls { uint32_t version; int (*start)(CFTypeRef), (*stop)(CFTypeRef); };
struct vt { void *zero; const struct base *base; const struct scls *cls; };
struct obj { uintptr_t cf[2]; const struct vt *vt; char storage[]; };
typedef struct { CFIndex version; const char *name; void *init, *copy; void (*fin)(CFTypeRef); void *eq, *hash, *f1, *f2, *re, *rc; uintptr_t rq; } rtclass;
extern CFTypeID _CFRuntimeRegisterClass(const rtclass *);
extern CFTypeRef _CFRuntimeCreateInstance(CFAllocatorRef, CFTypeID, CFIndex extra, unsigned char *);
static int freed;
static void fin(CFTypeRef o) { ((struct obj *)o)->vt->base->finalize(o); freed++; }
static const rtclass rc = { .name = "FakeFig", .fin = fin };
int CMDerivedObjectCreate(CFAllocatorRef a, const void *vt, const void *cls, void *out)
{
    static CFTypeID id;
    if (!id) id = _CFRuntimeRegisterClass(&rc);
    const struct vt *v = vt;
    struct obj *o = (void *)_CFRuntimeCreateInstance(a, id, sizeof *o - 16 + v->base->storage, NULL);
    o->vt = v;
    memset(o->storage, 0xa5, v->base->storage);
    *(void **)out = o;
    return 0;
}
void *CMBaseObjectGetDerivedStorage(CFTypeRef o) { return ((struct obj *)o)->storage; }
const void *FigCaptureDeviceGetClassID(void) { return "d"; }
const void *FigCaptureStreamGetClassID(void) { return "s"; }
CFTypeRef FigCaptureDeviceGetNotificationCenter(void) { return "c"; }
static int started, stopped;
void CMNotificationCenterPostNotification(CFTypeRef c, CFStringRef n, CFTypeRef o, CFTypeRef d, uint32_t f)
{
    started += n == kFigCaptureStreamNotification_StreamStarted;
    stopped += n == kFigCaptureStreamNotification_StreamStopped;
}
int64_t FigHostTimeToNanoseconds(uint64_t t) { return (int64_t)t; }
CFTypeRef CMClockGetHostTimeClock(void);
CFTypeRef CMClockGetHostTimeClock(void) { return CFSTR("host clock"); }

/* The pools are the Mac's own; their surfaces must be asked for as global, or the
 * compositor cannot open them. (The Mac does not give the mark back to look at.) */
static int pools, local;
extern const CFStringRef kCVPixelBufferIOSurfacePropertiesKey;
int32_t CVPixelBufferPoolCreate(CFAllocatorRef a, CFDictionaryRef p, CFDictionaryRef px, CFTypeRef *out)
{
    static int32_t (*real)(CFAllocatorRef, CFDictionaryRef, CFDictionaryRef, CFTypeRef *);
    if (!real)
        real = dlsym(RTLD_NEXT, "CVPixelBufferPoolCreate");
    CFDictionaryRef surf = CFDictionaryGetValue(px, kCVPixelBufferIOSurfacePropertiesKey);
    pools++;
    local += !surf || CFDictionaryGetValue(surf, CFSTR("IOSurfaceIsGlobal")) != kCFBooleanTrue;
    return real(a, p, px, out);
}

/* ---- the pretend kernel service: one owner, a picture every 5 ms ---- */
#define FBYTES (1600u * 960u)
static uint8_t *mem;
static int owner, opened, camera, exposed, misuse, moved;
static uint64_t seq;
const mach_port_t kIOMasterPortDefault = 0;
void *IOServiceMatching(const char *n) { return strcmp(n, CAM_CLASS) ? NULL : (void *)1; }
mach_port_t IOServiceGetMatchingService(mach_port_t m, void *d) { return d ? 77 : 0; }
kern_return_t IOServiceOpen(mach_port_t s, task_port_t t, uint32_t type, mach_port_t *c) { *c = 100 + ++opened; return 0; }
static int closed;
kern_return_t IOServiceClose(mach_port_t c) { closed++; if (owner == (int)c) owner = 0; return 0; }
kern_return_t IOObjectRelease(mach_port_t o) { return 0; }
kern_return_t IOConnectMapMemory(mach_port_t c, uint32_t type, task_port_t t, vm_address_t *at, vm_size_t *size, uint32_t opt)
{
    *size = 4 * FBYTES;
    vm_allocate(mach_task_self(), at, *size, 1);
    memset((void *)*at, 0x40, *size);
    mem = (void *)*at;
    return 0;
}
kern_return_t IOConnectCallScalarMethod(mach_port_t c, uint32_t sel, const uint64_t *in, uint32_t nin, uint64_t *out, uint32_t *nout)
{
    static const uint32_t ni[] = { 2, 0, 2, 3, 1, 0 }, no[] = { 4, 0, 4, 0, 0, 3 };
    if (nin < ni[sel] || *nout < no[sel]) { misuse++; return -1; }
    *nout = no[sel];
    switch (sel) {
    case CAM_START:
        if (owner && owner != (int)c) return (kern_return_t)0xe00002c5;
        owner = (int)c; camera = (int)in[0]; seq = 0;
        out[0] = camera ? 640 : 1280; out[1] = camera ? 480 : 960; out[2] = camera ? 1280 : 1600; out[3] = FBYTES;
        return 0;
    case CAM_STOP: if (owner == (int)c) owner = 0; return 0;
    case CAM_WAIT:
        if (owner != (int)c) return (kern_return_t)0xe00002cd;
        usleep(5000);
        out[0] = ++seq & 3; out[1] = seq; out[2] = (uint32_t)(seq * 1000000); out[3] = 0;
        return 0;
    case CAM_EXPOSE: exposed++; misuse += in[1] < 32 || in[1] > 512 || in[0] + 13 > in[2]; return 0;
    case CAM_FOCUS: moved++; misuse += in[0] > 1023; return 0;
    case CAM_INFO: out[0] = 0x5e20; out[1] = 0x2280; out[2] = 0x0c; return 0;
    }
    return -1;
}

/* ---- the Mac's own ---- */
typedef struct { int64_t value; int32_t timescale; uint32_t flags; int64_t epoch; } CMTime;
typedef struct { int32_t w, h; } CMDims;
extern CFTypeRef CMBufferQueueDequeueAndRetain(CFTypeRef), CMSampleBufferGetImageBuffer(CFTypeRef), CMGetAttachment(CFTypeRef, CFStringRef, uint32_t *);
extern CMTime CMSampleBufferGetPresentationTimeStamp(CFTypeRef);
extern CFTypeID CFStringGetTypeID(void);
extern CMDims CMVideoFormatDescriptionGetDimensions(CFTypeRef);
extern uint32_t CMFormatDescriptionGetMediaSubType(CFTypeRef), CVPixelBufferGetPixelFormatType(CFTypeRef);
extern size_t CVPixelBufferGetWidth(CFTypeRef);
extern CFTypeRef CVPixelBufferGetIOSurface(CFTypeRef);
extern CFIndex CFGetRetainCount(CFTypeRef);
int H2ISPCaptureDeviceCreate(CFAllocatorRef, uint32_t, CFTypeRef *);

static int bad;
#define CHECK(c) do { if (!(c)) { printf("%s:%d: %s\n", __FILE__, __LINE__, #c); bad++; } } while (0)
static CFTypeRef get(CFTypeRef o, CFStringRef k)
{
    CFTypeRef v = NULL;
    CHECK(((struct obj *)o)->vt->base->copy(o, k, NULL, &v) == 0);
    return v;
}

static void camera_test(CFTypeRef s, int w)
{
    const struct vt *v = ((struct obj *)s)->vt;
    CFTypeRef q = get(s, kFigCaptureStreamProperty_BufferQueue), sq = get(s, kFigCaptureStreamProperty_StillImageBufferQueue);
    CFArrayRef fs = get(s, kFigCaptureStreamProperty_SupportedFormatsArray);
    CFTypeRef fd = CFDictionaryGetValue(CFArrayGetValueAtIndex(fs, 0), kFigSupportedFormat_FormatDescription);
    CHECK(CMVideoFormatDescriptionGetDimensions(fd).w == w && CMFormatDescriptionGetMediaSubType(fd) == 0x34323066);
    int zero = 0;
    CFNumberRef n = CFNumberCreate(NULL, kCFNumberIntType, &zero);
    CHECK(v->base->set(s, kFigCaptureStreamProperty_FormatIndex, n) == 0);
    CHECK(v->base->set(s, kFigCaptureStreamProperty_StillImageCaptureNow, kCFBooleanTrue) != 0);  /* not running */
    CHECK(v->base->copy(s, CFSTR("Nonsense"), NULL, &fd) == -12784);
    /* Celestial gives the camera up without these */
    const CFStringRef must[] = { CFSTR("ColorPrimaries"), CFSTR("TransferFunction"), CFSTR("YCbCrMatrix") };
    for (int i = 0; i < 3; i++) {
        CFTypeRef c = NULL;
        CHECK(v->base->copy(s, must[i], NULL, &c) == 0 && c && CFGetTypeID(c) == CFStringGetTypeID());
        if (c)
            CFRelease(c);
    }
    CHECK(v->cls->start(s) == 0 && v->cls->start(s) == 0);
    int pictures = 0, stills = 0;
    int64_t last = -1;
    for (int i = 0; i < 100; i++, usleep(10000)) {
        CFTypeRef b;
        if (i == 50)
            CHECK(v->base->set(s, kFigCaptureStreamProperty_StillImageCaptureNow, kCFBooleanTrue) == 0);
        while ((b = CMBufferQueueDequeueAndRetain(q)) || (b = CMBufferQueueDequeueAndRetain(sq))) {
            CFTypeRef im = CMSampleBufferGetImageBuffer(b);
            CHECK(im && (int)CVPixelBufferGetWidth(im) == w && CVPixelBufferGetPixelFormatType(im) == 0x34323066 && CVPixelBufferGetIOSurface(im));
            CMTime t = CMSampleBufferGetPresentationTimeStamp(b);
            CHECK((t.flags & 1) && t.timescale == 1000000000 && (t.value > last || i >= 50));
            last = t.value;
            CFDictionaryRef m = CMGetAttachment(b, kFigCaptureSampleBufferAttachmentKey_MetadataDictionary, NULL);
            CHECK(m && CFDictionaryGetValue(m, kFigCaptureStreamMetadata_AEStable) && CFDictionaryGetValue(m, kFigCaptureStreamMetadata_ExposureTime));
            CFRelease(b);
            pictures++;
        }
    }
    CHECK(pictures > 20);
    (void)stills;
    CHECK(v->cls->stop(s) == 0 && v->cls->stop(s) == 0 && owner == 0);
    printf("  %d wide: %d pictures\n", w, pictures);
    CFRelease(n); CFRelease(fs); CFRelease(q); CFRelease(sq);
}

int main(void)
{
    names();
    CFTypeRef d = NULL;
    CHECK(H2ISPCaptureDeviceCreate(NULL, 0, &d) == 0 && d);
    CFArrayRef a = get(d, kFigCaptureDeviceProperty_StreamArray);
    CHECK(CFArrayGetCount(a) == 2);
    CFTypeRef ck = get(d, kFigCaptureDeviceProperty_Clock);   /* must be there, or nothing starts */
    CHECK(ck != NULL);
    if (ck)
        CFRelease(ck);
    CFTypeRef rear = CFArrayGetValueAtIndex(a, 0), front = CFArrayGetValueAtIndex(a, 1);
    CHECK(CFEqual(get(rear, kFigCaptureStreamProperty_PortType), kFigCapturePortType_Camera));
    CHECK(CFEqual(get(front, kFigCaptureStreamProperty_PortType), kFigCapturePortType_FrontFacingCamera));
    camera_test(rear, 1280);
    CHECK(exposed > 0);
    printf("  %d lens moves\n", moved);
    camera_test(front, 640);
    camera_test(rear, 1280);
    /* one running when the other starts: the second waits for the first */
    const struct vt *v = ((struct obj *)rear)->vt;
    v->cls->start(rear); usleep(50000);
    v->cls->start(front); usleep(50000);
    v->cls->stop(rear); usleep(300000);
    CHECK(camera == CAM_FRONT && owner);
    CFRelease(a);
    CFRelease(d);               /* with one still running */
    usleep(100000);
    CHECK(owner == 0 && freed == 3 && closed == opened && !misuse && started == stopped + 1);   /* the last one was invalidated: silent */
    CHECK(pools == 2 && !local);
    printf("h2isp: %d objects freed, %d/%d starts/stops, %d connections, %s\n", freed, started, stopped, opened, bad ? "FAILED" : "ok");
    return bad != 0;
}

/*
 * H2ISP.mediacapture: the cameras for iOS. Celestial (in mediaserverd) loads it from
 * /System/Library/MediaCapture when the kernel has a service of class AppleH2CamIn
 * (ours: kext/msmio/camsvc.c) and asks H2ISPCaptureDeviceCreate for a capture device:
 * an object with one stream per camera. A stream turns the camera's raw pictures into
 * 420f pixel buffers and puts them in its buffer queue. The interface was read from
 * the 4S's own H3ISP plug-in (docs/CAMERA-PLAN.md).
 *
 * Off: the file /private/var/surnia-camera-off. Log lines: "h2isp:" in the syslog.
 */
#include <dlfcn.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>

#include "../../kext/msmio/camuser.h"
#include "cf.h"
#include "convert.h"

#define CFSTR(s) ((CFStringRef)__builtin___CFStringMakeConstantString(s))
#define LOG(...) syslog(LOG_WARNING, "h2isp: " __VA_ARGS__)

/* ---- iOS's private interfaces ---- */

typedef int32_t OSStatus;
typedef CFTypeRef CMBaseObjectRef;
typedef struct { int64_t value; int32_t timescale; uint32_t flags; int64_t epoch; } CMTime;
typedef struct { CMTime duration, pts, dts; } CMTiming;
typedef struct { int32_t width, height; } CMDims;

extern OSStatus CMDerivedObjectCreate(CFAllocatorRef, const void *vtable, const void *classID, void *out);
extern void *CMBaseObjectGetDerivedStorage(CMBaseObjectRef);
extern const void *FigCaptureDeviceGetClassID(void), *FigCaptureStreamGetClassID(void);
extern CFTypeRef FigCaptureDeviceGetNotificationCenter(void);
extern void CMNotificationCenterPostNotification(CFTypeRef center, CFStringRef name, CFTypeRef object, CFTypeRef, uint32_t);
extern const void *CMBufferQueueGetCallbacksForUnsortedSampleBuffers(void);
extern OSStatus CMBufferQueueCreate(CFAllocatorRef, CFIndex capacity, const void *callbacks, CFTypeRef *out);
extern OSStatus CMBufferQueueEnqueue(CFTypeRef, CFTypeRef), CMBufferQueueReset(CFTypeRef);
extern CFIndex CMBufferQueueGetBufferCount(CFTypeRef);
extern OSStatus CMVideoFormatDescriptionCreate(CFAllocatorRef, uint32_t codec, int32_t w, int32_t h, CFDictionaryRef, CFTypeRef *);
extern OSStatus CMVideoFormatDescriptionCreateForImageBuffer(CFAllocatorRef, CFTypeRef, CFTypeRef *);
extern OSStatus CMSampleBufferCreateForImageBuffer(CFAllocatorRef, CFTypeRef image, Boolean ready, void *, void *, CFTypeRef format,
                                                   const CMTiming *, CFTypeRef *);
extern void CMSetAttachment(CFTypeRef, CFStringRef, CFTypeRef, uint32_t mode);
extern CMTime CMTimeMake(int64_t, int32_t);
extern int64_t FigHostTimeToNanoseconds(uint64_t);
extern CFTypeRef CMClockGetHostTimeClock(void);
extern int32_t CVPixelBufferPoolCreate(CFAllocatorRef, CFDictionaryRef, CFDictionaryRef, CFTypeRef *);
extern int32_t CVPixelBufferPoolCreatePixelBuffer(CFAllocatorRef, CFTypeRef, CFTypeRef *);
extern int32_t CVPixelBufferLockBaseAddress(CFTypeRef, uint64_t), CVPixelBufferUnlockBaseAddress(CFTypeRef, uint64_t);
extern void *CVPixelBufferGetBaseAddressOfPlane(CFTypeRef, size_t);
extern size_t CVPixelBufferGetBytesPerRowOfPlane(CFTypeRef, size_t);
extern const CFStringRef kCVPixelBufferPixelFormatTypeKey, kCVPixelBufferWidthKey, kCVPixelBufferHeightKey,
    kCVPixelBufferIOSurfacePropertiesKey, kCVPixelBufferBytesPerRowAlignmentKey, kCVPixelBufferPoolMinimumBufferCountKey,
    kCVImageBufferColorPrimaries_ITU_R_709_2, kCVImageBufferTransferFunction_ITU_R_709_2, kCVImageBufferYCbCrMatrix_ITU_R_601_4;

#define K extern const CFStringRef
K kFigCaptureProperty_SupportedPropertiesDictionary, kFigCaptureDeviceProperty_Clock, kFigCaptureDeviceProperty_StreamArray;
K kFigCaptureStreamProperty_BufferQueue, kFigCaptureStreamProperty_StillImageBufferQueue, kFigCaptureStreamProperty_BufferAllocator,
    kFigCaptureStreamProperty_SupportedFormatsArray, kFigCaptureStreamProperty_FormatDescription, kFigCaptureStreamProperty_FormatIndex,
    kFigCaptureStreamProperty_MaximumFrameRate, kFigCaptureStreamProperty_MinimumFrameRate, kFigCaptureStreamProperty_ModuleInfo,
    kFigCaptureStreamProperty_PortType, kFigCaptureStreamProperty_AttachRAW, kFigCaptureStreamProperty_FastSwitchMode,
    kFigCaptureStreamProperty_StillImageCaptureNow, kFigCaptureStreamProperty_AdditionalPTSOffset;
K kFigCapturePortType_Camera, kFigCapturePortType_FrontFacingCamera, kFigCapturePropertyValue_SensorID,
    kFigCapturePropertyValue_ModuleIntegratorInfo;
K kFigCapturePropertyTypeKey, kFigCapturePropertyType_Number, kFigCapturePropertyType_BufferQueue, kFigCapturePropertyType_Collection,
    kFigCapturePropertyType_String, kFigCapturePropertyType_Boolean, kFigCapturePropertyReadWriteStatusKey,
    kFigCapturePropertyReadWriteStatus_ReadOnly, kFigCapturePropertyReadWriteStatus_ReadWrite;
K kFigSupportedFormat_FormatDescription, kFigSupportedFormat_VideoMaxFrameRate, kFigSupportedFormat_VideoIsBinned,
    kFigSupportedFormat_VideoScaleFactor;
K kFigCaptureStreamNotification_StreamStarted, kFigCaptureStreamNotification_StreamStopped,
    kFigCaptureStreamNotification_StillImageCaptureFailure;
K kFigCaptureSampleBufferAttachmentKey_MetadataDictionary;
K kFigCaptureStreamMetadata_AEStable, kFigCaptureStreamMetadata_AWBStable, kFigCaptureStreamMetadata_AELimitsReached,
    kFigCaptureStreamMetadata_ExposureTime, kFigCaptureStreamMetadata_AGC, kFigCaptureStreamMetadata_SensorID;
#undef K

extern const mach_port_t kIOMasterPortDefault;
extern CFMutableDictionaryRef IOServiceMatching(const char *);
extern mach_port_t IOServiceGetMatchingService(mach_port_t, CFDictionaryRef);
extern kern_return_t IOServiceOpen(mach_port_t, task_port_t, uint32_t, mach_port_t *), IOServiceClose(mach_port_t), IOObjectRelease(mach_port_t);
extern kern_return_t IOConnectCallScalarMethod(mach_port_t, uint32_t, const uint64_t *, uint32_t, uint64_t *, uint32_t *);
extern kern_return_t IOConnectMapMemory(mach_port_t, uint32_t, task_port_t, vm_address_t *, vm_size_t *, uint32_t);

enum { ERR_NOTFOUND = -12784, ERR_INVALID = -12785, ERR_PARAM = -12780, ERR_START = -12786 };
#define F420 0x34323066u        /* '420f' */

/* ---- one camera ---- */

struct stream {
    CMBaseObjectRef self;       /* not retained */
    int cam, w, h;
    int dead;
    pthread_mutex_t lock;       /* start and stop */
    pthread_t thread;
    int running;
    volatile int run, stills;
    CFTypeRef queue, still_queue, format, pool;
    CFArrayRef formats;
    double max_rate, min_rate, pts_offset;
    int64_t last_still;
};

static CFNumberRef num(double v)
{
    float f = (float)v;
    int i = (int)v;
    return i == v ? CFNumberCreate(NULL, kCFNumberIntType, &i) : CFNumberCreate(NULL, kCFNumberFloatType, &f);
}

static void put(CFMutableDictionaryRef d, CFStringRef k, CFTypeRef v)   /* takes v */
{
    if (v) {
        CFDictionarySetValue(d, k, v);
        CFRelease(v);
    }
}

static CFMutableDictionaryRef dict(void)
{
    return CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
}

static CFTypeRef pool_new(int w, int h)
{
    CFTypeRef pool = NULL;
    CFMutableDictionaryRef a = dict(), p = dict(), surf = dict();
    int fmt = (int)F420;
    put(a, kCVPixelBufferPixelFormatTypeKey, CFNumberCreate(NULL, kCFNumberIntType, &fmt));
    put(a, kCVPixelBufferWidthKey, num(w));
    put(a, kCVPixelBufferHeightKey, num(h));
    put(a, kCVPixelBufferBytesPerRowAlignmentKey, num(64));
    /* Global: the compositor finds a picture by its surface's number, from its own process, and
     * draws nothing, without a word, when it may not have it (run of 2026-12-23: black preview). */
    CFDictionarySetValue(surf, CFSTR("IOSurfaceIsGlobal"), kCFBooleanTrue);
    put(a, kCVPixelBufferIOSurfacePropertiesKey, surf);
    put(p, kCVPixelBufferPoolMinimumBufferCountKey, num(4));
    int rc = CVPixelBufferPoolCreate(NULL, p, a, &pool);
    CFRelease(a);
    CFRelease(p);
    if (rc)
        LOG("no picture pool: %d", rc);
    return rc ? NULL : pool;
}

static void post(struct stream *s, CFStringRef name)
{
    CMNotificationCenterPostNotification(FigCaptureDeviceGetNotificationCenter(), name, s->self, NULL, 0);
}

static CFDictionaryRef metadata(const struct stream *s, const struct tone *t)
{
    CFMutableDictionaryRef m = dict();
    double lines = s->cam == CAM_REAR ? t->now.lines : 2000, gain = s->cam == CAM_REAR ? t->now.gain / 32.0 : 1;
    int steady = s->cam == CAM_FRONT || t->steady > 1;
    CFDictionarySetValue(m, kFigCaptureStreamMetadata_AEStable, steady ? kCFBooleanTrue : kCFBooleanFalse);
    CFDictionarySetValue(m, kFigCaptureStreamMetadata_AWBStable, steady ? kCFBooleanTrue : kCFBooleanFalse);
    CFDictionarySetValue(m, kFigCaptureStreamMetadata_AELimitsReached, kCFBooleanFalse);
    put(m, kFigCaptureStreamMetadata_ExposureTime, num(lines / CAM_LINES_PER_S));
    put(m, kFigCaptureStreamMetadata_AGC, num(gain * 256));
    put(m, kFigCaptureStreamMetadata_SensorID, num(s->cam == CAM_REAR ? 0x5e20 : 0x2280));
    return m;
}

static int deliver(struct stream *s, CFTypeRef image, uint64_t when, const struct tone *t, int still, unsigned *late)
{
    CFTypeRef sbuf = NULL;
    if (!s->format && CMVideoFormatDescriptionCreateForImageBuffer(NULL, image, &s->format))
        return -1;
    CMTiming tm;
    memset(&tm, 0, sizeof tm);
    tm.pts = CMTimeMake(FigHostTimeToNanoseconds(when) + (int64_t)(s->pts_offset * 1e9), 1000000000);
    int rc = CMSampleBufferCreateForImageBuffer(NULL, image, 1, NULL, NULL, s->format, &tm, &sbuf);
    if (rc)
        return rc;
    CFDictionaryRef m = metadata(s, t);
    CMSetAttachment(sbuf, kFigCaptureSampleBufferAttachmentKey_MetadataDictionary, m, 1);
    CFRelease(m);
    if (still) {
        __sync_fetch_and_sub(&s->stills, 1);
        rc = CMBufferQueueEnqueue(s->still_queue, sbuf);
        LOG("camera %d: still picture handed over (%d)", s->cam, rc);
    } else if (CMBufferQueueGetBufferCount(s->queue) < 2) {
        rc = CMBufferQueueEnqueue(s->queue, sbuf);
    } else {
        ++*late;
    }
    CFRelease(sbuf);
    return rc;
}

static mach_port_t cam_open(void)
{
    mach_port_t c = 0, svc = IOServiceGetMatchingService(kIOMasterPortDefault, IOServiceMatching(CAM_CLASS));
    kern_return_t kr = svc ? IOServiceOpen(svc, mach_task_self(), 0, &c) : KERN_FAILURE;
    if (svc)
        IOObjectRelease(svc);
    if (kr)
        LOG("no camera service: %#x", kr);
    return kr ? 0 : c;
}

static void photo_tick(void);

static void *stream_thread(void *arg)
{
    struct stream *s = arg;
    CFTypeRef self = CFRetain(s->self);         /* s stays while this runs */
    struct tone *tone = calloc(1, sizeof *tone);
    uint64_t in[3], o[4] = { 0 }, seq = 0, t0 = mach_absolute_time();
    uint32_t n = 4;
    unsigned got = 0, failed = 0, late = 0;
    int motor = 1, focusing = 0;
    vm_address_t at = 0;
    vm_size_t size = 0;
    mach_port_t c = cam_open();
    kern_return_t kr = KERN_FAILURE;
    if (tone && c) {
        in[0] = (uint64_t)s->cam;
        in[1] = CAM_HALF;
        for (int i = 0; i < 20 && s->run; i++) {        /* the other camera may still be stopping */
            n = 4;
            kr = IOConnectCallScalarMethod(c, CAM_START, in, 2, o, &n);
            if (kr != (kern_return_t)0xe00002c5)
                break;
            usleep(100000);
        }
        if (!kr)
            kr = IOConnectMapMemory(c, 0, mach_task_self(), &at, &size, CAM_MAP_OPTIONS);
    }
    LOG("camera %d start: %#x, %u x %u", s->cam, kr, (unsigned)o[0], (unsigned)o[1]);
    unsigned line = (unsigned)o[2], step = (unsigned)o[3];
    if (!kr && ((int)o[0] != s->w || (int)o[1] != s->h))
        kr = KERN_FAILURE;
    struct focus focus = { 0 };
    if (!kr && s->cam == CAM_REAR)
        tone_start(tone, 0);
    while (!kr && s->run) {
        in[0] = seq;
        in[1] = 500;
        n = 4;
        kern_return_t w = IOConnectCallScalarMethod(c, CAM_WAIT, in, 2, o, &n);
        if (w == (kern_return_t)0xe00002d6 && ++failed < 20)
            continue;
        if (w) {
            LOG("camera %d: no more pictures: %#x", s->cam, w);
            break;
        }
        failed = 0;
        seq = o[1];
        uint64_t when = o[2] | o[3] << 32;
        const uint8_t *raw = (const uint8_t *)at + o[0] * step;
        CFTypeRef image = NULL;
        if (CVPixelBufferPoolCreatePixelBuffer(NULL, s->pool, &image) || !image) {
            usleep(10000);
            continue;
        }
        CVPixelBufferLockBaseAddress(image, 0);
        uint8_t *y = CVPixelBufferGetBaseAddressOfPlane(image, 0), *uv = CVPixelBufferGetBaseAddressOfPlane(image, 1);
        unsigned ys = (unsigned)CVPixelBufferGetBytesPerRowOfPlane(image, 0), us = (unsigned)CVPixelBufferGetBytesPerRowOfPlane(image, 1);
        int still = s->stills > 0;
        if (s->cam == CAM_FRONT)
            front_picture(raw, y, ys, uv, us, still);
        else
            rear_picture(tone, raw, line, (unsigned)s->w, (unsigned)s->h, y, ys, uv, us);
        unsigned bright = got < 100 ? brightness(y, ys, (unsigned)s->w, (unsigned)s->h) : 0;
        CVPixelBufferUnlockBaseAddress(image, 0);
        struct expo e;
        if (s->cam == CAM_REAR && tone_next(tone, &e)) {
            in[0] = e.lines;
            in[1] = e.gain;
            in[2] = e.frame;
            n = 0;
            IOConnectCallScalarMethod(c, CAM_EXPOSE, in, 3, NULL, &n);
        }
        uint32_t pos;
        if (s->cam == CAM_REAR && motor &&
            focus_next(&focus, rear_sharpness(raw, line, (unsigned)s->w, (unsigned)s->h, tone->mean), tone->steady > 0, &pos)) {
            in[0] = pos;
            n = 0;
            motor = !IOConnectCallScalarMethod(c, CAM_FOCUS, in, 1, NULL, &n);
        }
        if (focus.state != F_HOLD) {
            focusing = 1;
        } else if (focusing) {
            focusing = 0;
            if (focus.scans <= 20)
                LOG("camera %d: focus %u at %d of 1023, detail %u (least %u), gain %u/32, motor %s", s->cam, focus.scans, focus.best,
                    focus.top, focus.low, (unsigned)tone->now.gain, motor ? "ok" : "DOES NOT ANSWER");
        }
        int rc = deliver(s, image, when, tone, still, &late);
        photo_tick();
        CFRelease(image);
        if (++got == 1 || got == 30 || got == 100 || rc)
            LOG("camera %d: picture %u (number %u from the camera) after %u ms, brightness %u of 255, %u not taken: %d", s->cam,
                got, (unsigned)seq, (unsigned)((mach_absolute_time() - t0) / 19200), bright, late, rc);
    }
    if (c) {
        n = 0;
        IOConnectCallScalarMethod(c, CAM_STOP, NULL, 0, NULL, &n);
        if (at)
            vm_deallocate(mach_task_self(), at, size);
        IOServiceClose(c);
    }
    LOG("camera %d stopped after %u pictures, %u not taken", s->cam, got, late);
    free(tone);
    CFRelease(self);
    return NULL;
}

static OSStatus stream_start(CMBaseObjectRef obj)
{
    struct stream *s = CMBaseObjectGetDerivedStorage(obj);
    OSStatus rc = 0;
    int fresh = 0;
    pthread_mutex_lock(&s->lock);
    if (s->dead) {
        rc = ERR_INVALID;
    } else if (!s->running) {
        if (!s->pool)
            s->pool = pool_new(s->w, s->h);
        s->run = 1;
        s->stills = 0;
        CMBufferQueueReset(s->queue);           /* nothing left over from last time */
        CMBufferQueueReset(s->still_queue);
        if (!s->pool || pthread_create(&s->thread, NULL, stream_thread, s))
            rc = ERR_START;
        else
            s->running = fresh = 1;
    }
    pthread_mutex_unlock(&s->lock);
    if (fresh)
        post(s, kFigCaptureStreamNotification_StreamStarted);
    return rc;
}

static OSStatus stream_stop(CMBaseObjectRef obj)
{
    struct stream *s = CMBaseObjectGetDerivedStorage(obj);
    pthread_mutex_lock(&s->lock);
    int was = s->running;
    if (was) {
        s->run = 0;
        if (pthread_equal(s->thread, pthread_self()))
            pthread_detach(s->thread);          /* stopped from a queue's callback */
        else
            pthread_join(s->thread, NULL);
        s->running = 0;
    }
    pthread_mutex_unlock(&s->lock);
    if (was && !s->dead)
        post(s, kFigCaptureStreamNotification_StreamStopped);
    return 0;
}

static OSStatus stream_invalidate(CMBaseObjectRef obj)
{
    struct stream *s = CMBaseObjectGetDerivedStorage(obj);
    s->dead = 1;
    return stream_stop(obj);
}

static void drop(CFTypeRef *p)
{
    if (*p)
        CFRelease(*p);
    *p = NULL;
}

static void stream_finalize(CMBaseObjectRef obj)
{
    struct stream *s = CMBaseObjectGetDerivedStorage(obj);
    stream_invalidate(obj);
    drop(&s->queue);
    drop(&s->still_queue);
    drop(&s->format);
    drop(&s->pool);
    drop((CFTypeRef *)&s->formats);
    pthread_mutex_destroy(&s->lock);
}

/* ---- properties ---- */

static void describe(CFMutableDictionaryRef d, CFStringRef key, CFStringRef type, CFStringRef rw)
{
    CFMutableDictionaryRef p = dict();
    CFDictionarySetValue(p, kFigCapturePropertyTypeKey, type);
    CFDictionarySetValue(p, kFigCapturePropertyReadWriteStatusKey, rw);
    put(d, key, p);
}

/* What is left out, Celestial does not use: focus, torch, exposure points, HDR ... */
static CFDictionaryRef stream_supported(void)
{
    CFMutableDictionaryRef d = dict();
    CFStringRef r = kFigCapturePropertyReadWriteStatus_ReadOnly, w = kFigCapturePropertyReadWriteStatus_ReadWrite;
    describe(d, kFigCaptureStreamProperty_BufferQueue, kFigCapturePropertyType_BufferQueue, r);
    describe(d, kFigCaptureStreamProperty_StillImageBufferQueue, kFigCapturePropertyType_BufferQueue, r);
    describe(d, kFigCaptureStreamProperty_SupportedFormatsArray, kFigCapturePropertyType_Collection, r);
    describe(d, kFigCaptureStreamProperty_FormatIndex, kFigCapturePropertyType_Number, w);
    describe(d, kFigCaptureStreamProperty_MaximumFrameRate, kFigCapturePropertyType_Number, w);
    describe(d, kFigCaptureStreamProperty_MinimumFrameRate, kFigCapturePropertyType_Number, w);
    describe(d, kFigCaptureStreamProperty_ModuleInfo, kFigCapturePropertyType_Collection, r);
    describe(d, kFigCaptureStreamProperty_PortType, kFigCapturePropertyType_String, r);
    describe(d, kFigCaptureStreamProperty_StillImageCaptureNow, kFigCapturePropertyType_Boolean, w);
    return d;
}

static CFArrayRef formats_new(const struct stream *s)
{
    CFTypeRef fd = NULL;
    if (CMVideoFormatDescriptionCreate(NULL, F420, s->w, s->h, NULL, &fd))
        return NULL;
    CFMutableDictionaryRef f = dict();
    put(f, kFigSupportedFormat_FormatDescription, fd);
    put(f, kFigSupportedFormat_VideoMaxFrameRate, num(30));
    CFDictionarySetValue(f, kFigSupportedFormat_VideoIsBinned, kCFBooleanFalse);
    put(f, kFigSupportedFormat_VideoScaleFactor, num(1));
    CFArrayRef a = CFArrayCreate(NULL, (const void **)&f, 1, &kCFTypeArrayCallBacks);
    CFRelease(f);
    return a;
}

static CFTypeRef keep(CFTypeRef v) { return v ? CFRetain(v) : NULL; }

static void unknown(const char *what, CFStringRef key)
{
    char b[100] = "?";
    CFStringGetCString(key, b, sizeof b, kCFStringEncodingUTF8);
    static int said;
    if (__sync_fetch_and_add(&said, 1) < 150)
        LOG("%s %s: not supported", what, b);
}

/* What the colours mean. Celestial tears the camera down and starts over, for ever, unless it
 * gets all three (_livesource_configureVideoProcessingChain, 33e0cb82; first run, 2026-12-23).
 * Named by their text: the constants are in another framework than the rest. */
static CFTypeRef colours(CFStringRef key)
{
    char b[40];
    if (!CFStringGetCString(key, b, sizeof b, kCFStringEncodingUTF8))
        return NULL;
    return !strcmp(b, "ColorPrimaries") ? kCVImageBufferColorPrimaries_ITU_R_709_2
         : !strcmp(b, "TransferFunction") ? kCVImageBufferTransferFunction_ITU_R_709_2
         : !strcmp(b, "YCbCrMatrix") ? kCVImageBufferYCbCrMatrix_ITU_R_601_4 : NULL;
}

static OSStatus stream_copy(CMBaseObjectRef obj, CFStringRef key, CFAllocatorRef a, void *out)
{
    struct stream *s = CMBaseObjectGetDerivedStorage(obj);
    CFTypeRef v = NULL;
#define IS(k) CFEqual(key, k)
    if (!key || !out)
        return ERR_PARAM;
    if (s->dead)
        return ERR_INVALID;
    if (IS(kFigCaptureStreamProperty_BufferQueue))
        v = keep(s->queue);
    else if (IS(kFigCaptureStreamProperty_StillImageBufferQueue))
        v = keep(s->still_queue);
    else if (IS(kFigCaptureStreamProperty_BufferAllocator))
        v = keep(kCFAllocatorSystemDefault);
    else if (IS(kFigCaptureStreamProperty_SupportedFormatsArray))
        v = keep(s->formats);
    else if (IS(kFigCaptureStreamProperty_FormatDescription))
        v = s->formats ? keep(CFDictionaryGetValue(CFArrayGetValueAtIndex(s->formats, 0), kFigSupportedFormat_FormatDescription)) : NULL;
    else if (IS(kFigCaptureStreamProperty_FormatIndex))
        v = num(0);
    else if (IS(kFigCaptureStreamProperty_MaximumFrameRate))
        v = num(s->max_rate);
    else if (IS(kFigCaptureStreamProperty_MinimumFrameRate))
        v = num(s->min_rate);
    else if (IS(kFigCaptureStreamProperty_PortType))
        v = keep(s->cam == CAM_FRONT ? kFigCapturePortType_FrontFacingCamera : kFigCapturePortType_Camera);
    else if (IS(kFigCaptureStreamProperty_AttachRAW) || IS(kFigCaptureStreamProperty_FastSwitchMode))
        v = keep(kCFBooleanFalse);
    else if (IS(kFigCaptureProperty_SupportedPropertiesDictionary))
        v = stream_supported();
    else if (IS(kFigCaptureStreamProperty_ModuleInfo)) {
        CFMutableDictionaryRef m = dict();
        put(m, kFigCapturePropertyValue_SensorID, num(s->cam == CAM_REAR ? 0x5e20 : 0x2280));
        put(m, kFigCapturePropertyValue_ModuleIntegratorInfo, num(0));
        v = m;
    } else if (IS(kFigCaptureStreamProperty_AdditionalPTSOffset)) {
        v = num(0);
    } else if ((v = colours(key))) {
        CFRetain(v);
    } else {
        unknown("get", key);
        return ERR_NOTFOUND;
    }
    *(CFTypeRef *)out = v;
    return 0;
}

static double value(CFTypeRef v, double other)
{
    double d = other;
    if (v && CFGetTypeID(v) == CFNumberGetTypeID())
        CFNumberGetValue(v, kCFNumberDoubleType, &d);
    return d;
}

static OSStatus stream_set(CMBaseObjectRef obj, CFStringRef key, CFTypeRef v)
{
    struct stream *s = CMBaseObjectGetDerivedStorage(obj);
    if (!key)
        return ERR_PARAM;
    if (s->dead)
        return ERR_INVALID;
    if (IS(kFigCaptureStreamProperty_StillImageCaptureNow)) {
        if (!s->running)
            return ERR_START;
        LOG("camera %d: still picture asked for", s->cam);
        __sync_fetch_and_add(&s->stills, 1);
    } else if (IS(kFigCaptureStreamProperty_FormatIndex)) {
        return value(v, 0) == 0 ? 0 : ERR_PARAM;
    } else if (IS(kFigCaptureStreamProperty_MaximumFrameRate)) {
        s->max_rate = value(v, s->max_rate);
    } else if (IS(kFigCaptureStreamProperty_MinimumFrameRate)) {
        s->min_rate = value(v, s->min_rate);
    } else if (IS(kFigCaptureStreamProperty_AdditionalPTSOffset)) {
        s->pts_offset = 0;
    }
    else
        unknown("set", key);
    return 0;                   /* the rest asks for things this camera does by itself or not at all */
}

/* ---- the device ---- */

struct device { CFArrayRef streams; int dead; };

/* What became of a photo: Celestial tells only the app, and the app tells nobody. */
/* A name of Celestial's. mediaserverd loads that privately: RTLD_DEFAULT does not see it (the photo
 * listener heard nothing for two runs because of that). */
static const CFStringRef *celestial(const char *name)
{
    static void *lib;
    if (!lib)
        lib = dlopen("/System/Library/PrivateFrameworks/Celestial.framework/Celestial", RTLD_LAZY | RTLD_NOLOAD);
    return dlsym(lib ? lib : RTLD_DEFAULT, name);
}

static void photo_result(CFTypeRef center, void *me, CFStringRef name, CFTypeRef recorder, CFDictionaryRef info)
{
    const char *const keys[] = { "kFigRecorderNotificationInfoKey_PhotoError", "kFigRecorderNotificationInfoKey_JpegSurfaceSize",
                                 "kFigRecorderNotificationInfoKey_PreviewImageSurfaceSize" };
    int v[3] = { 0 };
    for (int i = 0; info && i < 3; i++) {
        const CFStringRef *k = celestial(keys[i]);
        CFTypeRef n = k ? CFDictionaryGetValue(info, *k) : NULL;
        if (n && CFGetTypeID(n) == CFNumberGetTypeID())
            CFNumberGetValue(n, kCFNumberIntType, &v[i]);
    }
    LOG("photo taken: error %d, JPEG in %d bytes, thumbnail in %d", v[0], v[1], v[2]);
}

/* Where a photo gets lost (2026-12-27: none was ever saved, no word why). For three seconds after the
 * shutter: every step Celestial announces, the errors its frameworks count silently (FigSignalErrorAt,
 * hooked with the card's Substrate when that is there) with their places, and the live source's own flags. */
static volatile uint64_t photo_until;
static volatile int photo_lines;
static CFTypeRef photo_source;

static int photo_say(void)
{
    return mach_absolute_time() < photo_until && __sync_fetch_and_add(&photo_lines, 1) < 120;
}

static int32_t (*fig_error)(int32_t, int, int, int, int, int, int);
static int32_t fig_error_said(int32_t e, int a, int b, int c, int d, int f, int g)
{
    void *from = __builtin_return_address(0);
    if (photo_say()) {
        Dl_info i;
        if (dladdr(from, &i) && i.dli_sname)
            LOG("photo: error %d in %s + %u", (int)e, i.dli_sname, (unsigned)((uintptr_t)from - (uintptr_t)i.dli_saddr));
        else
            LOG("photo: error %d at %p", (int)e, from);
    }
    return fig_error(e, a, b, c, d, f, g);
}

/* Offsets: iOS 6.1.3's _livesource_CaptureStillImageNow. Copied by the kernel, so that a wrong one is no crash. */
static void photo_state(const char *when)
{
    uint8_t b[0x2a0];
    vm_size_t got = 0;
    CFTypeRef o = photo_source;
    void *st = o ? CMBaseObjectGetDerivedStorage(o) : NULL;
    if (!st || vm_read_overwrite(mach_task_self(), (vm_address_t)st, sizeof b, (vm_address_t)b, &got))
        return;
    uint32_t last, queue;
    memcpy(&last, b + 0x208, 4);
    memcpy(&queue, b + 0x1dc, 4);
    LOG("photo: %s: from preview %u, time machine %u %u, flash %u, asked %u, wants next %u, stream stills %u, last frame %s, %d queued", when,
        b[0x20], b[0x5b], b[0x5d], b[0x5c], b[0x121], b[0x174], b[0x123], last ? "there" : "NONE",
        queue ? (int)CMBufferQueueGetBufferCount((CFTypeRef)(uintptr_t)queue) : -1);
}

static void photo_step(CFTypeRef center, void *me, CFStringRef name, CFTypeRef object, CFDictionaryRef info)
{
    const char *n = me;
    if (!strcmp(n, "kFigLiveSourceNotification_WillCapturePhoto")) {
        photo_lines = 0;
        photo_until = mach_absolute_time() + 3u * 19200000ull;
        if (object && !photo_source)
            photo_source = CFRetain(object);        /* until 45 pictures later */
        photo_state("shutter");
    }
    if (photo_say())
        LOG("photo: %s", n + 4);
}

/* From the camera's thread, once a picture. */
static void photo_tick(void)
{
    static int left;
    static uint64_t seen;
    if (seen != photo_until) {
        seen = photo_until;
        left = 45;
    }
    if (left && (--left == 40 || left == 25 || !left))
        photo_state(left == 40 ? "5 pictures later" : left ? "20 pictures later" : "45 pictures later");
    if (seen && !left && photo_source) {
        CFTypeRef o = photo_source;
        photo_source = NULL;
        CFRelease(o);
    }
}

/* Photos need two pictures made from the preview's: BGRA for iOS's software JPEG encoder and a small
 * BGRA one. VideoToolbox leaves both to the 4S's scaler chip and gives -12905 here (seen 2026-12-27), and
 * the photo is thrown away. So Celestial's calls come here first: what VideoToolbox cannot do, pic_transfer does. */
typedef struct { float x, y, w, h; } Rect4;
extern uint32_t CVPixelBufferGetPixelFormatType(CFTypeRef);
extern size_t CVPixelBufferGetWidth(CFTypeRef), CVPixelBufferGetHeight(CFTypeRef), CVPixelBufferGetBytesPerRow(CFTypeRef);
extern void *CVPixelBufferGetBaseAddress(CFTypeRef);
extern Rect4 CVImageBufferGetCleanRect(CFTypeRef);

static void pic_of(CFTypeRef b, struct pic *p)
{
    p->format = CVPixelBufferGetPixelFormatType(b);
    p->w = (unsigned)CVPixelBufferGetWidth(b);
    p->h = (unsigned)CVPixelBufferGetHeight(b);
    int planes = p->format == PIC_420F || p->format == PIC_420V ? 2 : 0;
    for (int i = 0; i < 2; i++) {
        p->p[i] = planes ? CVPixelBufferGetBaseAddressOfPlane(b, (size_t)i) : i ? NULL : CVPixelBufferGetBaseAddress(b);
        p->step[i] = (unsigned)(planes ? CVPixelBufferGetBytesPerRowOfPlane(b, (size_t)i) : i ? 0 : CVPixelBufferGetBytesPerRow(b));
    }
}

static OSStatus transfer_here(CFTypeRef from, CFTypeRef to, OSStatus was, const char *what)
{
    static int said;
    struct pic a, b;
    int rc = -1;
    uint64_t t = mach_absolute_time();
    if (!from || !to || CVPixelBufferLockBaseAddress(from, 1))
        return was;
    if (!CVPixelBufferLockBaseAddress(to, 0)) {
        pic_of(from, &a);
        pic_of(to, &b);
        Rect4 c = CVImageBufferGetCleanRect(from);          /* the zoomed or cropped part, or all */
        unsigned x = 0, y = 0, w = a.w, h = a.h;
        if (c.x >= 0 && c.y >= 0 && c.w >= 2 && c.h >= 2 && c.x + c.w <= (float)a.w && c.y + c.h <= (float)a.h)
            x = (unsigned)c.x & ~1u, y = (unsigned)c.y & ~1u, w = (unsigned)c.w, h = (unsigned)c.h;
        if (a.p[0] && a.p[1] && b.p[0] && (b.p[1] || b.format == PIC_BGRA || b.format == PIC_L565))
            rc = pic_transfer(&a, x, y, w, h, &b);
        CVPixelBufferUnlockBaseAddress(to, 0);
        if (__sync_fetch_and_add(&said, 1) < 30)
            LOG("%s gave %d; here: %u x %u %08x, part %u,%u %u x %u, to %u x %u %08x: %s, %u ms", what, (int)was, a.w, a.h,
                (unsigned)a.format, x, y, w, h, b.w, b.h, (unsigned)b.format, rc ? "NOT done" : "done",
                (unsigned)((mach_absolute_time() - t) / 19200));
    }
    CVPixelBufferUnlockBaseAddress(from, 1);
    return rc ? was : 0;
}

static OSStatus (*vt_transfer)(CFTypeRef, CFTypeRef, CFTypeRef), (*vt_rotate)(CFTypeRef, CFTypeRef, CFTypeRef);
static OSStatus transfer(CFTypeRef session, CFTypeRef from, CFTypeRef to)
{
    OSStatus rc = vt_transfer(session, from, to);
    return rc ? transfer_here(from, to, rc, "transfer") : 0;
}

static OSStatus rotate(CFTypeRef session, CFTypeRef from, CFTypeRef to)     /* upright pictures only: no turning here */
{
    OSStatus rc = vt_rotate(session, from, to);
    return rc ? transfer_here(from, to, rc, "rotation") : 0;
}

/* Celestial's own import pointers (6.1.3, N94), changed only when they hold what they should. */
static void photos_without_scaler(void)
{
    static const struct { uint32_t at, holds; void *mine; void **old; const char *name; } c[] = {
        { 0x39d12c40, 0x334c1119, (void *)transfer, (void **)&vt_transfer, "transfer" },
        { 0x39d12c30, 0x334dedc9, (void *)rotate, (void **)&vt_rotate, "rotation" },
    };
    static int once;
    const CFStringRef *k = celestial("kFigRecorderNotification_PhotoTaken");
    if (!k || __sync_fetch_and_add(&once, 1))
        return;
    uint32_t slide = (uint32_t)(uintptr_t)k - 0x39d1c5f4u;
    for (int i = 0; i < 2; i++) {
        uint32_t now = 0, mine = (uint32_t)(uintptr_t)c[i].mine;
        vm_size_t got = 0;
        kern_return_t kr = vm_read_overwrite(mach_task_self(), c[i].at + slide, 4, (vm_address_t)&now, &got);
        if (!kr && now == c[i].holds + slide) {
            *c[i].old = (void *)(uintptr_t)now;
            kr = vm_write(mach_task_self(), c[i].at + slide, (vm_offset_t)&mine, 4);
            LOG("photos: %s taken over: %#x", c[i].name, kr);
        } else {
            LOG("photos: %s NOT taken over: %#x, holds %08x", c[i].name, kr, (unsigned)now);
        }
    }
}

static void watch_photos(void)
{
    static const char *const steps[] = {
        "kFigLiveSourceNotification_WillCapturePhoto", "kFigLiveSourceNotification_DidCapturePhoto",
        "kFigLiveSourceNotification_StillImageFailed", "kFigLiveSourceNotification_CaptureFailed",
        "kFigLiveSourceNotification_PreviewFailed", "kFigRecorderNotification_WillCapturePhoto",
        "kFigRecorderNotification_DidCapturePhoto", "kFigRecorderNotification_PhotoStillImageSampleBufferReady",
        "kFigRecorderNotification_PhotoPreviewImageReady",
    };
    static int me, once;
    CFTypeRef (*center)(void) = dlsym(RTLD_DEFAULT, "CMNotificationCenterGetDefaultLocalCenter");
    OSStatus (*add)(CFTypeRef, const void *, void *, CFStringRef, CFTypeRef, uint32_t) = dlsym(RTLD_DEFAULT, "CMNotificationCenterAddListener");
    const CFStringRef *name = celestial("kFigRecorderNotification_PhotoTaken");
    if (__sync_fetch_and_add(&once, 1))
        return;
    int heard = 0;
    if (center && add) {
        if (name && !add(center(), &me, photo_result, *name, NULL, 0))
            heard++;
        for (unsigned i = 0; i < sizeof steps / sizeof steps[0]; i++) {
            const CFStringRef *k = celestial(steps[i]);
            if (k && !add(center(), steps[i], photo_step, *k, NULL, 0))
                heard++;
        }
    }
    void (*hook)(void *, void *, void **) = dlsym(RTLD_DEFAULT, "MSHookFunction");
    if (!hook) {
        void *lib = dlopen("/Library/Frameworks/CydiaSubstrate.framework/CydiaSubstrate", RTLD_LAZY);
        hook = lib ? dlsym(lib, "MSHookFunction") : NULL;
    }
    void *f = dlsym(RTLD_DEFAULT, "FigSignalErrorAt");
    if (hook && f)
        hook(f, fig_error_said, (void **)&fig_error);
    LOG("photo: listening for %d of %d steps, errors %s", heard, (int)(sizeof steps / sizeof steps[0]) + 1, fig_error ? "too" : "not");
}

static OSStatus device_invalidate(CMBaseObjectRef obj)
{
    struct device *d = CMBaseObjectGetDerivedStorage(obj);
    d->dead = 1;
    for (CFIndex i = 0; d->streams && i < CFArrayGetCount(d->streams); i++)
        stream_invalidate(CFArrayGetValueAtIndex(d->streams, i));
    return 0;
}

static void device_finalize(CMBaseObjectRef obj)
{
    struct device *d = CMBaseObjectGetDerivedStorage(obj);
    device_invalidate(obj);     /* a running stream keeps itself */
    drop((CFTypeRef *)&d->streams);
}

static OSStatus device_copy(CMBaseObjectRef obj, CFStringRef key, CFAllocatorRef a, void *out)
{
    struct device *d = CMBaseObjectGetDerivedStorage(obj);
    if (!key || !out)
        return ERR_PARAM;
    if (d->dead)
        return ERR_INVALID;
    CFTypeRef v = NULL;
    if (IS(kFigCaptureDeviceProperty_StreamArray)) {
        v = keep(d->streams);
    } else if (IS(kFigCaptureProperty_SupportedPropertiesDictionary)) {
        CFMutableDictionaryRef m = dict();
        describe(m, kFigCaptureDeviceProperty_StreamArray, kFigCapturePropertyType_Collection, kFigCapturePropertyReadWriteStatus_ReadOnly);
        v = m;
    } else if (IS(kFigCaptureDeviceProperty_Clock)) {
        /* Without a clock from the camera or the microphone Celestial gives up before it starts
         * the stream, and says nothing (33e0426a; run of 2026-12-23: shutter closed, no start). */
        v = keep(CMClockGetHostTimeClock());
    } else {
        unknown("device get", key);
        return ERR_NOTFOUND;
    }
    *(CFTypeRef *)out = v;
    return 0;
}

static OSStatus device_set(CMBaseObjectRef obj, CFStringRef key, CFTypeRef v) { return ERR_NOTFOUND; }

/* ---- tables ---- */

struct base_class {
    uint32_t version, storage;
    void *equal;
    OSStatus (*invalidate)(CMBaseObjectRef);
    void (*finalize)(CMBaseObjectRef);
    void *debug;
    OSStatus (*copy)(CMBaseObjectRef, CFStringRef, CFAllocatorRef, void *);
    OSStatus (*set)(CMBaseObjectRef, CFStringRef, CFTypeRef);
    void *more[4];
};
struct stream_class { uint32_t version; OSStatus (*start)(CMBaseObjectRef), (*stop)(CMBaseObjectRef); void *more[4]; };
struct device_class { uint32_t version; void *more[4]; };
struct vtable { void *zero; const struct base_class *base; const void *cls; };

static const struct base_class stream_base = { .version = 1, .storage = sizeof(struct stream), .invalidate = stream_invalidate,
    .finalize = stream_finalize, .copy = stream_copy, .set = stream_set };
static const struct stream_class stream_cls = { .version = 1, .start = stream_start, .stop = stream_stop };
static const struct vtable stream_vt = { 0, &stream_base, &stream_cls };
static const struct base_class device_base = { .version = 1, .storage = sizeof(struct device), .invalidate = device_invalidate,
    .finalize = device_finalize, .copy = device_copy, .set = device_set };
static const struct device_class device_cls = { .version = 1 };
static const struct vtable device_vt = { 0, &device_base, &device_cls };

static CMBaseObjectRef stream_new(int cam)
{
    CMBaseObjectRef obj = NULL;
    OSStatus rc = CMDerivedObjectCreate(NULL, &stream_vt, FigCaptureStreamGetClassID(), &obj);
    if (rc || !obj) {
        LOG("no stream object: %d", (int)rc);
        return NULL;
    }
    struct stream *s = CMBaseObjectGetDerivedStorage(obj);
    memset(s, 0, sizeof *s);
    s->self = obj;
    s->cam = cam;
    s->w = cam == CAM_FRONT ? 640 : 1280;
    s->h = cam == CAM_FRONT ? 480 : 960;
    s->max_rate = 30;
    s->min_rate = 15;
    pthread_mutex_init(&s->lock, NULL);
    s->formats = formats_new(s);
    if (!s->formats || CMBufferQueueCreate(NULL, 0, CMBufferQueueGetCallbacksForUnsortedSampleBuffers(), &s->queue) ||
        CMBufferQueueCreate(NULL, 0, CMBufferQueueGetCallbacksForUnsortedSampleBuffers(), &s->still_queue)) {
        LOG("no queues");
        CFRelease(obj);
        return NULL;
    }
    return obj;
}

__attribute__((visibility("default")))
OSStatus H2ISPCaptureDeviceCreate(CFAllocatorRef alloc, uint32_t zero, CMBaseObjectRef *out)
{
    uint64_t o[4] = { 0 };
    uint32_t n = 3;
    if (!out)
        return ERR_PARAM;
    *out = NULL;
    if (!access("/private/var/surnia-camera-off", F_OK))
        return ERR_NOTFOUND;
    mach_port_t c = cam_open();
    kern_return_t kr = c ? IOConnectCallScalarMethod(c, CAM_INFO, NULL, 0, o, &n) : KERN_FAILURE;
    if (c)
        IOServiceClose(c);
    static int said;
    int say = __sync_fetch_and_add(&said, 1) < 20;      /* a camera that fails is made again and again */
    if (say)
        LOG("sensors %04x %04x, focus motor %02x (%#x)", (unsigned)o[0], (unsigned)o[1], (unsigned)o[2], kr);
    if (kr)
        return ERR_NOTFOUND;
    CFMutableArrayRef list = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
    for (int cam = 0; cam < 2; cam++) {
        CMBaseObjectRef s = o[cam] == (cam == CAM_REAR ? 0x5e20 : 0x2280) ? stream_new(cam) : NULL;
        if (s) {
            CFArrayAppendValue(list, s);
            CFRelease(s);
        }
    }
    CMBaseObjectRef obj = NULL;
    OSStatus rc = CMDerivedObjectCreate(NULL, &device_vt, FigCaptureDeviceGetClassID(), &obj);
    if (rc || !obj) {
        CFRelease(list);
        LOG("no device object: %d", (int)rc);
        return rc ? rc : ERR_START;
    }
    struct device *d = CMBaseObjectGetDerivedStorage(obj);
    d->streams = list;
    d->dead = 0;
    *out = obj;
    watch_photos();
    photos_without_scaler();
    if (say)
        LOG("device made with %d cameras", (int)CFArrayGetCount(list));
    return 0;
}

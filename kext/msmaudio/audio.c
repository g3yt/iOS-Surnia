/*
 * MSMAudio: an IOAudio2Device with one output and one input stream and no
 * hardware yet.
 *
 * iOS 6's CoreAudio HAL (HAL_IOA2PhysicalDevice) talks to any
 * IOAudio2Device: it reads the device's properties, maps its buffers and
 * calls its methods through IOAudio2DeviceUserClient, which forwards every
 * method to a device vtable slot (docs/AUDIO-PLAN.md has the decoded table).
 * This class is the smallest such device. It plays into a ring buffer in
 * memory and keeps time with the kernel clock, as if a DMA engine read the
 * ring at 44.1 kHz: the zero timestamp (sample time, host time) is
 * written into the device's shared status block each time the ring wraps.
 * Nothing is heard. Its purpose is to prove the iOS side (does mediaserverd
 * take the device, does a sound "play" and finish) before LPASS and the
 * PM8916 codec are driven (docs/AUDIO-PLAN.md, steps 2 and 3).
 *
 * Interface read from IOAudio2Family 1.0 and AppleARMIISAudio's
 * AppleARMDMAAudioDevice (10B329 N94), which overrides the same slots.
 */
#include "kern.h"
#include "msmaudio.h"

/* IOAudio2Device vtable slots (IOService's 206, then the family's 21). */
enum {
    VT_A2_START_IO = 207,     /* user-client method 0 */
    VT_A2_STOP_IO = 208,      /* method 1 */
    VT_A2_STATUS = 210,       /* the shared status block's bytes (40, at +0x58) */
    VT_A2_SET_RATE = 220,     /* method 4: (const void *in, size 8) */
    VT_A2_SET_FORMAT = 221,   /* method 5: (stream ID, const ASBD *, size 40) */
    VT_A2_STREAM_MEMORY = 224,/* clientMemoryForType 0x1xxxxxxx: (stream ID, IOOptionBits *, md **) */
    VT_A2_SLOTS = 227,
};
#define SIZEOF_IOAUDIO2DEVICE 0x6cu

/* The one format: 44.1 kHz, 16-bit signed, packed, stereo. */
#define RATE            44100u
#define CHANNELS        2u
#define BYTES_PER_FRAME (2u * CHANNELS)
#define FMT_LPCM        0x6c70636du   /* 'lpcm' */
#define FMT_FLAGS       12u           /* kAudioFormatFlagIsSignedInteger | IsPacked */
#define RATE_32_32      ((uint64_t)RATE << 32)   /* how IOAudio2 dictionaries hold a rate */

/* The ring: 8192 frames (186 ms); one zero timestamp per wrap. */
#define RING_FRAMES     8192u
#define RING_BYTES      (RING_FRAMES * BYTES_PER_FRAME)
#define IO_FRAMES       512u          /* "io buffer frame size" */
#define STREAM_ID       1u            /* output */
#define IN_STREAM_ID    2u            /* input: silence. VirtualAudio refuses a "Codec" device
                                       * with no input stream (run A4: "The HAL returned input
                                       * stream size of 0") */
#define TERMINAL_SPEAKER 0x0301u      /* USB audio terminal types, as IOAudioFamily uses */
#define TERMINAL_MIC     0x0201u
#define TRANSPORT_BUILTIN 0x626c746eu /* 'bltn' */

struct msmaudio {
    vfn *vptr;
    uint8_t base[SIZEOF_IOAUDIO2DEVICE - sizeof(vfn *)];
    void *ring;                 /* IOBufferMemoryDescriptor, mapped by the HAL */
    void *inring;               /* the input's, all zeros */
    volatile uint32_t gen;      /* bumped by start/stop IO: ends the clock thread of the run before */
    uint64_t t0;                /* host time of sample 0 */
    uint64_t period;            /* one ring, in host time units */
    uint32_t nlogged;
    uint32_t ncalls;            /* every note()d call, logged or not */
    uint32_t nstarts;           /* start IO calls */
    volatile uint32_t wraps;    /* ring wraps the clock has timed, all runs */
};

/* The status block's first 16 bytes, as AppleARMDMAAudioDevice writes them. */
struct zero_ts {
    uint64_t sample_time;
    uint64_t host_time;
};

#define LOG_CALLS 24u
static void note(struct msmaudio *d, const char *what, uint32_t a, uint32_t b)
{
    d->ncalls++;
    if (d->nlogged >= LOG_CALLS)
        return;
    d->nlogged++;
    IOLog("MSMAudio: %s %x %x\n", what, a, b);
}

static struct zero_ts *status_block(struct msmaudio *d)
{
    return VCALL(d, VT_A2_STATUS, struct zero_ts *(*)(void *))(d);
}

/*
 * The clock: while this run lasts, write (n * ring, t0 + n * period) at the
 * n-th wrap. The timestamps are computed, not measured: with no hardware
 * the kernel clock is the sample clock.
 */
static void clock_thread(void *arg, int wait_result)
{
    struct msmaudio *d = arg;
    uint32_t gen = d->gen;
    struct zero_ts *ts = status_block(d);
    uint64_t n = 0;
    while (ts && d->gen == gen) {
        uint64_t now = mach_absolute_time();
        while (now >= d->t0 + (n + 1) * d->period) {
            n++;
            d->wraps++;
            ts->sample_time = n * RING_FRAMES;
            ts->host_time = d->t0 + n * d->period;
        }
        IOSleep(20);
    }
    os_release(d);
    thread_terminate(current_thread());
}

/* ---- the IOAudio2Device interface ---- */

static IOReturn ma_start_io(struct msmaudio *d)
{
    d->nstarts++;
    IOReturn rc = ((IOReturn(*)(void *))VT_SLOTS(IOAudio2Device_vtable)[VT_A2_START_IO])(d);
    note(d, "start IO", rc, 0);
    struct zero_ts *ts = status_block(d);
    if (rc || !ts)
        return rc ? rc : kIOReturnNoMemory;
    d->gen++;
    d->t0 = mach_absolute_time();
    ts->sample_time = 0;
    ts->host_time = d->t0;
    void *th;
    os_retain(d);
    if (kernel_thread_start(clock_thread, d, &th) == 0) {
        thread_deallocate(th);
    } else {
        os_release(d);
        return kIOReturnNoResources;
    }
    return kIOReturnSuccess;
}

static IOReturn ma_stop_io(struct msmaudio *d)
{
    d->gen++;
    note(d, "stop IO", 0, 0);
    return ((IOReturn(*)(void *))VT_SLOTS(IOAudio2Device_vtable)[VT_A2_STOP_IO])(d);
}

/* Only 44.1 kHz exists; the request is logged (as raw words: whether the
 * HAL sends a double or 32.32 is not known yet) and accepted. */
static IOReturn ma_set_rate(struct msmaudio *d, const uint32_t *in, uint32_t size)
{
    if (size != 8)
        return kIOReturnBadArgument;
    note(d, "set rate", in[0], in[1]);
    return kIOReturnSuccess;
}

static IOReturn ma_set_format(struct msmaudio *d, uint32_t stream, const uint32_t *asbd, uint32_t size)
{
    if (size != 40)
        return kIOReturnBadArgument;
    note(d, "set format", stream, asbd[2]);
    return stream == STREAM_ID || stream == IN_STREAM_ID ? kIOReturnSuccess : kIOReturnNotFound;
}

static IOReturn ma_stream_memory(struct msmaudio *d, uint32_t stream, IOOptionBits *options, void **md)
{
    note(d, "map stream", stream, 0);
    void *ring = stream == STREAM_ID ? d->ring : stream == IN_STREAM_ID ? d->inring : 0;
    if (!ring)
        return kIOReturnNotFound;
    *options = 1;   /* as AppleARMDMAAudioDevice: kIOMapAnywhere, default cache */
    os_retain(ring);
    *md = ring;
    return kIOReturnSuccess;
}

/* ---- properties ---- */

static void set_num(void *d, const char *key, uint32_t v) { IORegistryEntry_setPropertyNum(d, key, v, 32); }

static void put(void *array_or_dict, void *obj)
{
    if (obj) {
        OSArray_setObject(array_or_dict, obj);
        os_release(obj);
    }
}

static int publish(struct msmaudio *d)
{
    IORegistryEntry_setPropertyStr(d, "device name", "MSM8916 Audio");
    IORegistryEntry_setPropertyStr(d, "device manufacturer", "surnia");
    /* N94's codec device is "Codec" (AppleEmbeddedAudio); CoreAudio and
     * VirtualAudio both know the name. */
    IORegistryEntry_setPropertyStr(d, "device UID", "Codec");
    set_num(d, "transport type", TRANSPORT_BUILTIN);
    set_num(d, "clock domain", 0);
    set_num(d, "io buffer frame size", IO_FRAMES);
    set_num(d, "output safety offset", IO_FRAMES / 2);
    set_num(d, "input safety offset", IO_FRAMES / 2);
    set_num(d, "output latency", 0);
    set_num(d, "input latency", 0);
    IORegistryEntry_setPropertyBool(d, "wants output trap", 0);
    IORegistryEntry_setPropertyBool(d, "wants input trap", 0);

    void *fmt = IOAudio2_formatDict(RATE_32_32, FMT_LPCM, FMT_FLAGS, BYTES_PER_FRAME, 1, BYTES_PER_FRAME, CHANNELS, 16);
    void *avail = OSArray_withCapacity(1);
    void *outs = OSArray_withCapacity(1);
    void *ins = OSArray_withCapacity(1);
    void *ctls = OSArray_withCapacity(1);
    int ok = fmt && avail && outs && ins && ctls;
    if (ok) {
        OSArray_setObject(avail, fmt);
        put(outs, IOAudio2_streamDict(STREAM_ID, 1, TERMINAL_SPEAKER, fmt, avail));
        put(ins, IOAudio2_streamDict(IN_STREAM_ID, 1, TERMINAL_MIC, fmt, avail));
        IORegistryEntry_setPropertyObj(d, "output streams", outs);
        IORegistryEntry_setPropertyObj(d, "input streams", ins);
        IORegistryEntry_setPropertyObj(d, "controls", ctls);
    }
    void *objs[] = { fmt, avail, outs, ins, ctls };
    for (unsigned i = 0; i < sizeof(objs) / sizeof(objs[0]); i++)
        if (objs[i])
            os_release(objs[i]);
    return ok;
}

/* ---- IOService ---- */

/*
 * The kernel log wraps before surniamon saves it (the first run lost the
 * "registered" line), so the device's state is repeated late: how many
 * calls the HAL made, how often it started IO, how many rings were timed.
 */
static void status_thread(void *arg, int wait_result)
{
    struct msmaudio *d = arg;
    static const unsigned at[] = { 30, 90, 180 };
    unsigned t = 0;
    for (unsigned i = 0; i < sizeof(at) / sizeof(at[0]); i++) {
        IOSleep((at[i] - t) * 1000);
        t = at[i];
        IOLog("MSMAudio: %us: %u calls, %u IO starts, %u ring wraps, running %u\n", t, d->ncalls, d->nstarts,
              d->wraps, d->base[0x54 - sizeof(vfn *)] & 1);
    }
    os_release(d);
    thread_terminate(current_thread());
}

static int ma_start(struct msmaudio *d, void *provider)
{
    d->ring = IOBufferMemoryDescriptor_withOptions(kIOMemoryKernelUserShared | kIODirectionInOut, RING_BYTES, 4096);
    d->inring = IOBufferMemoryDescriptor_withOptions(kIOMemoryKernelUserShared | kIODirectionInOut, RING_BYTES, 4096);
    if (!d->ring || !d->inring || !publish(d)) {
        IOLog("MSMAudio: no memory\n");
        return 0;
    }
    bzero(IOBufferMemoryDescriptor_getBytesNoCopy(d->ring), RING_BYTES);
    bzero(IOBufferMemoryDescriptor_getBytesNoCopy(d->inring), RING_BYTES);
    uint64_t ns = (uint64_t)RING_FRAMES * 1000000000u / RATE;
    nanoseconds_to_absolutetime(ns, &d->period);
    /* IOAudio2Device::start: the status block, then registerService. */
    int ok = ((int (*)(void *, void *))VT_SLOTS(IOAudio2Device_vtable)[VT_START])(d, provider);
    IOLog("MSMAudio: %s (silent; out + in; %u Hz, %u ch, ring %u frames = %u ticks)\n",
          ok ? "registered" : "IOAudio2Device::start failed", RATE, CHANNELS, RING_FRAMES, (uint32_t)d->period);
    void *th;
    os_retain(d);
    if (kernel_thread_start(status_thread, d, &th) == 0)
        thread_deallocate(th);
    else
        os_release(d);
    return ok;
}

/* ---- class plumbing (as kext/msmfb/aesdev.c) ---- */

static struct { vfn *vptr; uint32_t fields[5]; } ma_meta;
static vfn ma_meta_vt[VT_META_SLOTS];
static vfn ma_vt[VT_A2_SLOTS];

static const void *ma_getMetaClass(const void *self) { return &ma_meta; }

static void base_d1(struct msmaudio *d) { ((void *(*)(void *))VT_SLOTS(IOAudio2Device_vtable)[VT_D1])(d); }

static struct msmaudio *ma_d1(struct msmaudio *d)
{
    base_d1(d);
    return d;
}

static void ma_d0(struct msmaudio *d)
{
    base_d1(d);
    OSObject_delete(d, sizeof(*d));
}

static void ma_free(struct msmaudio *d)
{
    d->gen++;
    if (d->ring)
        os_release(d->ring);
    if (d->inring)
        os_release(d->inring);
    ((void (*)(void *))VT_SLOTS(IOAudio2Device_vtable)[VT_FREE])(d);
}

static void *ma_alloc(const void *meta)
{
    struct msmaudio *d = OSObject_new(sizeof(*d));
    if (!d)
        return 0;
    bzero(d, sizeof(*d));
    IOAudio2Device_ctor(d, &ma_meta);
    d->vptr = ma_vt;
    OSMetaClass_instanceConstructed(&ma_meta);
    return d;
}

void audio_meta_init(void)
{
    vfn *base = VT_SLOTS(IOAudio2Device_vtable);
    for (int i = 0; i < VT_A2_SLOTS; i++)
        ma_vt[i] = base[i];
    ma_vt[VT_D1] = (vfn)ma_d1;
    ma_vt[VT_D0] = (vfn)ma_d0;
    ma_vt[VT_GETMETACLASS] = (vfn)ma_getMetaClass;
    ma_vt[VT_FREE] = (vfn)ma_free;
    ma_vt[VT_START] = (vfn)ma_start;
    ma_vt[VT_A2_START_IO] = (vfn)ma_start_io;
    ma_vt[VT_A2_STOP_IO] = (vfn)ma_stop_io;
    ma_vt[VT_A2_SET_RATE] = (vfn)ma_set_rate;
    ma_vt[VT_A2_SET_FORMAT] = (vfn)ma_set_format;
    ma_vt[VT_A2_STREAM_MEMORY] = (vfn)ma_stream_memory;

    vfn *mvt = VT_SLOTS(OSMetaClass_vtable);
    for (int i = 0; i < VT_META_SLOTS; i++)
        ma_meta_vt[i] = mvt[i];
    ma_meta_vt[VT_META_ALLOC] = (vfn)ma_alloc;
    OSMetaClass_ctor(&ma_meta, "MSMAudio", IOAudio2Device_gMetaClass, sizeof(struct msmaudio));
    ma_meta.vptr = ma_meta_vt;
}

void audio_meta_fini(void)
{
    OSMetaClass_dtor(&ma_meta);
}

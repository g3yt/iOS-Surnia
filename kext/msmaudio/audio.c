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
    VT_A2_NOTIFY = 213,       /* send the HAL one IOAudio2Notification: (type, object ID, w2, w3..w7) */
    VT_A2_START_IO = 207,     /* user-client method 0 */
    VT_A2_STOP_IO = 208,      /* method 1 */
    VT_A2_STATUS = 210,       /* the shared status block's bytes (40, at +0x58) */
    VT_A2_CONTROL = 216,      /* method 2: (control ID, value, uint32_t *out); the base returns
                               * kIOReturnUnsupported: the HAL sets controls here (run A9) */
    VT_A2_SET_RATE = 220,     /* method 4: (const void *in, size 8) */
    VT_A2_SET_FORMAT = 221,   /* method 5: (stream ID, const ASBD *, size 40) */
    VT_A2_SET_CONTROL = 222,  /* method 6: (control ID, value); the base returns 0, does nothing */
    VT_A2_STREAM_MEMORY = 224,/* clientMemoryForType 0x1xxxxxxx: (stream ID, IOOptionBits *, md **) */
    VT_A2_SLOTS = 227,
};
#define SIZEOF_IOAUDIO2DEVICE 0x6cu
#define FCC(a, b, c, e) (((uint32_t)(a) << 24) | ((uint32_t)(b) << 16) | ((uint32_t)(c) << 8) | (uint32_t)(e))

/* The one format: 48 kHz, 16-bit signed, packed, stereo. 48 kHz because
 * the hardware's clocks make it from the crystal alone (hw.c). */
#define RATE            48000u
#define CHANNELS        2u
#define BYTES_PER_FRAME (2u * CHANNELS)
#define FMT_LPCM        0x6c70636du   /* 'lpcm' */
#define FMT_FLAGS       12u           /* kAudioFormatFlagIsSignedInteger | IsPacked */
#define RATE_32_32      ((uint64_t)RATE << 32)   /* how IOAudio2 dictionaries hold a rate */

/* The ring: 16384 frames (341 ms); one zero timestamp per wrap. The output
 * ring is what the LPAIF DMA plays (hw.c): physically contiguous and
 * write-combined, for the DMA engine and the HAL's writes to agree without
 * cache maintenance. The kernel clock and the I2S clock come from the same
 * crystal, so the computed timestamps stay locked to the DMA. */
/* 341 ms: room for a large safety offset and for eraser rounds that come late. */
#define RING_FRAMES     16384u
#define RING_BYTES      (RING_FRAMES * BYTES_PER_FRAME)
#define IO_FRAMES       1024u         /* the DMA's period; iOS never sees it */
/* "output safety offset", 128 ms: how late the HAL's thread may run without a gap.
 * With 2048 (43 ms) sound arrived behind the DMA in 188 pieces of one run
 * (2026-12-23), its least lead 219 frames; the clock thread here ran up to 59 ms late. */
#define SAFETY_FRAMES   6144u
#define STREAM_ID       1u            /* output */
#define IN_STREAM_ID    2u            /* input: silence. VirtualAudio refuses a "Codec" device
                                       * with no input stream (run A4: "The HAL returned input
                                       * stream size of 0") */
void (*volatile mic_hook)(int on);
#define TERMINAL_SPEAKER 0x0301u      /* USB audio terminal types, as IOAudioFamily uses */
#define TERMINAL_MIC     0x0201u
#define TRANSPORT_BUILTIN 0x626c746eu /* 'bltn' */

struct msmaudio {
    vfn *vptr;
    uint8_t base[SIZEOF_IOAUDIO2DEVICE - sizeof(vfn *)];
    void *ring;                 /* IOBufferMemoryDescriptor, mapped by the HAL */
    void *inring;               /* the input's: the microphone's ring, or zeros */
    void *controls;             /* the "controls" OSArray (retained) */
    volatile uint32_t gen;      /* bumped by start/stop IO: ends the clock thread of the run before */
    uint64_t t0;                /* host time of sample 0 */
    uint64_t period;            /* one ring, in host time units */
    uint32_t nlogged;
    uint32_t ncalls;            /* every note()d call, logged or not */
    uint32_t nstarts;           /* start IO calls */
    volatile uint32_t wraps;    /* ring wraps the clock has timed, all runs */
    const char *uid;            /* "Codec", or "Voice" for the msm-voice personality */
    uint32_t ring_phys;         /* the output ring's physical address (0: not contiguous) */
    uint32_t ring_len;          /* the length of its first physical segment */
    int16_t *ring_va;           /* the kernel's (cached) view of it */
    int16_t *ring_wc;           /* an uncached (write-combined) kernel view, as the HAL's: what the scans,
                                 * the marker and the eraser use (run H1g: through the cached view the
                                 * scans never saw the HAL's writes) */
    void *ring_map;
    uint32_t gain_sets;         /* volume/mute sets logged */
    uint32_t max_lead;          /* the farthest ahead of the DMA the HAL's data has reached, frames */
    uint32_t min_lead;          /* the least the HAL's data reached ahead of the DMA in a scan with sound */
    int dumped;
    uint32_t peak;              /* the loudest output sample the HAL has written, all runs */
    uint32_t loud_scans;        /* ring scans that found any sound */
    uint32_t written;           /* the most ring samples the HAL had overwritten (marker gone) in a scan */
    int hw;                     /* this device drives the speaker (the Codec, once hw_init succeeded) */
    uint32_t erased;            /* ring byte offset the eraser has reached */
    /* What the speaker really played (count_gaps), this run of IO. */
    uint32_t quiet;             /* frames of exact silence since the last sound */
    uint32_t heard;             /* 1 once there was sound */
    uint32_t gaps[3];           /* silences inside sound: under 5, 25 and 100 ms */
    uint32_t gap_max;           /* the longest of them, frames */
    uint32_t late;              /* 64-byte pieces that arrived just behind the DMA: written too late */
    uint32_t tick_max;          /* the longest time between two eraser rounds, us */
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
    IOLog("MSMAudio %s: %s %x %x\n", d->uid, what, a, b);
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
/* What the ring is filled with at start IO and what the eraser writes:
 * true silence. It was 1 (one LSB, to tell the HAL's zeros from no writes)
 * in runs H1f-H1j, and every run with it and the speaker unmuted (H1f, H1i,
 * H1j) froze the phone with a loud tone that ignored the digital gain;
 * with 0 (H1d, H1e) or muted (H1g, H1h) none did. A constant offset into
 * the PM8916 speaker path is the suspect. "written" now counts non-zero
 * samples. */
#define RING_MARKER 0

#ifndef SNDREC      /* the recorder tells more, and the kext's room is short */
/* Does the HAL put sound in the output ring? The kernel only reads it
 * (never writes while IO runs), so invalidating its cached view first is
 * safe and shows what is in RAM, which is what the DMA plays. */
static void scan_ring(struct msmaudio *d)
{
    volatile int16_t *ring = d->ring_wc;
    if (!ring)
        return;
    int32_t pos = d->hw ? hw_position() : -1;
    uint32_t peak = 0, written = 0, lead = 0;
    /* every 4th frame's left sample: the view is uncached, each read costs 0.1 us and more */
    for (uint32_t i = 0; i < RING_FRAMES * CHANNELS; i += 4 * CHANNELS) {
        int32_t v = ring[i];
        if (v == RING_MARKER)
            continue;
        written++;
        uint32_t a = (uint32_t)(v < 0 ? -v : v);
        if (a > peak)
            peak = a;
        if (pos >= 0) {
            /* frames ahead of the DMA's read offset (the scan runs right
             * after the eraser, so what is behind has been cleared) */
            uint32_t ahead = ((i * 2u) + RING_BYTES - (uint32_t)pos) % RING_BYTES / BYTES_PER_FRAME;
            if (ahead < RING_FRAMES - 1024u && ahead > lead)
                lead = ahead;
        }
    }
    if (written > d->written)
        d->written = written;
    if (lead > d->max_lead)
        d->max_lead = lead;
    if (written && lead < d->min_lead)
        d->min_lead = lead;
    if (peak)
        d->loud_scans++;
    if (peak > d->peak)
        d->peak = peak;
    /* once: 24 left samples just ahead of the DMA, to see the waveform */
    if (peak > 2000 && !d->dumped && pos >= 0) {
        d->dumped = 1;
        int32_t v[24];
        uint32_t f0 = (uint32_t)pos / BYTES_PER_FRAME;
        for (int k = 0; k < 24; k++)
            v[k] = ring[((f0 + 64 + (uint32_t)k) % RING_FRAMES) * CHANNELS];
        IOLog("MSMAudio ring: %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d\n",
              v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9], v[10], v[11], v[12], v[13], v[14],
              v[15], v[16], v[17], v[18], v[19], v[20], v[21], v[22], v[23]);
    }
}

/* Each 64-byte piece (16 frames) the DMA has just played, in order: a silence
 * of under 100 ms with sound on both sides is a gap you can hear. Tells a
 * missed deadline from a sound's end, which "lead" cannot. */
static void count_gaps(struct msmaudio *d, uint32_t from, uint32_t end)
{
    volatile uint32_t *w = (volatile uint32_t *)(void *)d->ring_wc;
    for (uint32_t i = from & ~63u; i < end; i += 64) {
        uint32_t any = 0;
        for (uint32_t k = 0; k < 16; k++)
            any |= w[i / 4 + k];
        if (!any) {
            d->quiet += 16;
            continue;
        }
        if (d->heard && d->quiet && d->quiet < RATE / 10) {
            d->gaps[d->quiet < RATE / 200 ? 0 : d->quiet < RATE / 40 ? 1 : 2]++;
            if (d->quiet > d->gap_max)
                d->gap_max = d->quiet;
        }
        d->heard = 1;
        d->quiet = 0;
    }
}

/* Sound in the 512 frames before the point erased last time was written after
 * the DMA had passed: the HAL ran late (rather than skipping its turn). */
static void count_late(struct msmaudio *d)
{
    volatile uint32_t *w = (volatile uint32_t *)(void *)d->ring_wc;
    for (uint32_t n = 64; n <= 512u * BYTES_PER_FRAME; n += 64) {
        uint32_t at = (d->erased + RING_BYTES - n) % RING_BYTES / 4, any = 0;
        for (uint32_t k = 0; k < 16; k++)
            any |= w[at + k];
        d->late += any != 0;
    }
}

#else
#define scan_ring(d) ((void)0)
#define count_gaps(d, from, end) ((void)0)
#define count_late(d) ((void)0)
#endif

/* The eraser: overwrite (with the inaudible marker) what the DMA has just
 * played. The ring DMA loops forever on its own, so without this, a HAL
 * that stops writing without stopping IO leaves its last ring playing
 * until power-off (run H1f: a loud tone that never ended). Now a stalled
 * HAL is silent after its last block. 128 bytes are kept behind the DMA's
 * read address for its FIFO. */
static void erase_behind(struct msmaudio *d)
{
    int32_t pos = hw_position();
    volatile int16_t *ring = d->ring_wc;
    if (!ring || pos < 0 || (uint32_t)pos >= RING_BYTES)
        return;
    uint32_t to = (((uint32_t)pos & ~63u) + RING_BYTES - 128u) % RING_BYTES;
    uint32_t from = d->erased;
    if (from != to)
        count_late(d);
    while (from != to) {
        uint32_t end = to > from ? to : RING_BYTES;
        count_gaps(d, from, end);
        for (uint32_t i = from / 2; i < end / 2; i++)
            ring[i] = RING_MARKER;
        from = end % RING_BYTES;
    }
    d->erased = to;
}

/*
 * The clock. With the speaker playing, the timestamps come from the DMA:
 * every 20 ms the thread reads the DMA's read offset, adds what it moved
 * (whole rings it missed are taken from the time that passed), and at each
 * ring boundary writes (n * ring, the host time of that boundary,
 * interpolated between two reads). So the HAL's timeline follows what the
 * hardware really plays (run H1n: computed timestamps, still choppy). With
 * no hardware, the timestamps are computed from the kernel clock.
 */
#ifdef SNDREC
static void rec_round(struct msmaudio *d, uint32_t gen);
static void rec_sums(struct msmaudio *d);
#endif
static void clock_thread(void *arg, int wait_result)
{
    struct msmaudio *d = arg;
    uint32_t gen = d->gen;
    struct zero_ts *ts = status_block(d);
    uint64_t n = 0;
    uint32_t tick = 0, slept_us = 0;
    uint32_t lines = 0, dry = 0;
    int dma = d->hw && d->ring_wc;
    int32_t last_pos = dma ? hw_position() : 0;
    uint64_t last_t = mach_absolute_time(), t_start = last_t;
    uint64_t total = (uint64_t)(last_pos > 0 ? last_pos : 0);   /* bytes the DMA has read this run */
    uint64_t line_bytes = total, line_t = last_t, tick_t = last_t;
    while (ts && d->gen == gen) {
        ++tick;
        dry += d->hw && hw_dry();
#ifdef SNDREC
        rec_round(d, gen);
#endif
        if (d->hw)
            erase_behind(d);
#ifdef SNDREC
        rec_sums(d);
#endif
        if (tick % 5 == 0)      /* every 100 ms, after the eraser */
            scan_ring(d);
        uint64_t now = mach_absolute_time(), ns_tick;
        absolutetime_to_nanoseconds(now - tick_t, &ns_tick);
        tick_t = now;
        if (ns_tick / 1000u > d->tick_max)
            d->tick_max = (uint32_t)(ns_tick / 1000u);
        if (tick > 1 && ns_tick > 30000000u)
            watch_late("sound clock", (uint32_t)(ns_tick / 1000u), slept_us);
        if (dma) {
            int32_t pos = hw_position();
            if (pos >= 0 && (uint32_t)pos < RING_BYTES) {
                uint32_t delta = ((uint32_t)pos + RING_BYTES - (uint32_t)last_pos) % RING_BYTES;
                uint64_t expect = (now - last_t) * RING_BYTES / d->period;   /* nominal bytes */
                while (expect > (uint64_t)delta + RING_BYTES / 2)
                    delta += RING_BYTES;
                uint64_t next = (total / RING_BYTES + 1) * RING_BYTES;
                while (delta && next <= total + delta) {
                    n = next / RING_BYTES;
                    d->wraps++;
                    ts->sample_time = n * RING_FRAMES;
                    ts->host_time = last_t + (now - last_t) * (next - total) / delta;
                    next += RING_BYTES;
                }
                total += delta;
                last_pos = pos;
                last_t = now;
            }
        } else {
            while (now >= d->t0 + (n + 1) * d->period) {
                n++;
                d->wraps++;
                ts->sample_time = n * RING_FRAMES;
                ts->host_time = d->t0 + n * d->period;
            }
        }
        /* Every 2 s of IO: progress, and the DMA's rate measured against the
         * kernel clock since the last line and since the start (Hz). From this
         * real-time thread these reach the kernel log even if user space stalls. */
        if (tick % 100 == 0 && lines < 40) {
            lines++;
            uint64_t ns_line, ns_all;
            absolutetime_to_nanoseconds(now - line_t, &ns_line);
            absolutetime_to_nanoseconds(now - t_start, &ns_all);
            uint32_t hz_line = ns_line ? (uint32_t)((total - line_bytes) / BYTES_PER_FRAME * 1000000000ull / ns_line) : 0;
            uint32_t hz_all = ns_all ? (uint32_t)(total / BYTES_PER_FRAME * 1000000000ull / ns_all) : 0;
            char b[240];
            snprintf(b, sizeof b, "MSMAudio io %ums: %u calls, DMA at %d, %u Hz (%u overall), lead %u..%u frames, peak %u, DMA dry %u\n",
                  (uint32_t)(ns_all / 1000000u), d->ncalls, dma ? last_pos : -1, hz_line, hz_all, d->min_lead == ~0u ? 0 : d->min_lead,
                  d->max_lead, d->peak, dry);
            gpu_ramlog(b);      /* IOLog draws on the console: 20 ms, which looked like late threads */
#ifndef SNDREC
            snprintf(b, sizeof b, "MSMAudio gaps: %u under 5 ms, %u under 25 ms, %u under 100 ms, longest %u frames; late pieces %u; "
                  "longest round %u us\n", d->gaps[0], d->gaps[1], d->gaps[2], d->gap_max, d->late, d->tick_max);
            gpu_ramlog(b);
#endif
            line_bytes = total;
            line_t = now;
        }
        uint64_t s0 = mach_absolute_time(), ns_slept;
        IOSleep(20);
        absolutetime_to_nanoseconds(mach_absolute_time() - s0, &ns_slept);
        slept_us = (uint32_t)(ns_slept / 1000u);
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
    if (d->ring_wc) {
        for (uint32_t i = 0; i < RING_FRAMES * CHANNELS; i++)
            ((volatile int16_t *)d->ring_wc)[i] = RING_MARKER;
    }
    d->erased = 0;
    d->min_lead = ~0u;
    d->max_lead = 0;
    d->dumped = 0;
    d->quiet = d->heard = d->gap_max = d->late = d->tick_max = 0;
    d->gaps[0] = d->gaps[1] = d->gaps[2] = 0;
    if (d->hw && d->ring_wc)    /* never without the eraser's view */
        hw_play(d->ring_phys, RING_BYTES, IO_FRAMES * BYTES_PER_FRAME);
    if (d->hw && mic_hook)
        mic_hook(1);
    d->t0 = mach_absolute_time();
    ts->sample_time = 0;
    ts->host_time = d->t0;
    void *th;
    os_retain(d);
    if (kernel_thread_start(clock_thread, d, &th) == 0) {
        /* Real time, so the eraser runs even when a real-time HAL thread
         * hogs the one CPU (the suspected cause of the H1f/H1i freezes):
         * every 20 ms, 2 ms of work, done within 10 ms. */
        uint64_t per, comp, cons;
        nanoseconds_to_absolutetime(20000000ull, &per);
        nanoseconds_to_absolutetime(2000000ull, &comp);
        nanoseconds_to_absolutetime(10000000ull, &cons);
        uint32_t tc[4] = { (uint32_t)per, (uint32_t)comp, (uint32_t)cons, 1 };
        int prc = thread_policy_set(th, 2, tc, 4);
        if (prc)
            IOLog("MSMAudio %s: real-time policy failed (%d)\n", d->uid, prc);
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
    if (d->hw) {
        if (mic_hook)
            mic_hook(0);
        hw_stop();
    }
    note(d, "stop IO", d->peak, d->loud_scans);
    return ((IOReturn(*)(void *))VT_SLOTS(IOAudio2Device_vtable)[VT_A2_STOP_IO])(d);
}

/* Only 44.1 kHz exists; the request is logged (as raw words: whether the
 * HAL sends a double or 32.32 is not known yet) and accepted. */
/* Tell the HAL a device property changed. CoreAudio's HAL_IOA2Physical-
 * Device reads each 32-byte entry as (object ID, type, ...); object 0 is
 * the device, and type 'prop' carries (selector, scope, element) and fires
 * that property's listeners (_HandleDeviceNotification, 10B329). Slot 213
 * puts its r2 in word 0, r1 in word 1, r3 in word 2, the stack in 3-7. */
static void notify_property(struct msmaudio *d, uint32_t selector, uint32_t scope, uint32_t element)
{
    ((void (*)(void *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t))
         VT_SLOTS(IOAudio2Device_vtable)[VT_A2_NOTIFY])(d, FCC('p','r','o','p'), 0, selector, scope, element, 0, 0, 0);
}

/* Only 48 kHz exists (the request is a 32.32 rate: 0, 0xbb80). The HAL
 * waits up to 2 s for the nominal rate's listeners after setting it (run
 * H1k: "SynchronizePropertyData(): timed out ... [nsrt/glob]", then "sample
 * rate is 0" and every sound failed to start), so the change is notified. */
static IOReturn ma_set_rate(struct msmaudio *d, const uint32_t *in, uint32_t size)
{
    if (size != 8)
        return kIOReturnBadArgument;
    note(d, "set rate", in[0], in[1]);
    if (in[1] != RATE)
        return kIOReturnUnsupported;
    notify_property(d, FCC('n','s','r','t'), FCC('g','l','o','b'), 0);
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
    *options = 1 | kIOMapWriteCombineCache;   /* kIOMapAnywhere; uncached, as the DMA reads it */
    os_retain(ring);
    *md = ring;
    return kIOReturnSuccess;
}

/* Control IDs (array position + 1) of the Codec's controls that drive the
 * speaker level, as built in publish(). */
#define ID_MASTER   1u
#define ID_SPEAKER  3u
#define ID_MUTE0    5u
#define ID_MUTE4    9u
#define VOL_STEPS 60u     /* -60 dB .. 0 dB in 1 dB steps */
#define GAIN_CAP_DB (-18) /* the loudest the speaker gets: run H1f's full-scale tone was far too loud, H1i's still unpleasant */

static uint32_t control_value(struct msmaudio *d, uint32_t id, uint32_t dflt)
{
    void *c = d->controls && id <= OSArray_getCount(d->controls) ? OSArray_getObject(d->controls, id - 1) : 0;
    void *v = c ? OSDictionary_getObject(c, "value") : 0;
    return v ? OSNumber_unsigned32BitValue(v) : dflt;
}

/* The HAL treats volume and mute as hardware controls (it writes full
 * scale), so they set the codec's digital gain: master + speaker, under
 * the cap; muted if master or speaker mute is on. */
static uint32_t vol_steps(struct msmaudio *d, uint32_t id)
{
    uint32_t v = control_value(d, id, VOL_STEPS);
    return v > VOL_STEPS ? VOL_STEPS : v;
}

/* Mute follows the speaker element only: run H1g played muted, and
 * element 0's mute (the HAL's own, set with ringer-style policy) is logged
 * but not applied while that is worked out. Each volume is clamped to its
 * range and the sum to the cap, whatever the HAL sends (run H1g's status
 * showed 0 dB: a value out of range had lifted the cap). */
static void apply_gain(struct msmaudio *d)
{
    if (!d->hw)
        return;
    /* Speaker volume only: the HAL set master to 1 (of 60) in run H1h,
     * which would be inaudible; master is logged until it is known which
     * control follows the volume buttons. */
    int db = GAIN_CAP_DB + (int)vol_steps(d, ID_SPEAKER) - (int)VOL_STEPS;
    if (db > GAIN_CAP_DB)
        db = GAIN_CAP_DB;
    hw_gain(db, control_value(d, ID_MUTE4, 0) != 0);
}

static void log_gain(struct msmaudio *d)
{
    IOLog("MSMAudio %s: volume master %u speaker %u, mute master %u speaker %u\n", d->uid,
          control_value(d, ID_MASTER, ~0u), control_value(d, ID_SPEAKER, ~0u), control_value(d, ID_MUTE0, ~0u),
          control_value(d, ID_MUTE4, ~0u));
}

/* The HAL sets a control: keep the value in its dictionary, and drive the
 * speaker level from it. */
static IOReturn ma_set_control(struct msmaudio *d, uint32_t id, uint32_t value)
{
    note(d, "set control", id, value);
    unsigned n = d->controls ? OSArray_getCount(d->controls) : 0;
    for (unsigned i = 0; i < n; i++) {
        void *c = OSArray_getObject(d->controls, i);
        void *cid = c ? OSDictionary_getObject(c, "control ID") : 0;
        if (cid && OSNumber_unsigned32BitValue(cid) == id) {
            void *v = OSDictionary_getObject(c, "value");
            if (v)
                OSNumber_setValue(v, value);
            if (d->hw && (id == ID_MASTER || id == ID_SPEAKER || id == ID_MUTE0 || id == ID_MUTE4)) {
                apply_gain(d);
                if (d->gain_sets++ < 60)
                    log_gain(d);
            }
            return kIOReturnSuccess;
        }
    }
    return kIOReturnNotFound;
}

/* Method 2, as the HAL uses it: set a control, and give back its value. */
static IOReturn ma_control(struct msmaudio *d, uint32_t id, uint32_t value, uint32_t *out)
{
    IOReturn rc = ma_set_control(d, id, value);
    if (rc == kIOReturnSuccess && out)
        *out = value;
    return rc;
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

/*
 * Controls, as IOAudio2 dictionaries (IOAudio2Family's builders at
 * 0x80733ddc and on; CoreAudio's HAL_IOA2 reads them): VirtualAudio's
 * Device_Codec_Aspen::CreatePorts makes a port per output volume control
 * it finds, by element: 4 = Built-In Speaker, 3 = Built-In Receiver (2 is
 * read after the headphone jack). Without ports there is no route and
 * VirtualAudio's initial route throws 'nort' (run A7). The microphone port
 * needs the input data source 'imic'. dB values are 32.32 fixed point.
 */
#define DB(x) ((uint64_t)(int64_t)(x) << 32)
/* A control's ID is its position in the array plus 1 (run A11 set IDs 10
 * and 11, which existed only by position), so both readings agree. */

static void dnum(void *dict, const char *key, uint64_t v, unsigned bits)
{
    void *n = OSNumber_withNumber(v, bits);
    if (n) {
        OSDictionary_setObject(dict, key, n);
        os_release(n);
    }
}

static void dstr(void *dict, const char *key, const char *v)
{
    void *s = OSString_withCString(v);
    if (s) {
        OSDictionary_setObject(dict, key, s);
        os_release(s);
    }
}

static void *control(uint32_t id, uint32_t base, uint32_t cls, uint32_t scope, uint32_t element, const char *name)
{
    void *c = OSDictionary_withCapacity(12);
    if (!c)
        return 0;
    dnum(c, "control ID", id, 32);
    dnum(c, "base class", base, 32);
    dnum(c, "class", cls, 32);
    dnum(c, "scope", scope, 32);
    dnum(c, "element", element, 32);
    dnum(c, "read only", 0, 32);
    dnum(c, "variant", 0, 32);
    dstr(c, "name", name);
    return c;
}

static void *volume_control(uint32_t id, uint32_t scope, uint32_t element, const char *name)
{
    void *c = control(id, FCC('l','e','v','l'), FCC('v','l','m','e'), scope, element, name);
    void *range = OSDictionary_withCapacity(4);
    void *map = OSArray_withCapacity(1);
    if (!c || !range || !map) {
        void *objs[] = { c, range, map };
        for (unsigned i = 0; i < 3; i++)
            if (objs[i])
                os_release(objs[i]);
        return 0;
    }
    dnum(range, "start int value", 0, 32);
    dnum(range, "start db value", DB(-(int)VOL_STEPS), 64);
    dnum(range, "integer steps", VOL_STEPS, 32);
    dnum(range, "db per step", DB(1), 64);
    OSArray_setObject(map, range);
    os_release(range);
    OSDictionary_setObject(c, "range map", map);
    os_release(map);
    dnum(c, "value", VOL_STEPS * 3 / 4, 32);
    dnum(c, "transfer function", 0, 32);
    return c;
}

/* Output mute, per element: activating the speaker route sets
 * [mute/outp/1] unconditionally (run A8: "Property [mute/outp/1] is not
 * supported", then 'who?'); the routing handlers mute the other elements
 * where the property exists. */
static void *mute_control(uint32_t id, uint32_t element)
{
    void *c = control(id, FCC('t','o','g','l'), FCC('m','u','t','e'), FCC('o','u','t','p'), element, "Mute");
    if (c)
        dnum(c, "value", 0, 32);
    return c;
}

/* Other toggles VirtualAudio sets on the codec: the pass-through switches
 * Device_Codec_Aspen registers in its constructor ('bb2w', 'w2bb', 'fm2r',
 * scope 'ptru'; run A10: "Property [bb2w/ptru/0] is not supported") and
 * 'dmut' on output element 0 (the generic routing handler). AppleEmbedded-
 * Audio makes these toggles too. All off. */
static const struct { uint32_t cls, scope; } switches[] = {
    { FCC('b','b','2','w'), FCC('p','t','r','u') },
    { FCC('w','2','b','b'), FCC('p','t','r','u') },
    { FCC('f','m','2','r'), FCC('p','t','r','u') },
    { FCC('d','m','u','t'), FCC('o','u','t','p') },
};

static void *switch_control(uint32_t id, uint32_t cls, uint32_t scope)
{
    void *c = control(id, FCC('t','o','g','l'), cls, scope, 0, "Switch");
    if (c)
        dnum(c, "value", 0, 32);
    return c;
}

struct source { uint32_t value; const char *name; };

/* A data source selector; its value is the first source. */
static void *source_control(uint32_t id, uint32_t scope, const struct source *src, unsigned n)
{
    void *c = control(id, FCC('s','l','c','t'), FCC('d','s','r','c'), scope, 0, "Data Source");
    void *items = OSArray_withCapacity(n);
    if (c && items) {
        for (unsigned i = 0; i < n; i++) {
            void *item = OSDictionary_withCapacity(2);
            if (!item)
                continue;
            dnum(item, "value", src[i].value, 32);
            dstr(item, "name", src[i].name);
            put(items, item);
        }
        OSDictionary_setObject(c, "selectors", items);
        dnum(c, "value", src[0].value, 32);
    }
    if (items)
        os_release(items);
    return c;
}

static const struct source mic_sources[] = { { FCC('i','m','i','c'), "Internal microphone" } };

/* The "Voice" device (N94: AppleEmbeddedAudio's i2s2 "audio-data,voice",
 * the path between the AP and the voice DSP). N94's RoutingHandler_Base_N94
 * needs it ("could not get voice device", run A12) and sets its global data
 * source [ssrc/glob/0] to 'ap2v'; these are that node's "data-sources". */
static const struct source voice_sources[] = {
    { FCC('a','p','2','v'), "Codec" },
    { FCC('b','t','h','s'), "Bluetooth" },
    { FCC('a','p','2','d'), "DSP" },
};
#define NSRC(a) (sizeof(a) / sizeof((a)[0]))

static int publish(struct msmaudio *d)
{
    int voice = IORegistryEntry_getProperty(d, "msm-voice") != 0;
    d->uid = voice ? "Voice" : "Codec";
    IORegistryEntry_setPropertyStr(d, "device name", voice ? "MSM8916 Voice" : "MSM8916 Audio");
    IORegistryEntry_setPropertyStr(d, "device manufacturer", "surnia");
    /* N94's devices are "Codec" and "Voice" (AppleEmbeddedAudio);
     * VirtualAudio picks its device classes by these UIDs. */
    IORegistryEntry_setPropertyStr(d, "device UID", d->uid);
    set_num(d, "transport type", TRANSPORT_BUILTIN);
    set_num(d, "clock domain", 0);
    /* The whole ring, not one write: HAL_IOA2PhysicalDevice::_WriteToStream puts sound
     * at (sample time % this). It said 1024 until 2026-12-23, so iOS wrote only the
     * ring's first 1/16 and the rest played as silence, in every run. */
    set_num(d, "io buffer frame size", RING_FRAMES);
    /* How far ahead of the hardware the HAL writes, frames (H1n: 2048) */
    set_num(d, "output safety offset", SAFETY_FRAMES);
    set_num(d, "input safety offset", SAFETY_FRAMES);
    set_num(d, "output latency", 0);
    set_num(d, "input latency", 0);
    IORegistryEntry_setPropertyBool(d, "wants output trap", 0);
    IORegistryEntry_setPropertyBool(d, "wants input trap", 0);

    void *fmt = IOAudio2_formatDict(RATE_32_32, FMT_LPCM, FMT_FLAGS, BYTES_PER_FRAME, 1, BYTES_PER_FRAME, CHANNELS, 16);
    /* Available formats as ranged descriptions (run A13: VirtualAudio found no
     * virtual format for the actual one; its lookup needs the actual rate
     * within the available format's min..max, which the plain format lacks). */
    void *ranged = IOAudio2_rangedFormatDict(RATE_32_32, RATE_32_32, FMT_LPCM, FMT_FLAGS, BYTES_PER_FRAME, 1,
                                             BYTES_PER_FRAME, CHANNELS, 16);
    void *avail = OSArray_withCapacity(1);
    void *outs = OSArray_withCapacity(1);
    void *ins = OSArray_withCapacity(1);
    void *ctls = OSArray_withCapacity(1);
    int ok = fmt && ranged && avail && outs && ins && ctls;
    if (ok) {
        OSArray_setObject(avail, ranged);
        put(outs, IOAudio2_streamDict(STREAM_ID, 1, TERMINAL_SPEAKER, fmt, avail));
        put(ins, IOAudio2_streamDict(IN_STREAM_ID, 1, TERMINAL_MIC, fmt, avail));
        /* The device's nominal rate: CoreAudio's HAL_IOA2PhysicalDevice reads
         * 'nsrt' from this key (GetFixed64RegistryProperty "sample rate",
         * 32.32). Without it the rate read 0 and every sound failed (H1k/H1l). */
        IORegistryEntry_setPropertyNum(d, "sample rate", RATE_32_32, 64);
        IORegistryEntry_setPropertyObj(d, "output streams", outs);
        IORegistryEntry_setPropertyObj(d, "input streams", ins);
#define NEXT_ID (OSArray_getCount(ctls) + 1)
        const uint32_t outp = FCC('o','u','t','p'), inpt = FCC('i','n','p','t');
        /* Master volumes (element 0): routing reads [vold/outp/0] (run A11). */
        put(ctls, volume_control(NEXT_ID, outp, 0, "Master"));
        put(ctls, volume_control(NEXT_ID, inpt, 0, "Input"));
        if (voice) {
            put(ctls, source_control(NEXT_ID, FCC('g','l','o','b'), voice_sources, NSRC(voice_sources)));
        } else {
            put(ctls, volume_control(NEXT_ID, outp, 4, "Speaker"));
            put(ctls, volume_control(NEXT_ID, outp, 3, "Receiver"));
            for (uint32_t e = 0; e <= 4; e++)
                put(ctls, mute_control(NEXT_ID, e));
            for (uint32_t i = 0; i < NSRC(switches); i++)
                put(ctls, switch_control(NEXT_ID, switches[i].cls, switches[i].scope));
        }
        put(ctls, source_control(NEXT_ID, inpt, mic_sources, NSRC(mic_sources)));
#undef NEXT_ID
        IORegistryEntry_setPropertyObj(d, "controls", ctls);
        os_retain(ctls);
        d->controls = ctls;
    }
    void *objs[] = { fmt, ranged, avail, outs, ins, ctls };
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
    static const unsigned at[] = { 30, 90, 180, 300, 420, 600 };
    unsigned t = 0;
    for (unsigned i = 0; i < sizeof(at) / sizeof(at[0]); i++) {
        IOSleep((at[i] - t) * 1000);
        t = at[i];
        IOLog("MSMAudio %s: %us: %u calls, %u IO starts, %u ring wraps, running %u, DMA at %d, peak %u in %u scans, "
              "%u of %u samples written\n", d->uid, t, d->ncalls, d->nstarts, d->wraps, d->base[0x54 - sizeof(vfn *)] & 1,
              d->hw ? hw_position() : -1, d->peak, d->loud_scans, d->written, RING_FRAMES * CHANNELS);
        if (!IORegistryEntry_getProperty(d, "msm-voice")) {
            hw_report(d->ring_phys, d->ring_len);
            log_gain(d);
            cpu_report();
            gpu_report();
            if (t == 30)
                gpu_reg_dump();     /* run C34: dumped at the GPU's start, the rows never reached the logs */
        }
    }
    os_release(d);
    thread_terminate(current_thread());
}

#include "sndrec.c"

#ifndef SNDREC
/* Does what is written through this view reach RAM at once, where the DMA reads? The
 * same bytes read back through a device mapping, which no cache answers. */
static void ring_check(const char *what, int16_t *va, uint32_t phys)
{
    volatile uint32_t *w = (volatile uint32_t *)(void *)va;
    const volatile uint32_t *ram = (const volatile uint32_t *)ml_io_map(phys, RING_BYTES);
    uint32_t stale = 0;
    if (!w || !ram)
        return;
    for (uint32_t i = 0; i < RING_BYTES / 4; i++)
        w[i] = ~i;
    __asm__ volatile("dsb sy" ::: "memory");
    for (uint32_t i = 0; i < RING_BYTES / 4; i++)
        stale += ram[i] != ~i;
    for (uint32_t i = 0; i < RING_BYTES / 4; i++)
        w[i] = 0;
    __asm__ volatile("dsb sy" ::: "memory");
    char b[120];
    snprintf(b, sizeof b, "SOUND: %s at %08x: %u of %u words not in RAM yet\n", what, phys, stale, RING_BYTES / 4);
    gpu_ramlog(b);
}

#endif

/* The speaker, brought up a few seconds after the device starts (the
 * display kext's SPMI driver must be running), with a test tone. */
static void hw_thread(void *arg, int wait_result)
{
    struct msmaudio *d = arg;
    IOSleep(3000);
    cpu_probe();
#ifdef LAT
    uint32_t old = 0;                   /* the ring as it was: iOS's RAM, "write-combined" */
    void *mem = IOMallocContiguous(RING_BYTES, 4096, &old);
    void *md = mem ? IOMemoryDescriptor_withPhysicalAddress(old, RING_BYTES, kIODirectionInOut) : 0;
    void *map = md ? IOMemoryDescriptor_map(md, 1u | kIOMapWriteCombineCache) : 0;
    if (map)
        ring_check("old ring", (int16_t *)IOMemoryMap_getVirtualAddress(map), old);
#endif
#ifndef SNDREC
    if (d->ring_wc)
        ring_check("ring", d->ring_wc, d->ring_phys);
#endif
    if (hw_init(d->ring_va, d->ring_phys, RING_FRAMES) == 0) {
        d->hw = 1;
#if LAT == 4
        snd_lab(d);
#endif
        apply_gain(d);
    }
    IOLog("MSMAudio %s: speaker %s, uncached ring view %08x\n", d->uid, d->hw ? "ready" : "not available (silent device)",
          (uint32_t)d->ring_wc);
    os_release(d);
    thread_terminate(current_thread());
}

static int ma_start(struct msmaudio *d, void *provider)
{
    /* The output ring: contiguous kernel memory, given to the HAL as a
     * physical-range descriptor (mapped write-combined). An
     * IOBufferMemoryDescriptor shared with user space is pageable even with
     * a physical mask (run H1b: segment 0+0x1000). */
    int own = mem_size <= IOS_HIGH_MAX && !IORegistryEntry_getProperty(d, "msm-voice");
    if (own) {
        /* Not iOS's RAM: there every mapping is cached, whatever is asked for, and
         * sound reached the DMA when the cache happened to let go of it, 64 bytes at a
         * time ("choppy", all runs to 2026-12-23). */
        d->ring_phys = SOUND_RING_PHYS;
        d->ring = IOMemoryDescriptor_withPhysicalAddress(d->ring_phys, RING_BYTES, kIODirectionInOut);
        d->ring_map = d->ring ? IOMemoryDescriptor_map(d->ring, 1u | kIOMapWriteCombineCache) : 0;
        d->ring_va = d->ring_map ? (int16_t *)IOMemoryMap_getVirtualAddress(d->ring_map) : 0;
    } else {
        d->ring_va = IOMallocContiguous(RING_BYTES, 4096, &d->ring_phys);
        if (d->ring_va)
            d->ring = IOMemoryDescriptor_withPhysicalAddress(d->ring_phys, RING_BYTES, kIODirectionInOut);
    }
    d->ring_len = d->ring ? RING_BYTES : 0;
    if (!d->ring) {   /* no DMA then: a plain buffer, as before */
        d->ring_phys = 0;
        d->ring = IOBufferMemoryDescriptor_withOptions(kIOMemoryKernelUserShared | kIODirectionInOut, RING_BYTES, 4096);
        d->ring_va = d->ring ? IOBufferMemoryDescriptor_getBytesNoCopy(d->ring) : 0;
    }
    d->inring = own ? IOMemoryDescriptor_withPhysicalAddress(MIC_RING_PHYS, RING_BYTES, kIODirectionInOut)
                    : IOBufferMemoryDescriptor_withOptions(kIOMemoryKernelUserShared | kIODirectionInOut, RING_BYTES, 4096);
    d->uid = "Codec";
    if (!d->ring || !d->ring_va || !d->inring || !publish(d)) {
        IOLog("MSMAudio: no memory\n");
        return 0;
    }
    bzero(d->ring_va, RING_BYTES);
    flush_dcache((uint32_t)d->ring_va, RING_BYTES, 0);
    if (own)
        d->ring_wc = d->ring_va;
    else if (d->ring_phys) {
        d->ring_map = IOMemoryDescriptor_map(d->ring, 1u /* kIOMapAnywhere */ | kIOMapWriteCombineCache);
        d->ring_wc = d->ring_map ? (int16_t *)IOMemoryMap_getVirtualAddress(d->ring_map) : 0;
    }
    if (!own)
        bzero(IOBufferMemoryDescriptor_getBytesNoCopy(d->inring), RING_BYTES);
    uint64_t ns = (uint64_t)RING_FRAMES * 1000000000u / RATE;
    nanoseconds_to_absolutetime(ns, &d->period);
    /* IOAudio2Device::start: the status block, then registerService. */
    int ok = ((int (*)(void *, void *))VT_SLOTS(IOAudio2Device_vtable)[VT_START])(d, provider);
    IOLog("MSMAudio %s: %s (silent; out + in, %u controls; %u Hz, %u ch, ring %u frames = %u ticks)\n", d->uid,
          ok ? "registered" : "IOAudio2Device::start failed", OSArray_getCount(d->controls), RATE, CHANNELS, RING_FRAMES, (uint32_t)d->period);
    void *th;
    os_retain(d);
    if (kernel_thread_start(status_thread, d, &th) == 0)
        thread_deallocate(th);
    else
        os_release(d);
    IOLog("MSMAudio %s: output ring at %08x\n", d->uid, d->ring_phys);
    if (ok && d->ring_phys && !IORegistryEntry_getProperty(d, "msm-voice")) {
        os_retain(d);
        if (kernel_thread_start(hw_thread, d, &th) == 0)
            thread_deallocate(th);
        else
            os_release(d);
    }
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
    if (d->ring_map)
        os_release(d->ring_map);
    if (d->ring_phys && d->ring_phys != SOUND_RING_PHYS && d->ring_va)
        IOFreeContiguous(d->ring_va, RING_BYTES);
    if (d->inring)
        os_release(d->inring);
    if (d->controls)
        os_release(d->controls);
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
    ma_vt[VT_A2_SET_CONTROL] = (vfn)ma_set_control;
    ma_vt[VT_A2_CONTROL] = (vfn)ma_control;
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

/*
 * What the speaker is really given (#included by audio.c).
 *
 * `make SNDREC=1`, for iOS: 20 s of sound (it pauses after 1 s of silence), kept in RAM and then
 * written to /private/var/surnia-sound.raw: the frames 5 ms before the DMA reads them, and for
 * every 20 ms round where in the ring something was written since the last one.
 * tools/sndrec.py turns it into a WAV file and a list.
 *
 * `make LAT=4`, with msmsd=0 (no iOS programs): a known tune through the same ring and
 * DMA, written ahead as iOS does; with the codec's frame-sync routing
 * as it was, then Android's, in turn.
 */
#ifdef SNDREC
#define REC_FRAMES (20u * RATE)
#define REC_ROUNDS 1400u
#define REC_AHEAD  256u                 /* frames */
#define REC_BLOCKS (RING_FRAMES / 64u)
struct vnode;
int vnode_open(const char *path, int fmode, int cmode, int flags, struct vnode **vpp, void *ctx) KSYM("vnode_open");
int vnode_close(struct vnode *vp, int flags, void *ctx) KSYM("vnode_close");
void *vfs_context_current(void) KSYM("vfs_context_current");
void *vfs_context_ucred(void *ctx) KSYM("vfs_context_ucred");
void *vfs_context_proc(void *ctx) KSYM("vfs_context_proc");
/* the offset is 64 bits, on the stack at sp + 0: the two ABIs agree */
int vn_rdwr(int rw, struct vnode *vp, void *base, int len, int64_t off, int seg, int ioflg, void *cred, int *resid,
            void *p) KSYM("vn_rdwr");

struct rec_line {
    uint32_t ms, pos, gen, at;          /* pos: the DMA's frame; at: frames recorded so far */
    uint32_t wrote[REC_BLOCKS / 32];    /* 64-frame pieces that changed, bit 0 = ring start */
};
static struct {
    uint32_t magic, rate, nframes, nlines;
    uint32_t *frames;
    struct rec_line *lines;
    uint32_t next, gen;
    int on, full;
    uint32_t sum[REC_BLOCKS];
} rec;

/* Four of the piece's frames: reading all of an uncached ring takes milliseconds. */
static uint32_t rec_sum(const volatile uint32_t *w, uint32_t b)
{
    uint32_t s = 0;
    for (uint32_t i = 5; i < 64; i += 16)
        s = (s << 5 | s >> 27) ^ w[b * 64 + i];
    return s;
}

/* After the eraser: what it cleared is not iOS writing. */
static void rec_sums(struct msmaudio *d)
{
    if (!d->ring_wc || !rec.lines || rec.full)
        return;
    for (uint32_t b = 0; b < REC_BLOCKS; b++) {
        uint32_t s = rec_sum((const volatile uint32_t *)(void *)d->ring_wc, b);
        if (!s || b == d->erased / 256u)
            rec.sum[b] = s;
    }
}

static void rec_write(void *arg, int wr)
{
    (void)arg;
    (void)wr;
    struct vnode *vp = 0;
    void *ctx = vfs_context_current();
    int rc = vnode_open("/private/var/surnia-sound.raw", 0x602 /* FWRITE O_CREAT O_TRUNC */, 0644, 0, &vp, ctx);
    uint64_t off = 0;
    struct { void *p; uint32_t n; } part[3] = { { &rec, 16 }, { rec.frames, rec.nframes * 4 },
                                                { rec.lines, rec.nlines * sizeof(struct rec_line) } };
    for (int i = 0; !rc && i < 3; i++)
        for (uint32_t o = 0; !rc && o < part[i].n;) {
            uint32_t n = part[i].n - o < 65536u ? part[i].n - o : 65536u;
            rc = vn_rdwr(1, vp, (char *)part[i].p + o, (int)n, (int64_t)off, 2 /* UIO_SYSSPACE */, 1 /* IO_UNIT */,
                         vfs_context_ucred(ctx), 0, vfs_context_proc(ctx));
            o += n;
            off += n;
        }
    if (vp)
        vnode_close(vp, 2 /* FWRITE */, ctx);
    IOLog("SOUND: recording of %u frames, %u rounds: %u bytes written (error %d)\n", rec.nframes, rec.nlines,
          (uint32_t)off, rc);
    thread_terminate(current_thread());
}

static void rec_round(struct msmaudio *d, uint32_t gen)
{
    const volatile uint32_t *w = (const volatile uint32_t *)(void *)d->ring_wc;
    int32_t p = hw_position();
    if (!d->hw || !w || p < 0 || rec.full)
        return;
    if (!rec.lines) {
        rec.lines = IOMalloc(REC_ROUNDS * sizeof(struct rec_line));
        rec.frames = IOMalloc(REC_FRAMES * 4u);
        if (!rec.lines || !rec.frames) {
            rec.full = 1;
            return;
        }
        rec.magic = 0x31444e53u;        /* "SND1" */
        rec.rate = RATE;
    }
    uint32_t pos = (uint32_t)p / 4u % RING_FRAMES, end = (pos + REC_AHEAD) % RING_FRAMES;
    if (rec.gen != gen) {               /* IO started anew */
        rec.gen = gen;
        rec.next = end;
        rec.on = 0;
        for (uint32_t b = 0; b < REC_BLOCKS; b++)
            rec.sum[b] = 0;             /* start IO cleared the ring */
    }
    struct rec_line *l = &rec.lines[rec.nlines];
    uint32_t any = 0;
    for (uint32_t b = 0; b < REC_BLOCKS; b++) {
        uint32_t s = rec_sum(w, b), bit = 1u << (b & 31u);
        l->wrote[b / 32] = (l->wrote[b / 32] & ~bit) | (s != rec.sum[b] ? bit : 0);
        any |= s != rec.sum[b];
        rec.sum[b] = s;
    }
    if (any)
        rec.on = 50;                    /* rounds: 1 s after iOS last wrote sound, pause */
    if (!rec.on) {
        rec.next = end;
        return;
    }
    rec.on--;
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    l->ms = (uint32_t)(ns / 1000000u);
    l->pos = pos;
    l->gen = gen;
    l->at = rec.nframes;
    rec.nlines++;
    while (rec.next != end && rec.nframes < REC_FRAMES) {
        rec.frames[rec.nframes++] = w[rec.next];
        rec.next = (rec.next + 1) % RING_FRAMES;
    }
    if (rec.nframes == REC_FRAMES || rec.nlines == REC_ROUNDS) {
        rec.full = 1;
        void *th;
        kernel_thread_start(rec_write, 0, &th);
    }
}
#endif

#if LAT == 4
/* C E G C E G C', then the scale's first five notes down: 0.3 s each, soft edges. */
static int16_t tune(uint32_t f)
{
    static const uint16_t note[] = { 523, 659, 784, 523, 659, 784, 1047, 784, 698, 659, 587, 523 };
    static const int16_t quarter[17] = { 0, 803, 1598, 2378, 3135, 3862, 4551, 5197, 5793, 6333, 6811, 7225,
                                         7568, 7839, 8035, 8153, 8192 };
    static uint32_t phase;
    uint32_t len = RATE * 3 / 10, n = f / len, at = f % len;
    if (n >= sizeof note / sizeof note[0])
        return 0;
    phase += (uint32_t)(((uint64_t)note[n] << 32) / RATE);
    uint32_t i = phase >> 24, q = i & 63u, frac = (phase >> 16) & 255u;       /* 256 steps a cycle */
    int up = !(i & 64u);
    uint32_t x = up ? q * 256u + frac : 64u * 256u - q * 256u - frac;        /* 0 .. 16384 */
    int32_t v = quarter[x >> 10] + ((quarter[(x >> 10) + (x < 16384u)] - quarter[x >> 10]) * (int32_t)(x & 1023u)) / 1024;
    uint32_t edge = at < len - at ? at : len - at;
    if (edge < 480)
        v = v * (int32_t)edge / 480;
    return (int16_t)(i & 128u ? -v : v);
}

static void snd_lab(struct msmaudio *d)
{
    volatile int16_t *ring = d->ring_wc;
    if (!ring)
        return;
    for (int go = 0; go < 6; go++) {
        int android = go & 1;
        for (uint32_t i = 0; i < RING_FRAMES * 2; i++)
            ring[i] = 0;
        hw_routing(android);
        uint32_t dry = 0;
        hw_gain(GAIN_CAP_DB, 0);
        if (go < 2)
            hw_dump(android ? "android" : "mine");
        hw_play(d->ring_phys, RING_BYTES, IO_FRAMES * BYTES_PER_FRAME);
        uint32_t f = 0, last = 0, played = 0, total = RATE * 4;
        while (played < total + 2048u) {
            uint32_t pos = (uint32_t)hw_position() / 4u % RING_FRAMES;
            played += (pos + RING_FRAMES - last) % RING_FRAMES;
            last = pos;
            for (; f < played + SAFETY_FRAMES; f++) {
                int16_t v = tune(f);
                ring[f % RING_FRAMES * 2] = v;
                ring[f % RING_FRAMES * 2 + 1] = v;
            }
            dry += hw_dry() != 0;
            IOSleep(20);
        }
        hw_stop();
        char b[100];
        snprintf(b, sizeof b, "TUNE: %d of 6 played with %s routing, DMA dry %u times\n", go + 1, android ? "Android's" : "the old", dry);
        gpu_ramlog(b);
        IOSleep(android ? 3000 : 1200);
    }
    hw_routing(1);
    gpu_ramlog("TUNE: DONE\n");
}
#endif

/*
 * CPUBENCH: both cores at work with sums whose answers are known (docs/CPU-PLAN.md), for
 * trying a clock and voltage: whole numbers, floating point (fused multiply-adds, the most
 * current), and memory. The first round, at the starting speed, gives the right answers.
 */
#include <arm_neon.h>
#include <mach/mach_time.h>

enum { CB_BIG = 4 << 20, CB_SMALL = 24 << 10 };
struct cb { uint32_t want[3], bad[3], rounds, us; uint8_t *mem; };
static struct cb cb[2];

static uint32_t cb_int(uint32_t x)
{
    uint32_t a = x, b = 0x9e3779b9u, c = 1;
    for (int i = 0; i < 6000000; i++) {
        a = a * 1664525u + 1013904223u;
        b ^= a >> 13 | a << 19;
        c += b * (a | 1u);
        b = b % ((c >> 8) | 1u) + a;
    }
    return a ^ b ^ c;
}

static uint32_t cb_float(float *m)
{
    for (unsigned i = 0; i < CB_SMALL / 4; i++)
        m[i] = 1.0f + (float)(i * 37 % 101) / 1000.0f;
    float32x4_t s0 = vdupq_n_f32(0.5f), s1 = s0, s2 = s0, s3 = s0, k = vdupq_n_f32(0.499f);
    for (int r = 0; r < 900; r++)
        for (unsigned i = 0; i < CB_SMALL / 4; i += 16) {
            float32x4_t a = vld1q_f32(m + i), b = vld1q_f32(m + i + 4), c = vld1q_f32(m + i + 8), d = vld1q_f32(m + i + 12);
            s0 = vmlaq_f32(a, s0, k), s1 = vmlaq_f32(b, s1, k), s2 = vmlaq_f32(c, s2, k), s3 = vmlaq_f32(d, s3, k);
            vst1q_f32(m + i, vmlaq_f32(k, a, k));
        }
    uint32x4_t x = veorq_u32(veorq_u32(vreinterpretq_u32_f32(s0), vreinterpretq_u32_f32(s1)), veorq_u32(vreinterpretq_u32_f32(s2), vreinterpretq_u32_f32(s3)));
    return vgetq_lane_u32(x, 0) ^ vgetq_lane_u32(x, 1) * 3u ^ vgetq_lane_u32(x, 2) * 5u ^ vgetq_lane_u32(x, 3) * 7u;
}

static uint32_t cb_memory(uint8_t *m)
{
    uint32_t *w = (uint32_t *)m, x = 0x12345678u, s = 0;
    for (unsigned i = 0; i < CB_BIG / 8; i++) {
        x ^= x << 13, x ^= x >> 17, x ^= x << 5;
        w[i] = x;
    }
    memcpy(m + CB_BIG / 2, m, CB_BIG / 2);
    for (unsigned i = 0; i < CB_BIG / 4; i++)
        s = (s << 5 | s >> 27) + w[i];
    return s;
}

static void *cb_run(void *arg)
{
    struct cb *c = arg;
    for (;;) {
        const uint64_t t = mach_absolute_time();
        const uint32_t got[3] = { cb_int(7), cb_float((float *)c->mem), cb_memory(c->mem) };
        c->us = (uint32_t)((mach_absolute_time() - t) * 5 / 96);
        for (int i = 0; i < 3; i++) {
            if (!c->rounds)
                c->want[i] = got[i];
            else if (got[i] != c->want[i])
                c->bad[i]++;
        }
        c->rounds++;
    }
    return NULL;
}

static void cpubench(void)
{
    pthread_t t;
    for (int i = 0; i < 2; i++) {
        cb[i].mem = valloc(CB_BIG);
        pthread_create(&t, NULL, cb_run, &cb[i]);
    }
    for (int n = 0;; n++) {
        sleep(1);
        say("GB cpu %d s: rounds %u %u, a round %u %u us, wrong %u/%u/%u %u/%u/%u, both the same: %s", n, cb[0].rounds, cb[1].rounds,
            cb[0].us, cb[1].us, cb[0].bad[0], cb[0].bad[1], cb[0].bad[2], cb[1].bad[0], cb[1].bad[1], cb[1].bad[2],
            memcmp(cb[0].want, cb[1].want, sizeof cb[0].want) ? "NO" : "yes");
    }
}

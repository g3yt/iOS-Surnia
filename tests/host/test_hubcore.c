/* kext/msmio/hubcore.c: the sensor hub's messages, against vectors made by hand from Motorola's driver. */
#include <stdio.h>
#include <string.h>

#include "hubcore.h"

static int checks, failures;
#define CHECK(x) do { checks++; if (!(x)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); } } while (0)

static void seal(uint8_t *m)      /* plain bytes -> as the hub sends them */
{
    for (unsigned i = 0; i < HUB_BODY; i += 2) { uint8_t t = m[i]; m[i] = m[i + 1]; m[i + 1] = t; }
    uint16_t c = hub_crc(m, HUB_BODY);
    m[94] = (uint8_t)(c >> 8); m[95] = (uint8_t)c;
}

int main(void)
{
    CHECK(hub_crc((const uint8_t *)"123456789", 9) == 0x31C3);       /* CRC-16/XMODEM's check value */
    CHECK(hub_crc((const uint8_t *)"\x01", 1) == 0x1021);
    uint8_t m[HUB_MSG], z[HUB_MSG] = { 0 };
    const uint8_t rate[2] = { 0x01, 0xF4 };
    hub_message(m, HUB_WRITE_REG, HUB_ALS_RATE, rate, 2);
    CHECK(!memcmp(m, "\xAE\xF9\x6F\x02\x02\x00\xF4\x01\x00", 9));
    CHECK(hub_crc(m, HUB_MSG) == 0);                                 /* a CRC sent high byte first */
    CHECK(hub_reply(m) == 0 && m[0] == 0xF9 && m[3] == 0x6F && m[7] == 0xF4);
    hub_message(m, HUB_READ_IRQ, 0, 0, 94);
    CHECK(m[4] == 94 && m[3] == HUB_READ_IRQ);
    CHECK(hub_reply(z) == 1);
    hub_message(m, HUB_READ_REG, 1, 0, 1);
    m[20] ^= 4;
    CHECK(hub_reply(m) == -1);

    memset(m, 0, sizeof(m));
    m[0] = HUB_M_ACCEL | HUB_M_ALS;
    static const int16_t v[4][3] = { { 1, -2, 1024 }, { -32768, 32767, 0 }, { 5, 6, 7 }, { 8, 9, 10 } };
    for (int i = 0; i < 4; i++)
        for (int k = 0; k < 3; k++) {
            m[3 + 7 * i + 2 * k] = (uint8_t)((uint16_t)v[i][k] >> 8);
            m[4 + 7 * i + 2 * k] = (uint8_t)v[i][k];
        }
    m[3 + 32] = 3; m[3 + 28] = 2;                                    /* 3, 0, 1: around the end */
    m[42] = 0x12; m[43] = 0x34;
    seal(m);
    struct hub_event e;
    CHECK(hub_reply(m) == 0);
    hub_parse_irq(m, &e);
    CHECK(e.status == 0x21 && e.accels == 3 && e.lux == 0x1234);
    CHECK(!memcmp(e.accel[0], v[3], 6) && !memcmp(e.accel[1], v[0], 6) && !memcmp(e.accel[2], v[1], 6));
    m[3 + 28] = 0xFF; m[3 + 32] = 0xFF;                              /* nonsense indexes stay in bounds */
    hub_parse_irq(m, &e);
    CHECK(e.accels == 0);
    m[0] = 0;
    m[3 + 28] = 1;
    hub_parse_irq(m, &e);
    CHECK(e.accels == 0);
    struct hub_wake w;
    memset(m, 0, sizeof(m));
    m[0] = HUB_M_PROX; m[1] = 1; m[2] = 2; m[6] = 1; m[8] = HUB_HS_DETECTED;
    hub_parse_wake(m, &w);
    CHECK(w.status == 0x020102 && w.prox == 1 && w.headset == HUB_HS_DETECTED);

    for (uint32_t lsb = 256; lsb <= 16384; lsb *= 2) {
        struct hub_scale s = { 0, 0, 0 };
        const int16_t rest[3] = { (int16_t)(lsb / 10), (int16_t)(-(int)lsb / 16), (int16_t)(lsb - lsb / 50) };
        int changed = 0;
        for (int i = 0; i < 40; i++)
            changed += hub_scale_add(&s, rest);
        CHECK(changed == 1 && s.lsb == lsb);
        const int16_t shake[3] = { (int16_t)(lsb * 3 / 2), 0, 0 };   /* no rest: nothing learnt */
        for (int i = 0; i < 40; i++)
            changed += hub_scale_add(&s, shake);
        CHECK(changed == 1 && s.lsb == lsb);
        int32_t o[3];
        const int16_t up[3] = { 0, (int16_t)-(int)lsb, (int16_t)lsb };
        hub_to_ios(&s, up, o);
        CHECK(o[0] == 0 && o[1] == 65536 && o[2] == -65536);         /* face up: z = -1 g in iOS */
        const int16_t max[3] = { 32767, -32768, 1 };
        hub_to_ios(&s, max, o);
        CHECK(o[0] < 0 && o[1] > 0 && o[2] <= 0);
    }
    struct hub_scale s = { 0, 0, 0 };
    const int16_t none[3] = { 0, 0, 0 };
    for (int i = 0; i < 40; i++)
        CHECK(!hub_scale_add(&s, none));
    CHECK(s.lsb == 0);
    printf("hubcore: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}

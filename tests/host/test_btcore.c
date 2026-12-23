/* kext/msmaudio/btcore.c: H4 packets out of a byte stream cut anywhere, and the vendor commands. */
#include <stdio.h>
#include <string.h>

#include "btcore.h"

static int checks, failures;
#define CHECK(x) do { checks++; if (!(x)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); } } while (0)

int main(void)
{
    static struct bt_in in;
    static uint8_t s[4096], last[BT_MAX];
    uint32_t n = 0, want[5] = { 4, 7, 5 + 300, 6, 5 }, at = 0;
    memcpy(s + n, "\x01\x03\x0c\x00", 4); n += 4;                       /* a command without parameters */
    memcpy(s + n, "\x01\x13\x0c\x03xyz", 7); n += 7;
    memcpy(s + n, "\x02\x0b\x20\x2c\x01", 5); memset(s + n + 5, 1, 300); n += 305;  /* data, 300 bytes */
    memcpy(s + n, "\x04\x0e\x03" "abc", 6); n += 6;
    memcpy(s + n, "\x02\x0b\x20\x00\x00", 5); n += 5;                   /* data, none */
    uint32_t start = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t len = bt_byte(&in, s[i]);
        if (!len)
            continue;
        memcpy(last, in.b, len);
        CHECK(at < 5 && len == want[at] && i + 1 == start + len);
        CHECK(!memcmp(last, s + start, len));
        start += len;
        at++;
    }
    CHECK(at == 5 && !in.bad && !in.have);
    /* lost framing: other bytes are passed over; too long: dropped, then on again */
    CHECK(!bt_byte(&in, 0) && !bt_byte(&in, 0xff) && in.bad == 2 && !in.have);
    const uint8_t big[5] = { 2, 0, 0, 0xff, 0xff };
    for (int i = 0; i < 5; i++)
        CHECK(!bt_byte(&in, big[i]));
    CHECK(in.bad == 3 && !in.have);
    CHECK(!bt_byte(&in, 1) && !bt_byte(&in, 3) && !bt_byte(&in, 0x0c) && bt_byte(&in, 0) == 4);
    /* exactly the most that fits, and one more */
    for (uint32_t more = 0; more < 2; more++) {
        uint32_t body = BT_MAX - 5 + more, got = 0;
        uint8_t h[5] = { 2, 1, 0, (uint8_t)body, (uint8_t)(body >> 8) };
        for (int i = 0; i < 5; i++)
            got |= bt_byte(&in, h[i]);
        for (uint32_t i = 0; !more && i < body; i++)
            got |= bt_byte(&in, 9);
        CHECK(got == (more ? 0 : BT_MAX) && !in.have);
    }
    uint8_t ev[8];
    CHECK(bt_answer((const uint8_t *)"\x18\xfc\x02\0\0", 5, ev) == 7 && !memcmp(ev, "\x04\x0e\x04\x01\x18\xfc\x00", 7));
    CHECK(!bt_answer((const uint8_t *)"\x03\x0c\x00", 3, ev) && !bt_answer((const uint8_t *)"\x01\x10\x00", 3, ev));
    CHECK(!bt_answer((const uint8_t *)"\x18\xfc", 2, ev));
    printf("btcore: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}

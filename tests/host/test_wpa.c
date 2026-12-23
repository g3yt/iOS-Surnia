/* Host tests for kext/msmaudio/wpa.c. */
#include <stdio.h>
#include <string.h>

#include "wpa.h"
#include "wpa_vectors.h"

static int checks, failures;
#define CHECK(x) do { checks++; if (!(x)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); } } while (0)

int main(void)
{
    uint8_t o[256], h[20];
    uint32_t n;
    /* RFC 2202 1, 2 and 6 (a key longer than a block) */
    uint8_t k[80];
    memset(k, 0x0b, 20);
    wpa_hmac_sha1(k, 20, (const uint8_t *)"Hi There", 8, h);
    CHECK(!memcmp(h, "\xb6\x17\x31\x86\x55\x05\x72\x64\xe2\x8b\xc0\xb6\xfb\x37\x8c\x8e\xf1\x46\xbe\x00", 20));
    wpa_hmac_sha1((const uint8_t *)"Jefe", 4, (const uint8_t *)"what do ya want for nothing?", 28, h);
    CHECK(!memcmp(h, "\xef\xfc\xdf\x6a\xe5\xeb\x2f\xa2\xd2\x74\x16\xd5\xf1\x84\xdf\x9c\x25\x9a\x7c\x79", 20));
    memset(k, 0xaa, 80);
    wpa_hmac_sha1(k, 80, (const uint8_t *)"Test Using Larger Than Block-Size Key - Hash Key First", 54, h);
    CHECK(!memcmp(h, "\xaa\x4a\xe5\xe1\x52\x72\xd0\x0e\x95\x70\x56\x37\xce\x8a\x3b\x55\xed\x40\x21\x12", 20));
    /* every length up to 199, each keyed by the one before (Python's hmac) */
    uint8_t d[200];
    memset(h, 0, 20);
    for (int i = 0; i < 200; i++) d[i] = (uint8_t)(i * 7);
    for (uint32_t i = 0; i < 200; i++) { uint8_t key[20]; memcpy(key, h, 20); wpa_hmac_sha1(key, 20, d, i, h); }
    CHECK(!memcmp(h, "\xdb\x53\xd3\x3f\x9f\x46\xef\xa6\x6b\xfa\x35\x08\xa6\x13\x7d\x82\x98\x81\xcd\x2f", 20));
    /* RFC 3394 4.1 */
    for (int i = 0; i < 16; i++) k[i] = (uint8_t)i;
    static const uint8_t c[24] = "\x1f\xa6\x8b\x0a\x81\x12\xb4\x47\xae\xf3\x4b\xd8\xfb\x5a\x7b\x82\x9d\x3e\x86\x23\x71\xd2\xcf\xe5";
    CHECK(!wpa_unwrap(k, c, 24, o) && !memcmp(o, "\x00\x11\x22\x33\x44\x55\x66\x77\x88\x99\xaa\xbb\xcc\xdd\xee\xff", 16));
    k[3] ^= 1; CHECK(wpa_unwrap(k, c, 24, o)); CHECK(wpa_unwrap(k, c, 20, o));
    /* the whole exchange */
    struct wpa w;
    memset(&w, 0, sizeof w);
    memcpy(w.pmk, v_pmk, 32);
    memcpy(w.ap, "\x0c\x11\x22\x33\x44\x55", 6);
    memcpy(w.self, "\x02SURN\x01", 6);
    for (int i = 0; i < 32; i++) w.snonce[i] = (uint8_t)(100 + i);
    struct wpa fresh = w;
    CHECK(wpa_input(&w, v_m3, sizeof v_m3, o, &n) == WPA_IGNORED);
    CHECK(wpa_input(&w, v_m1, sizeof v_m1, o, &n) == WPA_REPLY && n == sizeof v_m2 && !memcmp(o, v_m2, n));
    CHECK(!memcmp(w.ptk, v_ptk, 48));
    uint8_t bad[sizeof v_m3];
    memcpy(bad, v_m3, sizeof bad); bad[120] ^= 1;
    CHECK(wpa_input(&w, bad, sizeof bad, o, &n) == WPA_BAD_MIC && !n && !w.done);
    CHECK(wpa_input(&w, v_m3, sizeof v_m3, o, &n) == WPA_KEYS && n == sizeof v_m4 && !memcmp(o, v_m4, n));
    CHECK(w.gtk_id == 2 && w.gtk[0] == 200 && w.gtk[15] == 215);
    CHECK(wpa_input(&w, v_m3, sizeof v_m3, o, &n) == WPA_IGNORED);      /* the same again: no keys, no answer */
    CHECK(wpa_input(&w, v_m1, sizeof v_m1, o, &n) == WPA_IGNORED);
    CHECK(wpa_input(&w, v_g1, sizeof v_g1, o, &n) == WPA_GROUP && n == sizeof v_g2 && !memcmp(o, v_g2, n));
    CHECK(w.gtk_id == 1 && w.gtk[1] == 1);
    /* the wrong password: message 3 is refused */
    w = fresh; w.pmk[0] ^= 1;
    wpa_input(&w, v_m1, sizeof v_m1, o, &n);
    CHECK(wpa_input(&w, v_m3, sizeof v_m3, o, &n) == WPA_BAD_MIC);
    /* cut short, and with wrong lengths: never past the end */
    for (uint32_t l = 0; l < sizeof v_m3; l++) {
        uint8_t t[sizeof v_m3]; w = fresh; wpa_input(&w, v_m1, sizeof v_m1, o, &n);
        memcpy(t + sizeof t - l, v_m3, l);
        CHECK(wpa_input(&w, t + sizeof t - l, l, o, &n) == WPA_IGNORED);
        if (l > 98) { t[sizeof t - l + 2] = 0; t[sizeof t - l + 3] = (uint8_t)(l - 4); wpa_input(&w, t + sizeof t - l, l, o, &n); }
    }
    printf("wpa: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}

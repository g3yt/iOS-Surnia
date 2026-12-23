/*
 * The station's side of WPA2-Personal's key exchange (IEEE 802.11 12.7), AES
 * only, and the primitives it needs. No kernel or hardware dependency; tested
 * on the Mac (tests/host/test_wpa.c). The PMK comes ready made: PBKDF2 over
 * the password and the network's name is done on the Mac.
 */
#ifndef SURNIA_WPA_H
#define SURNIA_WPA_H

#include <stdint.h>

void wpa_hmac_sha1(const uint8_t *key, uint32_t klen, const uint8_t *d, uint32_t len, uint8_t out[20]);
void wpa_prf(const uint8_t *key, uint32_t klen, const char *label, const uint8_t *d, uint32_t len, uint8_t *out,
             uint32_t n);
/* RFC 3394: n is a multiple of 8, out gets n - 8 bytes. -1: wrong key or damaged. */
int wpa_unwrap(const uint8_t kek[16], const uint8_t *in, uint32_t n, uint8_t *out);

#define WPA_RSN_LEN 22u
extern const uint8_t wpa_rsn[WPA_RSN_LEN];      /* ours: CCMP, CCMP, PSK */

struct wpa {
    uint8_t pmk[32], ap[6], self[6], snonce[32];    /* set by the caller; the rest zero */
    uint8_t anonce[32], ptk[48], gtk[16], replay[8];
    uint8_t gtk_id, have_ptk, done;
};
#define WPA_TK(w) ((w)->ptk + 32)

enum { WPA_IGNORED, WPA_REPLY, WPA_KEYS, WPA_GROUP, WPA_BAD_MIC, WPA_UNSUPPORTED };
#define WPA_REPLY_MAX (99u + WPA_RSN_LEN)
/* An EAPOL packet (from its version byte). For REPLY, KEYS and GROUP an answer
 * of *n bytes is in out, to be sent first; with KEYS both keys are then to be
 * installed, with GROUP the new group key. Keys are given once, however often
 * the network repeats its message. */
int wpa_input(struct wpa *w, const uint8_t *p, uint32_t len, uint8_t out[WPA_REPLY_MAX], uint32_t *n);

#endif

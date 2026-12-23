/*
 * What iOS's Wi-Fi service (wifid, and through it the Wi-Fi page in Settings)
 * asks of a Wi-Fi interface: the Apple80211 requests, answered from the state
 * below. No kernel or hardware dependency: tests/host/a80211_wifid.py runs
 * Apple's own code against it on the Mac.
 *
 * Layouts were read off that code (iOS 6.1.3's EmbeddedAirPortLib-61) by giving
 * it numbered patterns; names after OpenIntelWireless' apple80211_ioctl.h.
 */
#ifndef SURNIA_A80211_H
#define SURNIA_A80211_H

#include "wlancore.h"

#define A8_SIOCSET 0x802069c8u
#define A8_SIOCGET 0xc02069c9u
struct a8_req { char ifname[16]; uint32_t type; int32_t val; uint32_t len, data; };   /* data: a user address */

enum {                                          /* requests */
    A8_SSID = 1, A8_AUTH_TYPE = 2, A8_CHANNEL = 4, A8_RATE = 8, A8_BSSID = 9, A8_SCAN_REQ = 10, A8_SCAN_RESULT = 11,
    A8_CAPS = 12, A8_STATE = 13, A8_RSSI = 16, A8_NOISE = 17, A8_POWER = 19, A8_ASSOCIATE = 20, A8_ASSOC_RESULT = 21,
    A8_DISASSOCIATE = 22, A8_CHANNELS = 27, A8_DEAUTH = 29,
    A8_CURRENT = 103,                           /* the network we are on, as a scan result */
    A8_RSSI_BOUNDS = 106,
};
enum { A8_EV_POWER = 1, A8_EV_SSID = 2, A8_EV_BSSID = 3, A8_EV_LINK = 4, A8_EV_ASSOC = 9, A8_EV_SCAN = 10 };    /* events */
enum {                                          /* results of joining */
    A8_PENDING = 0, A8_OK = 1, A8_FAILED = 2, A8_DENIED = 5, A8_TIMEOUT = 9, A8_BAD_CIPHER = 16, A8_BAD_AKM = 17,
    A8_BAD_KEY = 21,
};

/* dBm. Networks weaker than the threshold are left out of the Wi-Fi page. With no
 * answer to A8_RSSI_BOUNDS the page uses +10, which leaves out every network. */
#define A8_WEAKEST    (-95)
#define A8_STRONGEST  (-40)
#define A8_THRESHOLD  (-95)

#define A8_NETS       40u
#define A8_IE_MAX     512u
#define A8_ANSWER_MAX 1544u
#define A8_SCAN_LEN   140u                      /* a scan result; at 134 the room for its elements, at 136 their address */
#define A8_ASSOC_LEN  416u
#define A8_LINK_LEN   20u                       /* the data of A8_EV_LINK */

struct a8_net {
    struct wlan_bss b;
    uint32_t ms;                                /* when last heard */
    uint16_t ie_len;
    uint8_t ie[A8_IE_MAX];                      /* the beacon's elements, whole ones */
};

struct a8_join { uint8_t ssid_len, ssid[32], bssid[6], wpa2, pmk[32]; };

struct a8 {
    struct a8_net *net;                         /* A8_NETS of them */
    unsigned nets, next;                        /* next: the one the next SCAN_RESULT gets */
    struct wlan_bss ap;                         /* the network we are on, while up */
    struct a8_net on;                           /* the same with its elements, kept from later scans */
    int up, noise;
    int result;                                 /* the last join's */
    uint16_t reason;                            /* why the network ended it */
    uint8_t off;                                /* the switch in Settings */
    /* For the Wi-Fi thread, which clears them. */
    uint8_t want_scan, want_join, want_leave;
    struct a8_join join;
};

/* Each returns 0 or an errno. get: the answer into out (A8_ANSWER_MAX), its
 * length into *len (the room on entry), or a bare number into *val. */
int a8_get(struct a8 *s, uint32_t type, int32_t *val, uint8_t *out, uint32_t *len);
int a8_set(struct a8 *s, uint32_t type, int32_t val, const uint8_t *in, uint32_t len);
/* The next result into out; *n: whose elements go with it. */
int a8_scan_next(struct a8 *s, uint8_t out[A8_SCAN_LEN], const struct a8_net **n, uint32_t now_ms);
/* The network we are on, in the same form: Settings and wifid take a join for
 * failed while this has no answer. */
int a8_current(const struct a8 *s, uint8_t out[A8_SCAN_LEN], const struct a8_net **n);
/* The join with s->join worked, and this is the network. */
void a8_online(struct a8 *s, const struct wlan_bss *ap);
void a8_link_data(const struct a8 *s, uint8_t out[A8_LINK_LEN]);

/* A beacon heard: into the list, or its entry renewed. */
void a8_heard(struct a8 *s, const struct wlan_bss *b, const uint8_t *ie, uint32_t len, uint32_t now_ms);
/* Drops what was last heard before ms. */
void a8_forget(struct a8 *s, uint32_t before_ms);
/* The strongest network to join as asked, or -1. */
int a8_find(const struct a8 *s, const struct a8_join *j);

#endif

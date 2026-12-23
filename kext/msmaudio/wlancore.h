/*
 * Wi-Fi on the WCNSS processor: messages of its MAC layer (SMD channel
 * WLAN_CTRL) and the frames its DMA engine (DXE) delivers. No kernel or
 * hardware dependency; tested on the Mac (tests/host/test_wlancore.c).
 * After mainline Linux: drivers/net/wireless/ath/wcn36xx (v6.6).
 */
#ifndef SURNIA_WLANCORE_H
#define SURNIA_WLANCORE_H

#include <stdint.h>

/* Requests; the answer's type is one more, its status the word at 8. */
#define WLAN_START        0u
#define WLAN_INIT_SCAN    4u
#define WLAN_START_SCAN   6u
#define WLAN_END_SCAN     8u
#define WLAN_FINISH_SCAN  10u
#define WLAN_NV           55u
#define WLAN_ADD_SELF     125u

#define WLAN_NV_FRAG      3072u
#define WLAN_MSG_MAX      (16u + WLAN_NV_FRAG)

/* Each writes a whole message to out and returns its length. */
uint32_t wlan_start_req(uint8_t *out);          /* with Linux's settings for the WCN3620 */
uint32_t wlan_nv_req(uint8_t *out, const uint8_t *nv, uint32_t len, uint32_t seq);   /* 0 past the end */
uint32_t wlan_add_self_req(uint8_t *out, const uint8_t mac[6]);
uint32_t wlan_init_scan_req(uint8_t *out);
uint32_t wlan_channel_req(uint8_t *out, uint32_t type, uint8_t channel);     /* START_SCAN, END_SCAN */
uint32_t wlan_finish_scan_req(uint8_t *out, uint8_t channel);

/* The receive rings (registers from 0x0a202000). */
#define DXE_RESET      0x000u
#define DXE_RESET_VAL  0x5c89u
#define DXE_ENABLE     0x004u           /* wake a channel that ran out of buffers */
#define DXE_INT_RAW    0x020u
#define DXE_RX_LOW     0x440u           /* channel 1: data */
#define DXE_RX_HIGH    0x4c0u           /* channel 3: management */
#define DXE_CH_CTL     0x00u            /* in a channel */
#define DXE_CH_STATUS  0x04u
#define DXE_CH_SRC     0x0cu
#define DXE_CH_DEST    0x14u
#define DXE_CH_NEXT    0x1cu
#define DXE_VALID      1u               /* in a descriptor's control word: the engine's */
#define DXE_PKT_SIZE   0xf20u
struct dxe_desc { uint32_t ctrl, len, src, dst, next, src_h, dst_h, next_h; };
struct dxe_rx { uint32_t reg, queue, ctrl, ch_ctl, mask; };
extern const struct dxe_rx dxe_rx_low, dxe_rx_high;
/* n descriptors at d (physical dphys) with a 4 KB buffer each from bufs. */
void dxe_ring(volatile struct dxe_desc *d, uint32_t dphys, uint32_t bufs, uint32_t n, const struct dxe_rx *ch);

/* A received buffer: a 76-byte descriptor in big-endian words, then the frame. */
#define WLAN_BD_WORDS 19u
struct wlan_frame { uint32_t off, len; int rssi; uint8_t channel; };    /* channel 0: not from a scan */
int wlan_rx(const uint32_t bd[WLAN_BD_WORDS], struct wlan_frame *f);

enum { WLAN_OPEN, WLAN_WEP, WLAN_WPA, WLAN_WPA2, WLAN_WPA3, WLAN_ENTERPRISE };
struct wlan_bss {
    uint8_t bssid[6], channel, security, ssid_len;
    char ssid[33];
    int rssi;
    uint16_t interval, caps;
    uint8_t dtim, group_cipher;         /* 4: CCMP, 2: TKIP, 0: not told */
};
/* A beacon or probe response to its network; -1 for anything else. ssid gets
 * '?' for unprintable bytes (for the log). */
int wlan_beacon(const uint8_t *fr, uint32_t len, struct wlan_bss *b);

/*
 * Joining. No 802.11n yet: b/g rates, so 54 Mbit/s at most, and no QoS.
 */
#define WLAN_CONFIG_STA   12u
#define WLAN_CONFIG_BSS   16u
#define WLAN_JOIN         20u
#define WLAN_DELETE_STA   14u
#define WLAN_DELETE_BSS   18u
#define WLAN_SET_BSSKEY   24u
#define WLAN_SET_STAKEY   26u
#define WLAN_RMV_BSSKEY   28u
#define WLAN_RMV_STAKEY   30u
#define WLAN_DEL_SELF     127u
#define WLAN_CH_SWITCH    42u
#define WLAN_SET_LINK     44u
#define WLAN_LINK_IDLE      0u
#define WLAN_LINK_PREASSOC  1u
#define WLAN_LINK_POSTASSOC 2u

struct wlan_link {
    struct wlan_bss ap;
    uint8_t self[6];
    uint8_t self_sta, self_dpu;                 /* from ADD_STA_SELF's answer */
    uint8_t bss, bss_sta, bss_dpu, sign;        /* from CONFIG_BSS's: the sign is that of bss_dpu, not CONFIG_STA's */
    uint8_t sta;                                /* from CONFIG_STA's: the one to delete */
    uint8_t joined, encrypted;                  /* association done; pairwise key in place */
    uint16_t aid;
};
uint32_t wlan_delete_req(uint8_t *out, uint16_t what, uint8_t index);
uint32_t wlan_del_self_req(uint8_t *out, const uint8_t self[6]);
uint32_t wlan_rmv_key_req(uint8_t *out, const struct wlan_link *l, int group, uint8_t id);
uint32_t wlan_switch_req(uint8_t *out, const struct wlan_link *l);
uint32_t wlan_link_req(uint8_t *out, const struct wlan_link *l, uint32_t state);
uint32_t wlan_join_req(uint8_t *out, const struct wlan_link *l);
uint32_t wlan_config_bss_req(uint8_t *out, const struct wlan_link *l);
uint32_t wlan_config_sta_req(uint8_t *out, const struct wlan_link *l);
uint32_t wlan_sta_key_req(uint8_t *out, const struct wlan_link *l, const uint8_t key[16]);
uint32_t wlan_bss_key_req(uint8_t *out, const struct wlan_link *l, uint8_t id, const uint8_t key[16]);

/* Frames to send, each returning its length. */
uint32_t wlan_auth(uint8_t *f, const struct wlan_link *l);
uint32_t wlan_assoc(uint8_t *f, const struct wlan_link *l, const uint8_t *rsn, uint32_t rsn_len);
uint32_t wlan_deauth(uint8_t *f, const struct wlan_link *l);
uint32_t wlan_data(uint8_t *f, const struct wlan_link *l, const uint8_t to[6], uint16_t ethertype, const uint8_t *d,
                   uint32_t n);
/* A received data frame's payload behind its SNAP header; -1: none. */
int wlan_payload(const uint8_t *f, uint32_t len, uint16_t *ethertype, uint32_t *at);

/* The transmit rings: each frame is two descriptors, one for a 40-byte header
 * (here already in the engine's byte order), one for the frame. */
#define WLAN_TXBD_WORDS 10u
struct dxe_tx { uint32_t reg, idle, ctrl_bd, ctrl_frame, ch_ctl; };
extern const struct dxe_tx dxe_tx_data, dxe_tx_mgmt;
#define DXE_TX_QUEUE 0x17u
void wlan_txbd(uint32_t bd[WLAN_TXBD_WORDS], const struct wlan_link *l, const uint8_t *f, uint32_t len);

#define WLAN_DHCP_LEN 328u
/* A whole IP packet asking for an address; bcast: the answer to everyone. */
uint32_t wlan_dhcp_discover(uint8_t *p, const uint8_t self[6], uint32_t xid, int bcast);
/* An offer to us: 0 and the address, the server and the router (0: not told). */
int wlan_dhcp_offer(const uint8_t *p, uint32_t len, const uint8_t self[6], uint32_t xid, uint8_t ip[4], uint8_t router[4]);

#endif

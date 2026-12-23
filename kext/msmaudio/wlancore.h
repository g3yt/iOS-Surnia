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
struct wlan_bss { uint8_t bssid[6], channel, security, ssid_len; char ssid[33]; int rssi; };
/* A beacon or probe response to its network; -1 for anything else. ssid gets
 * '?' for unprintable bytes (for the log). */
int wlan_beacon(const uint8_t *fr, uint32_t len, struct wlan_bss *b);

#endif

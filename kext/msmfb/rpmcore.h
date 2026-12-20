/*
 * Requests to the RPM (MSM8916's resource power manager) over shared memory,
 * as the stock kernel and mainline Linux make them: SMEM's global table of
 * contents locates an SMD channel ("rpm_requests", edge 15), and each
 * request is one SMD packet holding an RPM "req" message of key/value pairs.
 *
 * The RPM owns some PMIC regulators outright (surnia's L16, the touchscreen
 * supply: SPMI writes from the apps processor get "not owner"), so they are
 * switched by asking it.
 *
 * No kernel or hardware dependency: memory goes through struct rpm_bus (32-bit
 * accesses by physical address, as SMEM's RPM message RAM requires), so the
 * host tests (tests/host/test_rpmcore.c) run this against a simulated RPM.
 *
 * Layouts (all little-endian 32-bit words unless noted):
 *   SMEM header: the global TOC at +0xd0, 16 bytes an item: allocated,
 *     offset, size, aux_base (0: the main region; else the region at that
 *     physical address, here the RPM message RAM). "initialized" at +0xc0.
 *   Channel allocation tables (items 13 and 266): 32-byte entries, name[20],
 *     cid, flags (low byte: edge), ref_count. The channel's info pair is item
 *     14 + cid (or 138 + cid), its two FIFOs item 338 + cid (or 202 + cid),
 *     ours (tx) in the first half.
 *   Info pair: our side, then the RPM's. Each: state, eight flags (fDSR fCTS
 *     fCD fRI fHEAD fTAIL fSTATE fBLOCKREADINTR), tail, head; the flags are
 *     bytes (20-byte side) or words (44-byte side, used where the info lives
 *     in RPM message RAM). A side's head is written by its writer, its tail
 *     by the reader.
 *   SMD packet: a 20-byte header (payload length, four zero words), payload.
 *   RPM request: "req" (0x00716572), length; msg_id, set (0 active, 1
 *     sleep), resource type, resource id, data length; then per key: key,
 *     4, value. Reply: "req", length, then messages (type, length, payload
 *     padded to 4): "msg#" (0x2367736d) with the msg_id, "err" with text.
 */
#ifndef MSMFB_RPMCORE_H
#define MSMFB_RPMCORE_H

#include <stdint.h>

struct rpm_bus {
    uint32_t (*rd)(uint32_t phys);
    void (*wr)(uint32_t phys, uint32_t v);
    void (*ring)(void);              /* the RPM's doorbell (APCS IPC bit 0) */
    void (*sleep_ms)(unsigned ms);
    uint32_t smem, smem_size;        /* main SMEM region */
    uint32_t aux, aux_size;          /* RPM message RAM */
};

enum smd_state {
    SMD_CLOSED = 0, SMD_OPENING = 1, SMD_OPENED = 2, SMD_FLUSHING = 3,
    SMD_CLOSING = 4, SMD_RESET = 5, SMD_RESET_OPENING = 6,
};

/* Fields of one side of an info pair. */
enum smd_field {
    SMD_STATE, SMD_FDSR, SMD_FCTS, SMD_FCD, SMD_FRI, SMD_FHEAD, SMD_FTAIL, SMD_FSTATE, SMD_FBLOCKREADINTR,
    SMD_TAIL, SMD_HEAD,
};

struct smd_chan {
    uint32_t tx_info, rx_info;       /* physical addresses of the two sides */
    int word;                        /* 44-byte sides with word flags */
    uint32_t tx_fifo, rx_fifo, fifo_size;
};

#define RPM_ERR_NOITEM   (-1)  /* SMEM item missing or out of its region */
#define RPM_ERR_NOCHAN   (-2)  /* no such channel on that edge */
#define RPM_ERR_LAYOUT   (-3)  /* info or FIFO item of an unknown size */
#define RPM_ERR_TIMEOUT  (-4)
#define RPM_ERR_TOOBIG   (-5)
#define RPM_ERR_REPLY    (-6)  /* malformed reply, or one for another message */
#define RPM_ERR_REFUSED  (-7)  /* the RPM answered "err" */
#define RPM_ERR_STATE    (-8)  /* the RPM's side went to a closing/reset state */

#define RPM_TYPE_LDOA  0x616f646cu  /* "ldoa" */
#define RPM_KEY_SWEN   0x6e657773u  /* "swen": software enable */
#define RPM_KEY_UV     0x00007675u  /* "uv": microvolts */
#define RPM_KEY_MA     0x0000616du  /* "ma": load, mA */
#define RPM_KEY_BW     0x00007762u  /* "bw": bus bandwidth, bytes/s, 64-bit */
#define RPM_SET_ACTIVE 0u
#define RPM_SET_SLEEP  1u

const char *rpm_strerror(int rc);

/* Item's physical address and size. */
int smem_item(const struct rpm_bus *b, unsigned item, uint32_t *phys, uint32_t *size);

/* Locate a channel by name and edge. */
int smd_find(const struct rpm_bus *b, const char *name, unsigned edge, struct smd_chan *c);

uint32_t smd_get(const struct rpm_bus *b, const struct smd_chan *c, int rx, enum smd_field f);
void smd_set(const struct rpm_bus *b, const struct smd_chan *c, int rx, enum smd_field f, uint32_t v);

/* Reset our side and handshake to OPENED with the remote (timeout_ms per step). */
int smd_open(const struct rpm_bus *b, const struct smd_chan *c, unsigned timeout_ms);

/* One packet; len a multiple of 4. */
int smd_send(const struct rpm_bus *b, const struct smd_chan *c, const uint32_t *data, uint32_t len);

/* Wait for one packet; its length, or an error. Longer packets are consumed
 * and RPM_ERR_TOOBIG returned. */
int smd_recv(const struct rpm_bus *b, const struct smd_chan *c, uint32_t *buf, uint32_t max, unsigned timeout_ms);

/* An RPM request of n key/value pairs into out (RPM_REQ_WORDS(n) words); its length in bytes. */
#define RPM_REQ_WORDS(n) (7u + 4u * (n))
uint32_t rpm_build(uint32_t *out, uint32_t msg_id, uint32_t set, uint32_t type, uint32_t id, const uint32_t (*kv)[2],
                   unsigned n);

/* 0 if the reply acknowledges msg_id; RPM_ERR_REFUSED, RPM_ERR_REPLY. */
int rpm_reply(const uint32_t *pkt, uint32_t len, uint32_t msg_id);

/* Send a request and wait for its acknowledgement. */
int rpm_request(const struct rpm_bus *b, const struct smd_chan *c, uint32_t msg_id, uint32_t set, uint32_t type,
                uint32_t id, const uint32_t (*kv)[2], unsigned n);

#endif

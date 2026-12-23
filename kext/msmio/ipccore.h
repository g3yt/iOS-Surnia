/*
 * Messages to and from the modem, without a kernel or hardware dependency
 * (tests/host/test_ipccore.c): Qualcomm's IPC router (version 1 packets, over
 * the SMD channel "IPCRTR"), QMI messages in it, and the file service the
 * modem expects from us (rmtfs). After Linux's net/qrtr and qmi_encdec.c, and
 * linux-msm's rmtfs.
 */
#ifndef SURNIA_IPCCORE_H
#define SURNIA_IPCCORE_H

#include <stdint.h>

#define IPC_MAX      4096u              /* one packet, header included */
#define IPC_HDR      32u
#define IPC_US       1u                 /* our node number */
#define IPC_CTRL     0xfffffffeu        /* the control port */
#define IPC_SERVERS  64u

enum { IPC_DATA = 1, IPC_HELLO, IPC_BYE, IPC_NEW_SERVER, IPC_DEL_SERVER, IPC_DEL_CLIENT, IPC_RESUME_TX };

/* QMI services */
enum { QMI_DMS = 2, QMI_NAS = 3, QMI_UIM = 11, QMI_RMTFS = 14, QMI_LOC = 16 };
enum { QMI_REQUEST = 0, QMI_RESPONSE = 2, QMI_INDICATION = 4 };

#define PORT_RMTFS   0x4001u
#define PORT_CLIENT  0x4002u            /* our own questions */

/* The four files the modem keeps its settings in. */
#define FS_FILES   4u
#define FS_SECTOR  512u

struct ipc_server { uint32_t service, instance, node, port; };

struct ipc {
    /* One whole packet out (len a multiple of 4). 0 or an error. */
    int (*send)(void *ctx, const uint8_t *pkt, uint32_t len);
    /* n sectors between a file and the shared memory at a physical address,
     * already checked against shm. 0 or an error. */
    int (*fs_io)(void *ctx, unsigned file, int write, uint32_t sector, uint32_t phys, uint32_t n);
    int (*fs_open)(void *ctx, unsigned file);
    /* An answer or indication for PORT_CLIENT: tlv is the message's payload. */
    void (*answer)(void *ctx, uint32_t service, unsigned kind, unsigned msg, unsigned txn, const uint8_t *tlv, uint32_t len);
    void *ctx;
    uint32_t shm, shm_size;

    uint32_t modem;                     /* its node number, once it said hello */
    int hello;
    unsigned nservers;
    struct ipc_server server[IPC_SERVERS];
    uint8_t opened;                     /* bit per file */
    uint32_t fs_reads, fs_writes, fs_errors, bad;
    uint16_t txn;
    uint8_t out[1024];
};

extern const char *const fs_name[FS_FILES];     /* the partitions' names */

/* A packet from the channel. Changes ip, sends what it calls for. */
void ipc_input(struct ipc *ip, const uint8_t *pkt, uint32_t len);
const struct ipc_server *ipc_find(const struct ipc *ip, uint32_t service);

/* A QMI request to a service: tlv is the finished payload. The transaction number, or 0. */
unsigned qmi_ask(struct ipc *ip, uint32_t service, unsigned msg, const uint8_t *tlv, uint32_t len);
/* One field of a payload, or 0. */
const uint8_t *qmi_tlv(const uint8_t *p, uint32_t len, unsigned type, uint32_t *vlen);
uint32_t qmi_put(uint8_t *p, uint32_t at, unsigned type, const void *v, uint32_t len);
/* The result field: 0 success, else the error number; -1 without one. */
int qmi_result(const uint8_t *p, uint32_t len);

#endif

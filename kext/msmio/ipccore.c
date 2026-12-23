/* The modem's messages: see ipccore.h. */
#include "ipccore.h"

const char *const fs_name[FS_FILES] = { "modemst1", "modemst2", "fsc", "fsg" };
static const char *const fs_path[FS_FILES] = { "/boot/modem_fs1", "/boot/modem_fs2", "/boot/modem_fsc", "/boot/modem_fsg" };

static uint32_t g16(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8; }
static uint32_t g32(const uint8_t *p) { return g16(p) | g16(p + 2) << 16; }
static void p16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void p32(uint8_t *p, uint32_t v) { p16(p, v); p16(p + 2, v >> 16); }

/* The payload is already at out + IPC_HDR. */
static int packet(struct ipc *ip, uint32_t type, uint32_t from, uint32_t node, uint32_t port, uint32_t len)
{
    uint8_t *h = ip->out;
    uint32_t whole = (len + 3u) & ~3u;
    for (uint32_t i = len; i < whole; i++)
        h[IPC_HDR + i] = 0;
    p32(h, 1);
    p32(h + 4, type);
    p32(h + 8, IPC_US);
    p32(h + 12, from);
    p32(h + 16, 0);
    p32(h + 20, len);
    p32(h + 24, node);
    p32(h + 28, port);
    return ip->send(ip->ctx, h, IPC_HDR + whole);
}

static void control(struct ipc *ip, uint32_t cmd, uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{
    uint8_t *p = ip->out + IPC_HDR;
    p32(p, cmd);
    p32(p + 4, a);
    p32(p + 8, b);
    p32(p + 12, c);
    p32(p + 16, d);
    packet(ip, cmd, IPC_CTRL, ip->modem, IPC_CTRL, 20);
}

const uint8_t *qmi_tlv(const uint8_t *p, uint32_t len, unsigned type, uint32_t *vlen)
{
    for (uint32_t o = 0; len - o >= 3u && o < len;) {
        uint32_t n = g16(p + o + 1);
        if (n > len - o - 3u)
            return 0;
        if (p[o] == type) {
            *vlen = n;
            return p + o + 3;
        }
        o += 3u + n;
    }
    return 0;
}

uint32_t qmi_put(uint8_t *p, uint32_t at, unsigned type, const void *v, uint32_t len)
{
    p[at] = (uint8_t)type;
    p16(p + at + 1, len);
    for (uint32_t i = 0; i < len; i++)
        p[at + 3 + i] = ((const uint8_t *)v)[i];
    return at + 3 + len;
}

int qmi_result(const uint8_t *p, uint32_t len)
{
    uint32_t n;
    const uint8_t *v = qmi_tlv(p, len, 2, &n);
    if (!v || n < 4u)
        return -1;
    return g16(v) ? (int)(g16(v + 2) ? g16(v + 2) : 0xffffu) : 0;
}

static int qmi_send(struct ipc *ip, unsigned kind, unsigned txn, unsigned msg, uint32_t from, uint32_t node,
                    uint32_t port, uint32_t tlv_len)
{
    uint8_t *q = ip->out + IPC_HDR;
    q[0] = (uint8_t)kind;
    p16(q + 1, txn);
    p16(q + 3, msg);
    p16(q + 5, tlv_len);
    return packet(ip, IPC_DATA, from, node, port, 7u + tlv_len);
}

const struct ipc_server *ipc_find(const struct ipc *ip, uint32_t service)
{
    for (unsigned i = 0; i < ip->nservers; i++)
        if (ip->server[i].service == service)
            return &ip->server[i];
    return 0;
}

unsigned qmi_ask(struct ipc *ip, uint32_t service, unsigned msg, const uint8_t *tlv, uint32_t len)
{
    const struct ipc_server *s = ipc_find(ip, service);
    if (!s || len > sizeof ip->out - IPC_HDR - 7u - 3u)
        return 0;
    if (!++ip->txn)
        ip->txn = 1;
    for (uint32_t i = 0; i < len; i++)
        ip->out[IPC_HDR + 7u + i] = tlv[i];
    return qmi_send(ip, QMI_REQUEST, ip->txn, msg, PORT_CLIENT, s->node, s->port, len) ? 0 : ip->txn;
}

/* ---- the file service ---- */

enum { FS_OPEN = 1, FS_CLOSE, FS_IOVEC, FS_ALLOC, FS_DEV_ERROR };
enum { ERR_INTERNAL = 1, ERR_MALFORMED = 2 };

static int fs_open(struct ipc *ip, const uint8_t *v, uint32_t n)
{
    for (unsigned f = 0; f < FS_FILES; f++) {
        uint32_t i = 0;
        while (i < n && fs_path[f][i] && v[i] == (uint8_t)fs_path[f][i])
            i++;
        if (fs_path[f][i] || (i < n && v[i]))
            continue;
        if (!(ip->opened & 1u << f) && ip->fs_open(ip->ctx, f))
            return -1;
        ip->opened |= (uint8_t)(1u << f);
        return (int)f;
    }
    return -1;
}

static int fs_iovec(struct ipc *ip, uint32_t file, int write, const uint8_t *v, uint32_t n)
{
    if (!n || n - 1u != 12u * v[0])
        return ERR_MALFORMED;
    for (uint32_t i = 0; i < v[0]; i++) {
        const uint8_t *e = v + 1 + 12u * i;
        uint32_t sector = g32(e), phys = g32(e + 4), count = g32(e + 8);
        if (phys < ip->shm || phys - ip->shm > ip->shm_size || count > (ip->shm_size - (phys - ip->shm)) / FS_SECTOR ||
            ip->fs_io(ip->ctx, file, write, sector, phys, count)) {
            ip->fs_errors++;
            return ERR_INTERNAL;
        }
        *(write ? &ip->fs_writes : &ip->fs_reads) += count;
    }
    return 0;
}

static void fs_request(struct ipc *ip, uint32_t node, uint32_t port, unsigned txn, unsigned msg, const uint8_t *p, uint32_t len)
{
    uint32_t n = 0, caller = ~0u;
    int err = 0, file = -1;
    const uint8_t *v = qmi_tlv(p, len, 1, &n);
    if (msg == FS_OPEN) {
        if (!v)
            err = ERR_MALFORMED;
        else if ((file = fs_open(ip, v, n)) < 0)
            err = ERR_INTERNAL;
    } else if (!v || n != 4) {
        err = ERR_MALFORMED;
    } else {
        caller = g32(v);
        if (msg != FS_ALLOC && (caller >= FS_FILES || !(ip->opened & 1u << caller)))
            err = ERR_INTERNAL;
    }
    if (!err && msg == FS_CLOSE)
        ip->opened &= (uint8_t)~(1u << caller);
    if (!err && msg == FS_IOVEC) {
        uint32_t dn = 0, vn = 0;
        const uint8_t *dir = qmi_tlv(p, len, 2, &dn), *vec = qmi_tlv(p, len, 3, &vn);
        err = dir && dn == 1 && vec ? fs_iovec(ip, caller, dir[0] != 0, vec, vn) : ERR_MALFORMED;
    }
    if (!err && msg == FS_ALLOC && (!(v = qmi_tlv(p, len, 2, &n)) || n != 4 || g32(v) > ip->shm_size))
        err = ERR_INTERNAL;
    if (msg < FS_OPEN || msg > FS_DEV_ERROR)
        err = ERR_MALFORMED;

    uint8_t *t = ip->out + IPC_HDR + 7u, res[8] = { err != 0, 0, (uint8_t)err, 0 };
    uint32_t at = qmi_put(t, 0, 2, res, 4);
    if (!err && msg == FS_OPEN) {
        p32(res, (uint32_t)file);
        at = qmi_put(t, at, 0x10, res, 4);
    } else if (!err && msg == FS_ALLOC) {
        p32(res, ip->shm);
        p32(res + 4, 0);
        at = qmi_put(t, at, 0x10, res, 8);
    } else if (!err && msg == FS_DEV_ERROR) {
        res[0] = 0;
        at = qmi_put(t, at, 0x10, res, 1);
    }
    qmi_send(ip, QMI_RESPONSE, txn, msg, PORT_RMTFS, node, port, at);
}

/* ---- packets in ---- */

static void server_gone(struct ipc *ip, uint32_t node, uint32_t port)
{
    for (unsigned i = 0; i < ip->nservers;)
        if (ip->server[i].node == node && ip->server[i].port == port)
            ip->server[i] = ip->server[--ip->nservers];
        else
            i++;
}

void ipc_input(struct ipc *ip, const uint8_t *pkt, uint32_t len)
{
    uint32_t n;
    if (len < IPC_HDR || g32(pkt) != 1 || (n = g32(pkt + 20)) > len - IPC_HDR) {
        ip->bad++;
        return;
    }
    uint32_t type = g32(pkt + 4), node = g32(pkt + 8), port = g32(pkt + 12), to = g32(pkt + 28);
    const uint8_t *p = pkt + IPC_HDR;
    uint32_t confirm = g32(pkt + 16);

    if (type == IPC_HELLO) {
        ip->modem = node;
        ip->hello = 1;
        control(ip, IPC_HELLO, 0, 0, 0, 0);
        control(ip, IPC_NEW_SERVER, QMI_RMTFS, 1, IPC_US, PORT_RMTFS);
    } else if (type == IPC_NEW_SERVER && n >= 20) {
        struct ipc_server s = { g32(p + 4), g32(p + 8), g32(p + 12), g32(p + 16) };
        server_gone(ip, s.node, s.port);
        if (ip->nservers < IPC_SERVERS)
            ip->server[ip->nservers++] = s;
    } else if (type == IPC_DEL_SERVER && n >= 20) {
        server_gone(ip, g32(p + 12), g32(p + 16));
    } else if (type == IPC_BYE) {
        ip->hello = 0;
        ip->nservers = 0;
        ip->opened = 0;
    } else if (type == IPC_DATA) {
        uint32_t tl;
        if (n < 7 || (tl = g16(p + 5)) > n - 7u) {
            ip->bad++;
        } else if (to == PORT_RMTFS) {
            if (p[0] == QMI_REQUEST)
                fs_request(ip, node, port, g16(p + 1), g16(p + 3), p + 7, tl);
        } else if (to == PORT_CLIENT && ip->answer) {
            for (unsigned i = 0; i < ip->nservers; i++)
                if (ip->server[i].node == node && ip->server[i].port == port) {
                    ip->answer(ip->ctx, ip->server[i].service, p[0], g16(p + 3), g16(p + 1), p + 7, tl);
                    break;
                }
        }
        if (confirm) {                          /* it stops sending until told to go on */
            p32(ip->out + IPC_HDR, IPC_RESUME_TX);
            p32(ip->out + IPC_HDR + 4, IPC_US);
            p32(ip->out + IPC_HDR + 8, to);
            p32(ip->out + IPC_HDR + 12, 0);
            p32(ip->out + IPC_HDR + 16, 0);
            packet(ip, IPC_RESUME_TX, to, node, port, 20);
        }
    }
}

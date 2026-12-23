#include "lib.h"
#include "payload.h"

int payload_open(struct payload *p, const void *data, uint32_t avail)
{
    const uint8_t *b = (const uint8_t *)data;
    static const char magic[8] = { 'S', 'R', 'N', 'P', 'A', 'Y', 'L', '1' };

    p->base = 0;
    p->size = p->count = 0;
    if (!b || avail < PAYLOAD_HDR_SIZE)
        return PAYLOAD_EBOUNDS;
    for (int i = 0; i < 8; i++)
        if (b[i] != (uint8_t)magic[i])
            return PAYLOAD_EMAGIC;
    if (ld_le32(b + 8) != PAYLOAD_VERSION)
        return PAYLOAD_EVER;

    uint32_t count = ld_le32(b + 12);
    uint32_t total = ld_le32(b + 16);
    if (total > avail || count > 256 ||
        PAYLOAD_HDR_SIZE + count * PAYLOAD_ENT_SIZE > total)
        return PAYLOAD_EBOUNDS;
    if (crc32(0, b + PAYLOAD_HDR_SIZE, count * PAYLOAD_ENT_SIZE) != ld_le32(b + 20))
        return PAYLOAD_ECRC;

    p->base = b;
    p->size = total;
    p->count = count;
    return 0;
}

int payload_get(const struct payload *p, uint32_t idx, struct payload_entry *e)
{
    int rc = payload_entry_at(p, idx, e);
    if (!rc)
        e->crc_ok = crc32(0, e->data, e->size) == e->crc;
    return rc;
}

int payload_entry_at(const struct payload *p, uint32_t idx, struct payload_entry *e)
{
    if (!p->base || idx >= p->count)
        return PAYLOAD_EBOUNDS;
    const uint8_t *ent = p->base + PAYLOAD_HDR_SIZE + idx * PAYLOAD_ENT_SIZE;
    uint32_t off = ld_le32(ent + 32), size = ld_le32(ent + 36);

    if (off > p->size || size > p->size - off)
        return PAYLOAD_EBOUNDS;
    for (uint32_t i = 0; i < PAYLOAD_NAME_LEN; i++)
        e->name[i] = (char)ent[i];
    e->name[PAYLOAD_NAME_LEN] = '\0';
    e->data = p->base + off;
    e->size = size;
    e->flags = ld_le32(ent + 44);
    e->crc = ld_le32(ent + 40);
    e->crc_ok = -1;
    return 0;
}

int payload_lookup(const struct payload *p, const char *name, struct payload_entry *e)
{
    for (uint32_t i = 0; i < p->count; i++)
        if (!payload_entry_at(p, i, e) && !k_strcmp(e->name, name))
            return 0;
    return PAYLOAD_EBOUNDS;
}

int payload_find(const struct payload *p, const char *name, struct payload_entry *e)
{
    int rc = payload_lookup(p, name, e);
    if (rc)
        return rc;
    e->crc_ok = crc32(0, e->data, e->size) == e->crc;
    return e->crc_ok ? 0 : PAYLOAD_ECRC;
}

void config_defaults(struct shim_config *c)
{
    k_memset(c, 0, sizeof(*c));
    c->deadline_s = 600;
    c->vibrate = 1;
    c->prev_log_lines = 12;
    c->xnu = 1;
    c->xnu_wait_s = 5;
    c->video_display = 1;
    c->cpus = 1;
    c->watchdog_s = 0;   /* on surnia a bite stops the CPU instead of resetting (hardware run 3) */
    k_memcpy(c->bootargs, "-v", 3);
}

/* Decimal, or hex with a 0x prefix. Rejects anything that does not fit in 32 bits. */
static int parse_u32(const char *s, uint32_t n, uint32_t *out)
{
    uint32_t v = 0;
    if (n > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        if (n > 10)
            return -1;
        for (uint32_t i = 2; i < n; i++) {
            char ch = s[i];
            uint32_t d = ch >= '0' && ch <= '9' ? (uint32_t)(ch - '0')
                       : ch >= 'a' && ch <= 'f' ? (uint32_t)(ch - 'a' + 10)
                       : ch >= 'A' && ch <= 'F' ? (uint32_t)(ch - 'A' + 10) : 16u;
            if (d > 15)
                return -1;
            v = v << 4 | d;
        }
        *out = v;
        return 0;
    }
    if (!n)
        return -1;
    for (uint32_t i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9')
            return -1;
        uint32_t d = (uint32_t)(s[i] - '0');
        if (v > (0xFFFFFFFFu - d) / 10)
            return -1;
        v = v * 10 + d;
    }
    *out = v;
    return 0;
}

static int key_is(const char *k, uint32_t kn, const char *want)
{
    return k_strlen(want) == kn && !k_strncmp(k, want, kn);
}

int config_parse(struct shim_config *c, const char *text, uint32_t len)
{
    int unknown = 0;
    uint32_t i = 0;

    while (i < len) {
        uint32_t ls = i;
        while (i < len && text[i] != '\n')
            i++;
        uint32_t le = i++;
        for (uint32_t k = ls; k < le; k++)
            if (text[k] == '#') {
                le = k;
                break;
            }
        while (ls < le && (text[ls] == ' ' || text[ls] == '\t'))
            ls++;
        while (le > ls && (text[le - 1] == ' ' || text[le - 1] == '\t' || text[le - 1] == '\r'))
            le--;
        if (ls == le)
            continue;

        uint32_t eq = ls;
        while (eq < le && text[eq] != '=')
            eq++;
        if (eq == le) {
            unknown++;
            continue;
        }
        const char *k = text + ls, *v = text + eq + 1;
        uint32_t kn = eq - ls, vn = le - eq - 1;
        while (kn && (k[kn - 1] == ' ' || k[kn - 1] == '\t'))
            kn--;
        while (vn && (*v == ' ' || *v == '\t')) {
            v++;
            vn--;
        }
        if (key_is(k, kn, "bootargs")) {
            uint32_t n = vn < sizeof(c->bootargs) - 1 ? vn : (uint32_t)sizeof(c->bootargs) - 1;
            k_memcpy(c->bootargs, v, n);
            c->bootargs[n] = '\0';
            continue;
        }
        uint32_t val;
        if (parse_u32(v, vn, &val)) {
            unknown++;
            continue;
        }
        if (key_is(k, kn, "deadline"))
            c->deadline_s = val;
        else if (key_is(k, kn, "vibrate"))
            c->vibrate = val;
        else if (key_is(k, kn, "prev_log_lines"))
            c->prev_log_lines = val;
        else if (key_is(k, kn, "xnu"))
            c->xnu = val;
        else if (key_is(k, kn, "xnu_wait"))
            c->xnu_wait_s = val;
        else if (key_is(k, kn, "watchdog"))
            c->watchdog_s = val;
        else if (key_is(k, kn, "wdt_test"))
            c->wdt_test_s = val;
        else if (key_is(k, kn, "fill"))
            c->fill = val;
        else if (key_is(k, kn, "quiet"))
            c->quiet = val;
        else if (key_is(k, kn, "video_display"))
            c->video_display = val;
        else if (key_is(k, kn, "cpus"))
            c->cpus = val;
        else if (key_is(k, kn, "smp_kernel"))
            c->smp_kernel = val;
        else if (key_is(k, kn, "peek"))
            c->peek[0] = val;
        else if (key_is(k, kn, "peek2"))
            c->peek[1] = val;
        else if (key_is(k, kn, "peek3"))
            c->peek[2] = val;
        else if (key_is(k, kn, "peek4"))
            c->peek[3] = val;
        else
            unknown++;
    }
    return unknown;
}

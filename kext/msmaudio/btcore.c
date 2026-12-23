/* See btcore.h. */
#include "btcore.h"

uint32_t bt_byte(struct bt_in *in, uint8_t c)
{
    static const uint8_t head[5] = { 0, 4, 5, 4, 3 };   /* type byte and header */
    uint8_t *b = in->b;
    if (!in->have && (c < BT_CMD || c > BT_EVENT)) {
        in->bad++;
        return 0;
    }
    b[in->have++] = c;
    uint32_t h = head[b[0]];
    if (in->have < h)
        return 0;
    uint32_t len = h + (b[0] == BT_ACL ? (uint32_t)b[3] | (uint32_t)b[4] << 8 : b[h - 1]);
    if (len > BT_MAX) {
        in->bad++;
        in->have = 0;
        return 0;
    }
    if (in->have < len)
        return 0;
    in->have = 0;
    return len;
}

uint32_t bt_answer(const uint8_t *cmd, uint32_t len, uint8_t ev[8])
{
    if (len < 3 || cmd[1] >> 2 != 0x3f)
        return 0;
    ev[0] = BT_EVENT;
    ev[1] = 0x0e;           /* command complete */
    ev[2] = 4;
    ev[3] = 1;              /* one more command may come */
    ev[4] = cmd[0];
    ev[5] = cmd[1];
    ev[6] = 0;
    return 7;
}

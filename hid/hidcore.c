/* hidcore: see hidcore.h. No IOKit, no libc beyond what both builds have. */
#include "hidcore.h"

static float clamp01(float v)
{
    return v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v;
}

void hid_map(const struct hid_geom *g, uint32_t x, uint32_t y, uint32_t max_x, uint32_t max_y, float *fx,
             float *fy)
{
    *fx = clamp01(((float)g->crop_x + (float)x * (float)g->panel_w / (float)max_x) / (float)g->disp_w);
    *fy = clamp01((float)y / (float)max_y);
}

/* Run 68: x = max_x - 1 with z 45-58 just after power-up, while real taps
 * elsewhere read z 50-220; so only faint contacts within a column of
 * either side edge count as grip. */
int hid_is_grip(const struct mts_report *r, const struct mts_contact *c)
{
    return c->z < HID_GRIP_Z && ((uint32_t)c->x + 1u >= r->max_x || c->x <= 1u);
}

unsigned hid_touches(struct hid_state *st, const struct hid_geom *g, const struct mts_report *r,
                     struct hid_finger out[HID_SLOTS], uint32_t *hand_mask, int *touching)
{
    uint8_t seen[HID_SLOTS] = { 0 };
    unsigned n = 0;
    uint32_t any_mask = 0;
    *touching = 0;

    for (unsigned i = 0; i < r->n && i < MTS_MAX_CONTACTS && r->max_x && r->max_y; i++) {
        const struct mts_contact *c = &r->c[i];
        if (c->type != MTS_FINGER || c->slot >= HID_SLOTS || seen[c->slot] || hid_is_grip(r, c))
            continue;
        float x, y;
        hid_map(g, c->x, c->y, r->max_x, r->max_y, &x, &y);
        int was_down = st->slot[c->slot].down;
        uint32_t mask = !was_down ? HID_RANGE | HID_TOUCH | HID_IDENTITY | HID_POSITION
                      : (x != st->slot[c->slot].x || y != st->slot[c->slot].y) ? HID_POSITION : 0u;
        if (!was_down)
            st->slot[c->slot].moves = 0;
        else if (mask)
            st->slot[c->slot].moves++;
        st->slot[c->slot].down = 1;
        st->slot[c->slot].x = x;
        st->slot[c->slot].y = y;
        seen[c->slot] = 1;
        *touching = 1;
        any_mask |= mask;
        out[n++] = (struct hid_finger){
            .slot = c->slot, .touching = 1, .started = !was_down, .mask = mask, .x = x, .y = y,
            .pressure = (float)c->z / 255.0f, .radius = (float)(c->w + 1u) / 50.0f,
            .moves = st->slot[c->slot].moves,
        };
    }
    for (unsigned s = 0; s < HID_SLOTS; s++) {
        if (!st->slot[s].down || seen[s])
            continue;
        st->slot[s].down = 0;
        any_mask |= HID_RANGE | HID_TOUCH | HID_IDENTITY;
        out[n++] = (struct hid_finger){
            .slot = (uint8_t)s, .touching = 0, .started = 0, .mask = HID_RANGE | HID_TOUCH | HID_IDENTITY,
            .x = st->slot[s].x, .y = st->slot[s].y, .moves = st->slot[s].moves,
        };
    }
    *hand_mask = any_mask;
    return any_mask ? n : 0;
}

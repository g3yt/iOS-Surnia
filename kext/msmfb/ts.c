/*
 * MSMTouch: surnia's touchscreen, a Synaptics RMI4 ("DSX") controller at
 * I2C address 0x20 on BLSP1 QUP2 (stock DT synaptics_dsx_i2c@20 on
 * i2c@78b6000), powered from PM8916 L16, reset on GPIO 20, attention
 * (interrupt) on GPIO 21, both active low.
 *
 * Bring-up: L16 on (3.1 V), the BLSP1 AHB vote and QUP2's I2C core clock
 * (19.2 MHz XO), the bus pins to function 3, a reset pulse, then the RMI4
 * function table: F01 (device control) and the 2D sensor, F12 (register
 * descriptors) or the older F11. A kernel thread watches the attention
 * line and, when the controller pulls it low, reads F01's interrupt status
 * (which releases the line) and the finger data, and keeps the latest
 * contacts in the service (struct ts_state).
 *
 * The I2C controller (qup.c) runs polled; each message ends with a STOP:
 * RMI4 over I2C reads a register with a one-byte address write, then a
 * read.
 *
 * TODO, each with its next step:
 *  - A blocking read in the user client (tsuc.c) instead of the daemon
 *    polling it: IOLockSleepDeadline on the report sequence.
 *  - The attention line as an interrupt instead of polling it: TLMM
 *    GPIO 21 INTR_CFG (falling edge, route to the apps summary IRQ, GIC
 *    SPI 208) and an IOInterruptEventSource once the GIC interrupt
 *    controller hands out SPIs.
 *  - Suspend: F01 control 0 sleep mode when the display powers off.
 */
#include "hw.h"
#include "iomap.h"
#include "kern.h"
#include "msmfb.h"
#include "qup.h"
#include "sdcore.h"
#include "soc.h"
#include "tscore.h"
#include "tsuser.h"

#define LOG(fmt, ...) IOLog("msmts: " fmt "\n", ##__VA_ARGS__)

#define F01_CONFIGURED   0x80u   /* control 0: cleared by the controller on a reset */

struct ts_state {
    void *lock;
    struct qup bus;            /* BLSP1 QUP2 */
    int page;                  /* RMI page selected, -1: unknown */
    struct rmi_fn f01, f2d;    /* F01 and the 2D sensor (F11 or F12) */
    unsigned irq_bytes;        /* F01 interrupt status/enable registers */
    uint32_t irq_2d;           /* the 2D function's status bits */
    unsigned slots;            /* finger slots */
    unsigned data_len;         /* bytes read from the 2D data base per report */
    unsigned data1_off;        /* F12: data 1 (fingers) at this offset */
    uint16_t max_x, max_y;
    uint8_t data[160];
    /* latest report and buttons (under lock) */
    uint32_t seq;
    unsigned n;
    struct ts_contact c[TS_MAX_CONTACTS];
    uint8_t buttons;           /* MTS_BTN_* */
    uint8_t ready;             /* bring-up done: max_x/max_y valid */
    /* log pacing */
    uint32_t logged;
    /* the reports not yet read, oldest first (under lock): a tap's down and
     * up both reach the daemon even when they come between two of its reads */
    struct mts_report q[16];
    uint32_t qhead, qtail;
};

static void fill_report(struct ts_state *s, struct mts_report *r);

/* A new state: queued for the reader, who is woken. Lock held. */
static void push_report(struct ts_state *s)
{
    s->seq++;
    fill_report(s, &s->q[s->qhead++ % 16u]);
    if (s->qhead - s->qtail > 16u)
        s->qtail = s->qhead - 16u;     /* the oldest goes */
    IOLockWakeup(s->lock, &s->qhead, 0);
}

struct mts {
    vfn *vptr;
    uint8_t base[SIZEOF_IOSERVICE - sizeof(vfn *)];
    struct ts_state s;
};

static int qup_msg(struct ts_state *s, const uint8_t *w, unsigned wlen, uint8_t *r, unsigned rlen)
{
    return qup_xfer(&s->bus, SURNIA_TS_I2C_ADDR, w, wlen, r, rlen);
}

/* ---- RMI4 registers ---- */

static int rmi_page(struct ts_state *s, uint16_t addr)
{
    uint8_t page = (uint8_t)(addr >> 8);
    if (s->page == page)
        return 0;
    const uint8_t w[2] = { RMI_PAGE_SELECT, page };
    if (qup_msg(s, w, 2, 0, 0)) {
        s->page = -1;
        return -1;
    }
    s->page = page;
    return 0;
}

static int rmi_read(struct ts_state *s, uint16_t addr, uint8_t *buf, unsigned len)
{
    uint8_t a = (uint8_t)addr;
    if (rmi_page(s, addr) || qup_msg(s, &a, 1, 0, 0))
        return -1;
    return qup_msg(s, 0, 0, buf, len);
}

static int rmi_write(struct ts_state *s, uint16_t addr, uint8_t v)
{
    const uint8_t w[2] = { (uint8_t)addr, v };
    if (rmi_page(s, addr))
        return -1;
    return qup_msg(s, w, 2, 0, 0);
}

/* ---- power, clocks, pins ---- */

static int ts_ldo_on(void)
{
    const uint16_t base = PM8916_L16_BASE;
    const uint32_t want = 3100000u;
    uint8_t type = 0, sub = 0, en = 0, vset = 0;
    int rc = spmi_read(PM8916_SID_1, base + SPMI_REG_TYPE, &type);
    if (!rc)
        rc = spmi_read(PM8916_SID_1, base + SPMI_REG_SUBTYPE, &sub);
    if (!rc)
        rc = spmi_read(PM8916_SID_1, base + SPMI_REG_ENABLE, &en);
    if (!rc)
        rc = spmi_read(PM8916_SID_1, base + SPMI_REG_VOLTAGE_SET, &vset);
    if (rc) {
        LOG("L16: PMIC read failed (%s)", spmi_strerror(rc));
        return -1;
    }
    if (!sd_pldo_type_ok(type, sub)) {
        LOG("L16: unexpected regulator type %02x/%02x; not touching it", type, sub);
        return -1;
    }
    LOG("L16 (touch VDD): %s, %u uV", (en & 0x80u) ? "on" : "off", sd_pldo_uv(vset));
    if ((en & 0x80u) && sd_pldo_uv(vset) >= 2700000u && sd_pldo_uv(vset) <= 3300000u)
        return 0;
    int target = sd_pldo_vset(want);
    if (target < 0)
        return -1;
    if (vset != (uint8_t)target)
        rc = spmi_write(PM8916_SID_1, base + SPMI_REG_VOLTAGE_SET, (uint8_t)target);
    if (!rc && !(en & 0x80u))
        rc = spmi_write(PM8916_SID_1, base + SPMI_REG_ENABLE, (uint8_t)(en | 0x80u));
    if (rc == SPMI_ENOTOWNER) {
        /* Run 66: the RPM owns L16's SPMI channel. Ask it, as the stock
         * kernel does (rpm-regulator-ldoa16: resource ldoa, id 16); a load
         * of 10 mA is above its hpm-min-load (5 mA): high-power mode. */
        LOG("L16: owned by the RPM; asking it");
        if (rpm_ldo_on(16, want, 10))
            return -1;
        rc = 0;
    }
    if (rc) {
        LOG("L16: cannot set %u uV / enable (%s)", want, spmi_strerror(rc));
        return -1;
    }
    IOSleep(5);
    spmi_read(PM8916_SID_1, base + SPMI_REG_ENABLE, &en);
    spmi_read(PM8916_SID_1, base + SPMI_REG_VOLTAGE_SET, &vset);
    LOG("L16: now %s, %u uV", (en & 0x80u) ? "on" : "off", sd_pldo_uv(vset));
    return (en & 0x80u) ? 0 : -1;
}

#define GPIO_PULL_UP  3u
#define GPIO_OE       (1u << 9)

static void ts_pins(void)
{
    /* SDA/SCL: function 3, 2 mA, no pull (stock pmx_i2c_0 active) */
    msm_writel(SURNIA_TS_I2C_FUNC << 2, TLMM_GPIO_CFG(SURNIA_TS_SDA_GPIO));
    msm_writel(SURNIA_TS_I2C_FUNC << 2, TLMM_GPIO_CFG(SURNIA_TS_SCL_GPIO));
    /* attention: input, pull-up; reset: output, held low */
    msm_writel(GPIO_PULL_UP, TLMM_GPIO_CFG(SURNIA_TS_ATTN_GPIO));
    msm_writel(0, TLMM_GPIO_IN_OUT(SURNIA_TS_RESET_GPIO));
    msm_writel(GPIO_OE | GPIO_PULL_UP, TLMM_GPIO_CFG(SURNIA_TS_RESET_GPIO));
}

static int attn_low(void)
{
    return !(msm_readl(TLMM_GPIO_IN_OUT(SURNIA_TS_ATTN_GPIO)) & 1u);
}

/* ---- RMI4 discovery ---- */

static int ts_scan(struct ts_state *s)
{
    unsigned irq = 0;
    int have01 = 0, have2d = 0;
    for (unsigned page = 0; page < 8; page++) {
        unsigned found = 0;
        for (unsigned a = RMI_PDT_TOP; a >= RMI_PDT_BOTTOM + RMI_PDT_ENTRY_SIZE; a -= RMI_PDT_ENTRY_SIZE) {
            uint8_t e[RMI_PDT_ENTRY_SIZE];
            struct rmi_fn f;
            if (rmi_read(s, (uint16_t)(page << 8 | a), e, sizeof(e)))
                return -1;
            if (!rmi_pdt_entry(e, (uint8_t)page, &f))
                break;
            found++;
            f.irq_first = (uint8_t)irq;
            irq += f.irqs;
            LOG("F%02x v%u: query %03x control %03x data %03x, %u interrupts", f.fn, f.version,
                f.query, f.control, f.data, f.irqs);
            if (f.fn == 0x01 && !have01) {
                s->f01 = f;
                have01 = 1;
            } else if ((f.fn == 0x12 || f.fn == 0x11) && !have2d) {
                s->f2d = f;
                have2d = 1;
            }
        }
        if (!found)
            break;
    }
    s->irq_bytes = (irq + 7) / 8;
    if (!have01 || !have2d || !s->irq_bytes || s->irq_bytes > 4) {
        LOG("no F01 and 2D sensor (F11/F12) in the function table");
        return -1;
    }
    s->irq_2d = ((1u << s->f2d.irqs) - 1u) << s->f2d.irq_first;
    return 0;
}

/* Reads an F12 register descriptor whose size byte is at `addr`. */
static int f12_desc(struct ts_state *s, uint16_t addr, struct rmi_desc *d)
{
    uint8_t len, buf[36];
    if (rmi_read(s, addr, &len, 1) || len < 2 || len > sizeof(buf) ||
        rmi_read(s, (uint16_t)(addr + 1), buf, len) || rmi_desc_presence(buf, len, d))
        return -1;
    uint8_t st[64];
    if (d->struct_size > sizeof(st) || rmi_read(s, (uint16_t)(addr + 2), st, d->struct_size) ||
        rmi_desc_structure(st, d->struct_size, d))
        return -1;
    return 0;
}

static int ts_sensor(struct ts_state *s)
{
    const struct rmi_fn *f = &s->f2d;
    if (f->fn == 0x12) {
        struct rmi_desc ctrl, data;
        if (f12_desc(s, (uint16_t)(f->query + 4), &ctrl) || f12_desc(s, (uint16_t)(f->query + 7), &data)) {
            LOG("F12: cannot read the register descriptors");
            return -1;
        }
        int i8 = rmi_desc_index(&ctrl, 8), off1 = rmi_desc_offset(&data, 1);
        uint32_t size1 = rmi_desc_size(&data, 1);
        uint8_t c8[4];
        if (i8 < 0 || rmi_desc_size(&ctrl, 8) < 4 || rmi_read(s, (uint16_t)(f->control + i8), c8, 4) ||
            off1 < 0 || size1 < 8 || off1 + size1 > sizeof(s->data)) {
            LOG("F12: no sensor tuning (control 8) or finger data (data 1)");
            return -1;
        }
        s->max_x = (uint16_t)(c8[0] | c8[1] << 8);
        s->max_y = (uint16_t)(c8[2] | c8[3] << 8);
        s->data1_off = (unsigned)off1;
        s->slots = size1 / 8;
        s->data_len = (unsigned)off1 + size1;
    } else {
        uint8_t q1, c[4];
        if (rmi_read(s, (uint16_t)(f->query + 1), &q1, 1) ||
            rmi_read(s, (uint16_t)(f->control + 6), c, 4))
            return -1;
        s->slots = rmi_f11_fingers(q1);
        s->max_x = (uint16_t)(c[0] | (c[1] & 0xFu) << 8);
        s->max_y = (uint16_t)(c[2] | (c[3] & 0xFu) << 8);
        s->data1_off = 0;
        s->data_len = rmi_f11_size(s->slots);
        if (!s->slots || s->data_len > sizeof(s->data))
            return -1;
    }
    LOG("F%02x: %u finger slots, %u x %u", f->fn, s->slots, s->max_x + 1u, s->max_y + 1u);
    return 0;
}

/* F01: product id, mark configured, enable the 2D sensor's interrupts. */
static int ts_device(struct ts_state *s)
{
    uint8_t id[11] = { 0 }, st = 0, c0 = 0, en[4] = { 0 };
    rmi_read(s, (uint16_t)(s->f01.query + 11), id, 10);
    for (int i = 0; i < 10; i++)
        if (id[i] < 0x20u || id[i] > 0x7Eu)
            id[i] = 0;
    if (rmi_read(s, s->f01.data, &st, 1) || rmi_read(s, s->f01.control, &c0, 1))
        return -1;
    LOG("F01: product \"%s\", status %02x, control %02x", (char *)id, st, c0);
    if (rmi_write(s, s->f01.control, (uint8_t)(c0 | F01_CONFIGURED)))
        return -1;
    uint16_t ie = (uint16_t)(s->f01.control + 1);
    if (rmi_read(s, ie, en, s->irq_bytes))
        return -1;
    for (unsigned i = 0; i < s->irq_bytes; i++) {
        uint8_t want = (uint8_t)(en[i] | (s->irq_2d >> (8 * i)));
        if (want != en[i] && rmi_write(s, (uint16_t)(ie + i), want))
            return -1;
    }
    return 0;
}

static int ts_bringup(struct mts *t)
{
    struct ts_state *s = &t->s;
    ts_pins();
    s->bus = (struct qup){ "QUP2", BLSP1_QUP2_BASE, GCC_BLSP1_QUP2_I2C_CMD_RCGR, GCC_BLSP1_QUP2_I2C_CBCR, 0, 0, 0 };
    if (ts_ldo_on())
        return -1;
    IOSleep(10);
    msm_writel(2u, TLMM_GPIO_IN_OUT(SURNIA_TS_RESET_GPIO));   /* out of reset */
    IOSleep(200);
    if (qup_open(&s->bus))
        return -1;
    LOG("attention %s", attn_low() ? "low" : "high");
    s->page = -1;
    if (ts_scan(s) || ts_sensor(s) || ts_device(s))
        return -1;
    IORegistryEntry_setPropertyNum(t, "touch-function", s->f2d.fn, 32);
    IORegistryEntry_setPropertyNum(t, "touch-max-x", s->max_x, 32);
    IORegistryEntry_setPropertyNum(t, "touch-max-y", s->max_y, 32);
    IORegistryEntry_setPropertyNum(t, "touch-slots", s->slots, 32);
    return 0;
}

/* ---- reports ---- */

static void ts_log(struct ts_state *s, unsigned before)
{
    /* Contact count changes: the first 64, then every 256th, for the post-mortem log. */
    if (s->n == before || (s->logged >= 64 && (s->logged & 255u)))
        goto count;
    if (s->n)
        LOG("report %u: %u contact%s, first slot %u at %u,%u z %u", s->seq, s->n, s->n == 1 ? "" : "s",
            s->c[0].slot, s->c[0].x, s->c[0].y, s->c[0].z);
    else
        LOG("report %u: released", s->seq);
count:
    if (s->n != before)
        s->logged++;
}

static void ts_report(struct ts_state *s)
{
    uint8_t st[4];
    if (rmi_read(s, (uint16_t)(s->f01.data + 1), st, s->irq_bytes))
        return;
    uint32_t bits = 0;
    for (unsigned i = 0; i < s->irq_bytes; i++)
        bits |= (uint32_t)st[i] << (8 * i);
    if (bits & (1u << s->f01.irq_first)) {   /* F01 status: the controller reset or lost its configuration */
        uint8_t ds = 0;
        rmi_read(s, s->f01.data, &ds, 1);
        LOG("F01 status %02x (interrupts %x): configuring again", ds, bits);
        ts_device(s);
    }
    if (!(bits & s->irq_2d) || rmi_read(s, s->f2d.data, s->data, s->data_len))
        return;
    struct ts_contact c[TS_MAX_CONTACTS];
    unsigned n = s->f2d.fn == 0x12
        ? rmi_f12_contacts(s->data + s->data1_off, s->slots * 8u, c, TS_MAX_CONTACTS)
        : rmi_f11_contacts(s->data, s->slots, c, TS_MAX_CONTACTS);
    lck_mtx_lock(s->lock);
    unsigned before = s->n;
    for (unsigned i = 0; i < n; i++)
        s->c[i] = c[i];
    s->n = n;
    push_report(s);
    ts_log(s, before);
    lck_mtx_unlock(s->lock);
}

/* ---- buttons ---- */

/* Power and Volume Down are PMIC inputs (PON real-time status, a read the
 * SPMI arbiter allows); Volume Up is GPIO 107, active low (stock DT
 * gpio_keys/vol_up), set here as an input with a pull-up. */
static uint8_t read_buttons(void)
{
    uint8_t pon = 0, b = 0;
    if (!spmi_read(PM8916_SID_0, PON_RT_STS, &pon)) {
        if (pon & PON_KPDPWR_N_SET)
            b |= MTS_BTN_POWER;
        if (pon & PON_RESIN_N_SET)
            b |= MTS_BTN_VOLDN;
    }
    if (!(msm_readl(TLMM_GPIO_IN_OUT(SURNIA_GPIO_VOL_UP)) & 1u))
        b |= MTS_BTN_VOLUP;
    return b;
}

static void poll_buttons(struct ts_state *s)
{
    uint8_t b = read_buttons();
    if (b == s->buttons)
        return;
    lck_mtx_lock(s->lock);
    LOG("buttons %02x -> %02x", s->buttons, b);
    s->buttons = b;
    push_report(s);
    lck_mtx_unlock(s->lock);
}

static void ts_thread(void *arg, int wait_result)
{
    struct mts *t = arg;
    struct ts_state *s = &t->s;
    msm_writel(3u, TLMM_GPIO_CFG(SURNIA_GPIO_VOL_UP));   /* input, function 0, pull-up */
    int touch = !ts_bringup(t);
    LOG("%s", touch ? "touchscreen ready" : "touchscreen not available; buttons only");
    if (touch) {
        lck_mtx_lock(s->lock);
        s->ready = 1;
        lck_mtx_unlock(s->lock);
    }
    /* Attention polled every 4 ms (2 ms after a report), buttons every 16 ms.
     * The attention interrupt would replace this polling: TODO at the top. */
    for (unsigned tick = 0;; tick++) {
        if (touch && attn_low()) {
            ts_report(s);
            IOSleep(2);
        } else {
            IOSleep(4);
        }
        if (!(tick & 3u))
            poll_buttons(s);
    }
}

/* The next report, in order, for the user client (tsuc.c): waits for one. */
void ts_copy_report(void *svc, struct mts_report *r)
{
    struct ts_state *s = &((struct mts *)svc)->s;
    lck_mtx_lock(s->lock);
    while (s->qtail == s->qhead)
        if (IOLockSleep(s->lock, &s->qhead, 1) != 0) {     /* interrupted */
            fill_report(s, r);
            lck_mtx_unlock(s->lock);
            return;
        }
    *r = s->q[s->qtail++ % 16u];
    r->pending = (uint8_t)(s->qhead - s->qtail);
    lck_mtx_unlock(s->lock);
}

static void fill_report(struct ts_state *s, struct mts_report *r)
{
    bzero(r, sizeof(*r));
    r->version = MTS_REPORT_VERSION;
    r->seq = s->seq;
    r->ready = s->ready;
    if (s->ready) {
        r->max_x = s->max_x;
        r->max_y = s->max_y;
    }
    r->buttons = s->buttons;
    r->n = (uint8_t)(s->n < MTS_MAX_CONTACTS ? s->n : MTS_MAX_CONTACTS);
    for (unsigned i = 0; i < r->n; i++) {
        r->c[i].slot = s->c[i].slot;
        r->c[i].type = s->c[i].type;
        r->c[i].z = s->c[i].z;
        r->c[i].w = s->c[i].w;
        r->c[i].x = s->c[i].x;
        r->c[i].y = s->c[i].y;
    }
}

/* ---- IOService ---- */

static int mts_start(struct mts *t, void *provider)
{
    if (!IOService_start(t, provider))
        return 0;
    t->s.lock = IOLockAlloc();
    void *thread = 0;
    if (!t->s.lock || kernel_thread_start(ts_thread, t, &thread) != 0) {
        LOG("cannot start");
        IOService_stop(t, provider);
        return 0;
    }
    thread_deallocate(thread);
    IOService_registerService(t, 0);
    bat_start(t);
    return 1;
}

static IOReturn mts_newUserClient(struct mts *t, task_t task, void *security, uint32_t type, void **handler)
{
    void *u = tsuc_alloc();
    if (!u)
        return kIOReturnNoMemory;
    if (!VCALL(u, VT_INITWITHTASK3, int (*)(void *, task_t, void *, uint32_t))(u, task, security, type) ||
        !IOService_attach(u, t)) {
        os_release(u);
        return kIOReturnError;
    }
    if (!VCALL(u, VT_START, int (*)(void *, void *))(u, t)) {
        IOService_detach(u, t);
        os_release(u);
        return kIOReturnError;
    }
    *handler = u;
    return kIOReturnSuccess;
}

static struct { vfn *vptr; uint32_t fields[5]; } mts_meta;
static vfn mts_meta_vt[VT_META_SLOTS];
static vfn *mts_vt;   /* VT_IOSERVICE_SLOTS slots, kmod_vt_alloc */

static const void *mts_getMetaClass(const void *self) { return &mts_meta; }

static struct mts *mts_d1(struct mts *t)
{
    IOService_dtor(t);
    return t;
}

static void mts_d0(struct mts *t)
{
    IOService_dtor(t);
    OSObject_delete(t, sizeof(*t));
}

static void mts_free(struct mts *t)
{
    /* Reached only when start failed: a started thread keeps the service. */
    if (t->s.lock)
        IOLockFree(t->s.lock);
    IOService_free(t);
}

static void *mts_alloc(const void *meta)
{
    struct mts *t = OSObject_new(sizeof(*t));
    if (!t)
        return 0;
    bzero(t, sizeof(*t));
    IOService_ctor(t, &mts_meta);
    t->vptr = mts_vt;
    OSMetaClass_instanceConstructed(&mts_meta);
    return t;
}

void ts_meta_init(void)
{
    vfn *base = VT_SLOTS(IOService_vtable);
    mts_vt = kmod_vt_alloc(VT_IOSERVICE_SLOTS);
    for (int i = 0; i < VT_IOSERVICE_SLOTS; i++)
        mts_vt[i] = base[i];
    mts_vt[VT_D1] = (vfn)mts_d1;
    mts_vt[VT_D0] = (vfn)mts_d0;
    mts_vt[VT_GETMETACLASS] = (vfn)mts_getMetaClass;
    mts_vt[VT_FREE] = (vfn)mts_free;
    mts_vt[VT_START] = (vfn)mts_start;
    mts_vt[VT_NEWUSERCLIENT4] = (vfn)mts_newUserClient;

    vfn *mvt = VT_SLOTS(OSMetaClass_vtable);
    for (int i = 0; i < VT_META_SLOTS; i++)
        mts_meta_vt[i] = mvt[i];
    mts_meta_vt[VT_META_ALLOC] = (vfn)mts_alloc;
    OSMetaClass_ctor(&mts_meta, "MSMTouch", IOService_gMetaClass, sizeof(struct mts));
    mts_meta.vptr = mts_meta_vt;
}

void ts_meta_fini(void)
{
    OSMetaClass_dtor(&mts_meta);
}

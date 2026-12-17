/*
 * Host tests for kext/msmfb/tscore.c: RMI4 PDT entries, F12 register
 * descriptors and contact decoding for the touchscreen driver.
 */
#include <stdio.h>
#include <string.h>

#include "tscore.h"

static int checks, failures;

#define EQ(a, b)                                                                     \
    do {                                                                             \
        long long a_ = (long long)(a), b_ = (long long)(b);                          \
        checks++;                                                                    \
        if (a_ != b_) {                                                              \
            failures++;                                                              \
            fprintf(stderr, "%s:%d: %s = %lld, expected %lld\n", __FILE__, __LINE__, #a, a_, b_); \
        }                                                                            \
    } while (0)

static void test_pdt(void)
{
    struct rmi_fn f;
    const uint8_t f12[6] = { 0x10, 0x20, 0x30, 0x06, (1u << 5) | 2u, 0x12 };
    EQ(rmi_pdt_entry(f12, 0, &f), 1);
    EQ(f.fn, 0x12);
    EQ(f.query, 0x10);
    EQ(f.command, 0x20);
    EQ(f.control, 0x30);
    EQ(f.data, 0x06);
    EQ(f.irqs, 2);
    EQ(f.version, 1);
    const uint8_t f54[6] = { 0x01, 0x02, 0x03, 0x04, 1, 0x54 };
    EQ(rmi_pdt_entry(f54, 1, &f), 1);
    EQ(f.query, 0x101);
    EQ(f.data, 0x104);
    const uint8_t end[6] = { 0, 0, 0, 0, 0, 0 };
    EQ(rmi_pdt_entry(end, 0, &f), 0);
    const uint8_t blank[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    EQ(rmi_pdt_entry(blank, 0, &f), 0);
}

static void test_desc(void)
{
    struct rmi_desc d;
    /* Data descriptor: structure 7 bytes; registers 0, 1, 2 present. */
    const uint8_t pres[2] = { 7, 0x07 };
    EQ(rmi_desc_presence(pres, sizeof(pres), &d), 0);
    EQ(d.struct_size, 7);
    EQ(d.n, 3);
    /* data 0: 1 byte; data 1: 80 bytes, 10 subpackets (7 + 3); data 2: 2 bytes. */
    const uint8_t st[7] = { 1, 0x01, 80, 0xFF, 0x07, 2, 0x01 };
    EQ(rmi_desc_structure(st, sizeof(st), &d), 0);
    EQ(rmi_desc_size(&d, 1), 80);
    EQ(d.r[1].subpackets, 10);
    EQ(rmi_desc_index(&d, 2), 2);
    EQ(rmi_desc_offset(&d, 0), 0);
    EQ(rmi_desc_offset(&d, 1), 1);
    EQ(rmi_desc_offset(&d, 2), 81);
    EQ(rmi_desc_index(&d, 5), -1);
    EQ(rmi_desc_offset(&d, 5), -1);
    EQ(rmi_desc_size(&d, 5), 0);
    /* Truncated structure. */
    EQ(rmi_desc_structure(st, 4, &d), -1);

    /* Long form: struct size in bytes 1-2; registers 8 and 15 present
     * (control 8 is F12's sensor tuning: max x/y). */
    const uint8_t pres2[5] = { 0, 0x10, 0x00, 0x00, 0x81 };
    EQ(rmi_desc_presence(pres2, sizeof(pres2), &d), 0);
    EQ(d.struct_size, 16);
    EQ(d.n, 2);
    EQ(d.r[0].reg, 8);
    EQ(d.r[1].reg, 15);
    EQ(rmi_desc_index(&d, 15), 1);
    /* 16-bit and 32-bit sizes. */
    const uint8_t st2[] = { 0, 0x00, 0x01, 0x01, 0, 0, 0, 0x10, 0, 0, 0, 0x00 };
    EQ(rmi_desc_structure(st2, sizeof(st2), &d), 0);
    EQ(d.r[0].size, 256);
    EQ(d.r[1].size, 16);
    EQ(rmi_desc_offset(&d, 15), 256);

    const uint8_t bad[1] = { 3 };
    EQ(rmi_desc_presence(bad, 1, &d), -1);
}

static void test_f12(void)
{
    uint8_t d1[80];
    memset(d1, 0, sizeof(d1));
    /* slot 0: finger at (1000, 1800); slot 3: palm; slot 4: hovering (ignored). */
    const uint8_t a[8] = { 0x01, 0xE8, 0x03, 0x08, 0x07, 40, 5, 9 };
    const uint8_t b[8] = { 0x03, 0x10, 0x00, 0x20, 0x00, 200, 15, 15 };
    const uint8_t c[8] = { 0x05, 0x10, 0x00, 0x20, 0x00, 0, 0, 0 };
    memcpy(d1, a, 8);
    memcpy(d1 + 24, b, 8);
    memcpy(d1 + 32, c, 8);
    struct ts_contact t[TS_MAX_CONTACTS];
    EQ(rmi_f12_contacts(d1, sizeof(d1), t, TS_MAX_CONTACTS), 2);
    EQ(t[0].slot, 0);
    EQ(t[0].type, TS_FINGER);
    EQ(t[0].x, 1000);
    EQ(t[0].y, 1800);
    EQ(t[0].z, 40);
    EQ(t[0].w, 9);
    EQ(t[1].slot, 3);
    EQ(t[1].type, TS_PALM);
    /* max limits the output; a partial last slot is ignored. */
    EQ(rmi_f12_contacts(d1, sizeof(d1), t, 1), 1);
    EQ(rmi_f12_contacts(d1, 7, t, TS_MAX_CONTACTS), 0);
}

static void test_f11(void)
{
    EQ(rmi_f11_fingers(0x04), 5);
    EQ(rmi_f11_fingers(0x05), 10);
    EQ(rmi_f11_fingers(0x00), 1);
    EQ(rmi_f11_fingers(0x07), 0);
    EQ(rmi_f11_size(5), 2 + 25);
    EQ(rmi_f11_size(10), 3 + 50);
    uint8_t d[27];
    memset(d, 0, sizeof(d));
    /* Finger 1 present (status 1), finger 4 inaccurate (2); finger 1 at (0x3E8, 0x708). */
    d[0] = 1u << 2;
    d[1] = 2u;
    const uint8_t f1[5] = { 0x3E, 0x70, 0x88, 0x52, 77 };
    memcpy(d + 2 + 5, f1, 5);
    struct ts_contact t[TS_MAX_CONTACTS];
    EQ(rmi_f11_contacts(d, 5, t, TS_MAX_CONTACTS), 2);
    EQ(t[0].slot, 1);
    EQ(t[0].x, 0x3E8);
    EQ(t[0].y, 0x708);
    EQ(t[0].w, 5);
    EQ(t[0].z, 77);
    EQ(t[1].slot, 4);
}

int main(void)
{
    test_pdt();
    test_desc();
    test_f12();
    test_f11();
    printf("test_tscore: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}

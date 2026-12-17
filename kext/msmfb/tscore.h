/*
 * Synaptics RMI4 protocol parsing for the touchscreen driver (ts.c): the
 * hardware-free half, built for the host tests too (tests/host/test_tscore.c).
 *
 * RMI4 (Synaptics "DSX" firmware) exposes numbered functions through a
 * Page Description Table: F01 device control, F11 or F12 the 2D sensor,
 * F34 flash, F54 diagnostics. Register addresses are 16-bit: page << 8 |
 * offset, with the page selected by writing register 0xFF.
 *
 * F12 describes its own register layout: for its query, control and data
 * registers it has a "register descriptor" (presence bitmap + structure:
 * each present register's size and subpacket map). A present register's
 * address is the function's base plus its index among the present
 * registers; a block read from the data base returns the data registers'
 * bytes in order. Layout as in mainline drivers/input/rmi4/rmi_driver.c
 * (rmi_read_register_desc) and rmi_f12.c.
 */
#ifndef MSMFB_TSCORE_H
#define MSMFB_TSCORE_H

#include <stdint.h>

#define RMI_PAGE_SELECT     0xFFu
#define RMI_PDT_TOP         0xE9u   /* first PDT entry of a page, entries 6 bytes apart downwards */
#define RMI_PDT_BOTTOM      0x05u
#define RMI_PDT_ENTRY_SIZE  6u

struct rmi_fn {
    uint8_t fn;          /* function number (0x01, 0x11, 0x12, ...) */
    uint8_t version;
    uint8_t irqs;        /* interrupt sources of this function */
    uint8_t irq_first;   /* bit number of its first source in F01's status/enable registers */
    uint16_t query, command, control, data;   /* page-qualified addresses */
};

/* Decodes a PDT entry read at `page`. 1: a function; 0: the end of the
 * page's table (function 0 or 0xFF: empty flash). */
int rmi_pdt_entry(const uint8_t e[RMI_PDT_ENTRY_SIZE], uint8_t page, struct rmi_fn *f);

/* An F12 register descriptor. */
#define RMI_DESC_REGS 32
struct rmi_desc {
    uint16_t struct_size;
    uint8_t n;
    struct {
        uint8_t reg;          /* register number */
        uint32_t size;        /* bytes */
        uint8_t subpackets;   /* subpackets present (fingers, for data 1) */
    } r[RMI_DESC_REGS];
};

/* From the presence register (its `len` bytes, len = the size byte read
 * first): the structure size and the present register numbers. 0 or -1. */
int rmi_desc_presence(const uint8_t *p, unsigned len, struct rmi_desc *d);
/* From the structure bytes (d->struct_size of them): each present
 * register's size and subpacket count. 0 or -1. */
int rmi_desc_structure(const uint8_t *s, unsigned len, struct rmi_desc *d);
/* Index of register `reg` among the present ones (its address offset from
 * the function's base), or -1 if absent. */
int rmi_desc_index(const struct rmi_desc *d, uint8_t reg);
/* Byte offset of register `reg` in a block read from the base (the sizes
 * of the present registers before it), or -1 if absent. */
int rmi_desc_offset(const struct rmi_desc *d, uint8_t reg);
/* Size of register `reg`, 0 if absent. */
uint32_t rmi_desc_size(const struct rmi_desc *d, uint8_t reg);

/* One contact. */
enum { TS_NONE = 0, TS_FINGER = 1, TS_STYLUS = 2, TS_PALM = 3, TS_OTHER = 4 };
#define TS_MAX_CONTACTS 10
struct ts_contact {
    uint8_t slot;        /* the controller's finger index: stable while the contact lasts */
    uint8_t type;        /* TS_* */
    uint16_t x, y;       /* sensor units, 0..max */
    uint8_t z, w;        /* pressure, width */
};

/* F12 data 1: `size` bytes, 8 per finger slot (object type, x lo/hi, y
 * lo/hi, z, wx, wy). Returns the contacts (type != none) written to out. */
unsigned rmi_f12_contacts(const uint8_t *d1, unsigned size, struct ts_contact *out, unsigned max);

/* F11 2D data for `fingers` slots: (fingers + 3) / 4 status bytes (2 bits
 * a finger: 1 or 2 = present), then 5 bytes a finger (X[11:4], Y[11:4],
 * Y[3:0] << 4 | X[3:0], Wy << 4 | Wx, Z). Size: rmi_f11_size(fingers). */
unsigned rmi_f11_size(unsigned fingers);
unsigned rmi_f11_contacts(const uint8_t *d, unsigned fingers, struct ts_contact *out, unsigned max);
/* F11 query 1 (per-sensor general): finger slots (1..5, or 10). */
unsigned rmi_f11_fingers(uint8_t query1);

#endif

/*
 * Bluetooth between iOS and the radio processor (docs/WIFI-PLAN.md): iOS
 * speaks H4 (a type byte, then the packet) on a byte stream; the processor takes
 * commands and data on channels of their own, without the byte. No kernel calls:
 * tests/host/test_btcore.c runs it on the Mac.
 */
#ifndef BTCORE_H
#define BTCORE_H
#include <stdint.h>

enum { BT_CMD = 1, BT_ACL = 2, BT_SCO = 3, BT_EVENT = 4 };
#define BT_MAX 2048u

struct bt_in { uint32_t have, bad; uint8_t b[BT_MAX]; };

/* One byte from iOS. The packet's length with its type byte once it is whole (it
 * is in b until the next call), else 0. A byte no packet starts with is counted and passed over. */
uint32_t bt_byte(struct bt_in *in, uint8_t c);

/* Commands for the 4S's Broadcom chip (group 0x3f) mean something else, or
 * nothing, to this one: answered here with "done". cmd without its type byte;
 * the event's length (in ev, with its type byte), or 0: pass it on. */
uint32_t bt_answer(const uint8_t *cmd, uint32_t len, uint8_t ev[8]);
#endif

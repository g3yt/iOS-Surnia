/* The modem, shared by the shim (shim/src/modem.c) and the kext. */
#ifndef SURNIA_MODEM_H
#define SURNIA_MODEM_H

#define MODEM_STARTED        0xbfffffb4u    /* SMP_MBOX_PHYS + 0xb4 */
#define MODEM_STARTED_MAGIC  0x314d444du    /* "MDM1" */

struct payload;
int modem_check(const struct payload *pl);
int modem_start(const struct payload *pl);

#endif

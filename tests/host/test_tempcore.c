/* Temperature sensor arithmetic (kext/msmio/tempcore.c) against numbers worked out by hand. */
#include "tempcore.h"
#include <stdio.h>
#define CHECK(x) do { if (!(x)) { printf("tempcore: line %d: %s\n", __LINE__, #x); return 1; } } while (0)
int main(void)
{
    struct temp_cal c;
    CHECK(temp_cal(0, 0, 0, &c) == 0);                                  /* no fuses: 500 at 30 degrees, 3.2 a degree */
    for (unsigned s = 0; s < 5; s++)
        CHECK(temp_deg(&c, s, 500) == 30 && temp_deg(&c, s, 788) == 120 && temp_deg(&c, s, 404) == 0 && temp_deg(&c, s, 388) == -5);
    /* two points: base 60 and 96; sensor n: +n at 30 degrees, +n+1 at 120 */
    uint32_t f0 = 60u | 0u << 7 | 1u << 12 | 1u << 17 | 2u << 22 | 2u << 27, f1 = 3u | 3u << 5 | 4u << 10 | 4u << 15 | 5u << 20 | 96u << 25;
    CHECK(temp_cal(f0, f1, 3u << 29, &c) == 3);
    for (unsigned s = 0; s < 5; s++) {
        CHECK(temp_deg(&c, s, (60 + s) * 8) == 30 && temp_deg(&c, s, (97 + s) * 8) == 120);
        CHECK(temp_deg(&c, s, (60 + s) * 8 + 148) == 75);
        CHECK(temp_deg(&c, s, 0xfffff800u | ((60 + s) * 8)) == 30);     /* only the low ten bits are the code */
    }
    CHECK(temp_cal(f0, f1, 2u << 29, &c) == 2 && temp_deg(&c, 4, 64 * 8) == 30 && temp_deg(&c, 4, 64 * 8 + 32) == 40);
    printf("tempcore: ok\n");
    return 0;
}

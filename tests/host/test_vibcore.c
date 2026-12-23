#include <stdio.h>
#include "vibcore.h"
static int checks, failures;
#define CHECK(x) do { checks++; if (!(x)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); } } while (0)
int main(void)
{
    struct vib_plan p = { .n = 0 };
    CHECK(!vib_moves(&p));
    vib_add(&p, 100, 0);
    CHECK(p.n == 0);
    vib_add(&p, 0, 5);
    CHECK(p.n == 1 && !vib_moves(&p));
    vib_add(&p, 500, 99999);
    CHECK(p.step[1].on == 100 && p.step[1].ms == 10000 && vib_moves(&p));
    for (int i = 0; i < 100; i++)
        vib_add(&p, 1, 1);
    CHECK(p.n == VIB_STEPS);
    CHECK(vib_level(100, 50) == 28 && vib_level(100, 400) == 18 && vib_level(900, 400) == 18 && vib_level(0, 1) == 12);
    for (uint32_t s = 0; s < 300; s++)
        for (uint32_t ms = 1; ms < 300; ms += 7)
            if (vib_level(s, ms) < 12 || vib_level(s, ms) > 28)
                CHECK(0);
    printf("vibcore: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}

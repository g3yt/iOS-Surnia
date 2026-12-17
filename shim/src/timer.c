#include "arch.h"
#include "hw.h"

static uint32_t freq_hz;

void timer_init(void)
{
    freq_hz = read_cntfrq();
    /* TZ programs CNTFRQ on msm8916; if it did not, the counter still runs at XO. */
    if (!freq_hz)
        freq_hz = 19200000u;
}

uint32_t timer_freq(void)
{
    return freq_hz;
}

uint64_t timer_us(void)
{
    return read_cntvct() * 1000000ull / freq_hz;
}

void udelay(uint32_t us)
{
    uint64_t end = read_cntvct() + (uint64_t)us * freq_hz / 1000000ull + 1;
    while (read_cntvct() < end)
        ;
}

void mdelay(uint32_t ms)
{
    while (ms--)
        udelay(1000);
}

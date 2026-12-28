/*
 * Tells when the kernel met a thread with a miscounted lock (patches/hooks/lvlfix.s,
 * docs/PANIC-LEVEL.md): it goes on instead of panicking, and this is the only trace.
 */
#include "kern.h"
#include "msmio.h"

#define LVL ((volatile uint32_t *)0x802d1e00u)          /* count, level, thread, its continuation */

static void lvl_thread(void *arg, int wait_result)
{
    for (uint32_t told = 0;; IOSleep(5000))
        if (LVL[0] != told) {
            told = LVL[0];
            IOLog("msmlvl: %u miscounted locks put right; the last: %d, thread %08x, continuation %08x\n", told, (int)LVL[1], LVL[2], LVL[3]);
        }
}

void lvl_start(void)
{
    void *th;
    if (kernel_thread_start(lvl_thread, 0, &th) == 0)
        thread_deallocate(th);
}

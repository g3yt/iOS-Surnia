/*
 * Test images only (make SNAPTEST=1, boot-arg snaptest=<ms between snapshots>): the kernel
 * snapshot of stack_snapshot (0x801c4b40: preflight, udf #254, done) over and over on
 * two cores, which left a thread with a miscounted lock (docs/PANIC-LEVEL.md).
 * Two counts are first made wrong on purpose, to see that lvlfix puts them right.
 */
#include "kern.h"
#include "msmio.h"
#ifdef SNAPTEST

#define LOG(...) do { char l_[220]; snprintf(l_, sizeof l_, "snap: " __VA_ARGS__); gpu_ramlog(l_); } while (0)
#define LVL         ((volatile uint32_t *)0x802d1e00u)
#define irqs        ((int (*)(int))0x80087a60u)                         /* ml_set_interrupts_enabled */
#define count_up    ((void (*)(void))0x80081780u)                       /* disable_preemption */
#define count_down  ((void (*)(void))0x80081680u)                       /* enable, without the look at what waits */
#define preflight   ((void (*)(int, void *, uint32_t, uint32_t, uint32_t))0x8000aafdu)

__attribute__((naked, noinline, target("thumb"))) static void trap254(void)
{
    __asm__ volatile(".short 0xdefe\n bx lr\n");         /* as in stack_snapshot2 */
}

static void load_thread(void *arg, int wait_result)
{
    const uint32_t k = (uint32_t)(uintptr_t)arg;
    for (;;) {
        IODelay(50 + 70 * k);
        IOSleep(1 + k);
    }
}

static void snap_thread(void *arg, int wait_result)
{
    const uint32_t gap = (uint32_t)(uintptr_t)arg, size = 0x40000;
    void *buf = IOMalloc(size), *th;
    IOSleep(3000);
    if (!buf)
        return;
    count_up();
    IOSleep(10);
    LOG("one too many: %u put right, level %d\n", LVL[0], (int)LVL[1]);
    count_down();
    IOSleep(10);
    LOG("one too few: %u put right, level %d\n", LVL[0], (int)LVL[1]);
    for (uint32_t k = 0; k < 4; k++)
        if (kernel_thread_start(load_thread, (void *)(uintptr_t)k, &th) == 0)
            thread_deallocate(th);
    uint32_t told = LVL[0], shots = 0;
    for (uint64_t next = mach_absolute_time() + 19200000u * 4;; IOSleep(gap)) {
        const int was = irqs(0);
        preflight(-1, buf, size, 2, 0);
        trap254();
        irqs(was);
        shots++;
        if (told != LVL[0]) {
            told = LVL[0];
            LOG("WRONG after %u snapshots: %u in all, level %d, thread %08x, continuation %08x\n", shots, told, (int)LVL[1], LVL[2], LVL[3]);
        }
        if (mach_absolute_time() > next) {
            next += 19200000u * 4;
            LOG("%u snapshots, %u wrong counters\n", shots, told);
        }
    }
}

void snaptest_start(void)
{
    uint32_t gap = 0;
    void *th;
    if (PE_parse_boot_argn("snaptest", &gap, sizeof gap) && kernel_thread_start(snap_thread, (void *)(uintptr_t)gap, &th) == 0)
        thread_deallocate(th);
}
#endif

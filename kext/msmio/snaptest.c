/*
 * Test images only (make SNAPTEST=1, boot-arg snaptest=<ms between snapshots>): the kernel
 * snapshot of stack_snapshot (0x801c4b40: preflight, udf #254, done) over and over on
 * two cores, which left a thread with a miscounted lock (docs/PANIC-LEVEL.md).
 */
#include "kern.h"
#include "msmio.h"
#ifdef SNAPTEST

#define LOG(...) do { char l_[220]; snprintf(l_, sizeof l_, "snap: " __VA_ARGS__); gpu_ramlog(l_); } while (0)
#define LVL         ((volatile uint32_t *)0x802d1e00u)
#define irqs        ((int (*)(int))0x80087a60u)                         /* ml_set_interrupts_enabled */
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

/* not_in_kdp (0x802d2530): 0 while a snapshot reads the kernel. The locks of pmap.c are then neither
 * taken nor given back, so no other core may run meanwhile. This looks whether one does. */
#define NOT_IN_KDP  (*(volatile uint32_t *)0x802d2530u)
#define SYNC        (*(volatile uint32_t *)0x80328f50u)     /* cores still to stop */
int cpu_number(void);
static volatile uint32_t snapping, looks, seen, stage;
static struct { uint32_t core, by, stage, t, stop, sig, on, sync, us; } saw[12];

static void spy_thread(void *arg, int wait_result)
{
    for (;;) {
        for (int i = 0; i < 4000; i++) {
            if (NOT_IN_KDP)
                continue;
            const int was = irqs(0);
            const uint64_t t0 = mach_absolute_time();
            const volatile uint32_t *cpu = *(const volatile uint32_t *volatile *)(uintptr_t)((uint32_t)(uintptr_t)current_thread() + 0x4d0);
            const uint32_t n = seen++;
            const uint32_t stop = cpu[0x124 / 4], sig = cpu[0x34 / 4], on = cpu[0x30 / 4], sync = SYNC, by = snapping, st = stage;
            while (!NOT_IN_KDP && mach_absolute_time() - t0 < 192000u)
                ;
            if (n < 12) {
                saw[n].core = (uint32_t)cpu_number();
                saw[n].by = by;
                saw[n].stage = st;
                saw[n].stop = stop;
                saw[n].sig = sig;
                saw[n].on = on;
                saw[n].sync = sync;
                saw[n].us = (uint32_t)(mach_absolute_time() - t0) * 5u / 96u;
            }
            irqs(was);
        }
        looks++;
        IOSleep(1);
    }
}

static void snap_thread(void *arg, int wait_result)
{
    const uint32_t gap = (uint32_t)(uintptr_t)arg, size = 0x40000;
    void *buf = IOMalloc(size), *th;
    IOSleep(3000);
    if (!buf)
        return;
    const uint32_t *t = (const uint32_t *)current_thread();
    LOG("flag %u, sync %u; core %d takes signals: %u, GIC enabled %08x pending %08x\n", NOT_IN_KDP, SYNC, cpu_number(),
        *(uint32_t *)(uintptr_t)(t[0x4d0 / 4] + 0x30), (*(uint32_t **)0x8033d950u)[0x100 / 4], (*(uint32_t **)0x8033d950u)[0x200 / 4]);
    for (uint32_t k = 0; k < 4; k++)
        if (kernel_thread_start(k < 2 ? spy_thread : load_thread, (void *)(uintptr_t)k, &th) == 0)
            thread_deallocate(th);
    uint32_t shots = 0, longest = 0, told = 0, told2 = LVL[0];
    for (uint64_t next = mach_absolute_time() + 19200000u * 2; shots < 6000 && seen < 40; IOSleep(gap)) {
        const int was = irqs(0);
        const uint64_t t0 = mach_absolute_time();
        snapping = 1u + (uint32_t)cpu_number();
        preflight(-1, buf, size, 2, 0);
        stage = 1;
        trap254();
        stage = 0;
        snapping = 0;
        const uint32_t us = (uint32_t)(mach_absolute_time() - t0) * 5u / 96u;
        irqs(was);
        longest = us > longest ? us : longest;
        shots++;
        for (; told < seen && told < 12; told++)
            LOG("RUNS: core %u while core %d snaps (stage %u): told to stop %u, signals %x, on %u, sync %d, for %u us; shot %u took %u us\n", saw[told].core,
                (int)saw[told].by - 1, saw[told].stage, saw[told].stop, saw[told].sig, saw[told].on, (int)saw[told].sync, saw[told].us, shots, us);
        if (told2 != LVL[0]) {
            told2 = LVL[0];
            LOG("WRONG after %u snapshots: %u in all, level %d, thread %08x, continuation %08x\n", shots, told2, (int)LVL[1], LVL[2], LVL[3]);
        }
        if (mach_absolute_time() > next) {
            next += 19200000u * 2;
            LOG("%u snapshots, longest %u us, a core ran on in %u, %u looks, %u wrong counters\n", shots, longest, seen, looks, told2);
        }
    }
    LOG("END: %u snapshots, longest %u us, a core ran on in %u, %u looks, %u wrong counters\n", shots, longest, seen, looks, LVL[0]);
}

void snaptest_start(void)
{
    uint32_t gap = 0;
    void *th;
    if (PE_parse_boot_argn("snaptest", &gap, sizeof gap) && kernel_thread_start(snap_thread, (void *)(uintptr_t)gap, &th) == 0)
        thread_deallocate(th);
}
#endif

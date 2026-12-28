# "thread_invoke: preemption_level 1": the phone stops while in use (found and fixed)

2026-12-27, `out/surnia-fast.img`, after 661 s, while a program from Cydia was open.

## Cause

Core 0 never got a signal (IPI) from core 1. Our `gic_init` switched on only the timer's interrupt on core 0
(GICD_ISENABLER0 = 0x00100000); `smp_cpuinit` switches on SGI 1 as well, but on core 0 it runs before the GIC is mapped. The
kernel's first signal to core 0 stayed pending for ever (`pend a0400002` in every tick record: bit 1), so its
"takes signals" word (cpu_data + 0x30) stayed 0 and cpu_signal refused all later ones.

A kernel snapshot (`stack_snapshot`: our surniamon, 25 every 45 s; iOS's crash reporter now and then) stops the other core by such a
signal and clears `not_in_kdp` (0x802d2530). While that is 0, pmap.c neither takes nor gives back its locks. When core 1 took
the snapshot, core 0 went on; in the middle of a pmap function it then skipped one half of a pair:

- lock taken, not given back: the counter one too many (the panic), or a lock held for ever ("spin lock timeout", seen in a test);
- lock not taken, but given back: the counter one too few (seen in tests).

Not the 1.2 GHz, and not the program that was open.

## Measured (`make SNAPTEST=1`, kext/msmio/snaptest.c: a thread looks whether its core runs during a snapshot)

| | Snapshots | A core ran on | Wrong counters |
|---|---|---|---|
| before | 2515 | 40 | 1 |
| with SGI 1 on core 0 | 6000 | 0 | 0 |

Earlier runs without that look: 1 wrong in 9560, 0 in 29172, and two hangs (one a "spin lock timeout" on the kernel
pmap's lock; the other left no reason).

## What was done

- `gic_init` enables SGI 1 too (patches/10B329-n94.kpatch, 0x80083350). It also lets core 1 wake core 0 for a thread at once
  instead of at core 0's next timer tick; the effect of that in iOS is not measured.
- surniamon takes no snapshots unless `/private/var/surnia-snapshots` exists on the card.
- `patches/hooks/lvlfix.s`: thread_invoke puts a wrong counter back to 0 and goes on, up to 64 times; then the panic
  comes as before. `kext/msmio/lvl.c` logs `msmlvl: N miscounted locks put right` (seen working in the "before" run). Now only a net:
  a line `msmlvl` in a log means there is something else.

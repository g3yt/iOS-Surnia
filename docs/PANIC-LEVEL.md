# "thread_invoke: preemption_level 1": the phone stops while in use

2026-12-27, `out/surnia-fast.img` (1.2 GHz), after 661 s, while a program from Cydia was open.

## What the logs say

- `panic(cpu 0 caller 0x8002497f): "thread_invoke: preemption_level 1, possible cause: blocking while holding a
  spinlock"`: a kernel thread (0xc0ae9990) went to sleep with one lock counted (thread + 0x4d4).
- Heat, storage, graphics and memory: nothing (52 degrees at most, no request open, 44402 pages free).
- The thread had 0 when it last went to sleep, or the same check had stopped the phone then. The flags of core 0's last tick
  show it came back with 1.
- In that same millisecond core 1 came out of `stack_snapshot`'s debugger trap (lr 0x801c4bcb). A snapshot stops
  the other core.
- By our own monitor's schedule (surniamon) it was the one asking: 25 snapshots every 45 s of the threads of backboardd, several more every two
  minutes and at each press of Volume Down. It dates from when iOS did not boot. The thread that asked was not identified by name.

## Tried on the phone without storage (`make SNAPTEST=1`, kext/msmio/snaptest.c)

| Run | Snapshots | Miscounts |
|---|---|---|
| 2 ms apart, light load, 1.2 GHz | 9560 | 1 (a program's thread, one too FEW), after 7071 |
| 1 ms apart, 8 threads, core 1 and 0 emptying their L1 at idle | 14840 | 0 |
| the same, not emptying it | 14332 | 0 |
| no snapshots, 24 s | 0 | 0 |

So it can happen without the program, the card or Wi-Fi. One event is too few to say how often, and whether it needs
snapshots at all is likely (both events) but not proven. **The cause itself is not found.** The kernel's own code counts
in pairs everywhere on these paths; one too many here and one too few there would fit a lost write.
The emptying of the first level by set and way at each idle (0x8007c4f8, 0x8007c5a0) was a suspect: no evidence for it.
Whether 1.2 GHz matters is not known either: both events were at 1.2 GHz, 998 MHz has not been tried in this test.
A further run (recording every interrupt) hung the phone.

## What was done

- surniamon takes no snapshots unless `/private/var/surnia-snapshots` exists on the card.
- `patches/hooks/lvlfix.s`: thread_invoke puts such a counter back to 0 and goes on, up to 64 times; then the panic
  comes as before. `kext/msmio/lvl.c` logs `msmlvl: N miscounted locks put right`. If a lock really was held, the next
  one to want it panics with "lock timeout" and its address. This treats the result, not the cause: look for `msmlvl` in each log.

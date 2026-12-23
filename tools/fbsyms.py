#!/usr/bin/env python3
"""fbsyms.py NM_OUTPUT NAME...: print NAME=ADDR for functions of the display
kext (kext/msmfb) that the audio kext calls by address (both are prelinked at
fixed addresses; see Makefile, AUDIO_FB_SYMS). Thumb functions get bit 0;
variables (sd_stats) do not."""
import sys

want = sys.argv[2:]
found = {}
for line in open(sys.argv[1]):
    f = line.split()
    if len(f) == 3 and f[2] in want and f[1] in "TtBD":
        found[f[2]] = int(f[0], 16) | (f[1] in "Tt")
missing = [n for n in want if n not in found]
if missing:
    sys.exit("fbsyms: not in the display kext: " + " ".join(missing))
print(" ".join("%s=0x%x" % (n, found[n]) for n in want))

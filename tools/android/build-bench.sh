#!/bin/bash
# out/bench-android: the GPU speed test for stock Android (gpu/test/bench_android.c).
#   adb push out/bench-android /data/local/tmp/ && adb shell /data/local/tmp/bench-android
set -eu
cd "$(dirname "$0")/../.."
ZIG=out/zig/current/zig T=out/bench-android.d
mkdir -p $T
CF="-target arm-linux-musleabi -mcpu=cortex_a7-soft_float -O2 -fPIC -fno-stack-protector -fno-sanitize=all -nostdlib -fno-unwind-tables -fno-asynchronous-unwind-tables"
$ZIG cc $CF -Wall -Werror -std=gnu11 -I out/mesa/mesa-25.0.7/include -c gpu/test/bench_android.c -o $T/bench.o
stub() { # NAME symbols on stdin
    sed 's/.*/void &(void) {}/' > $T/$1.c
    $ZIG cc $CF -w -fno-builtin -shared -Wl,-soname,$1.so $T/$1.c -o $T/$1.so
}
arm-none-eabi-nm -u $T/bench.o | awk '{print $2}' > $T/need.txt
grep '^gl' $T/need.txt | stub libGLESv2
grep '^egl' $T/need.txt | stub libEGL
grep -vE '^(gl|egl|_GLOBAL|__aeabi)' $T/need.txt | stub libc
$ZIG cc $CF -pie -Wl,-dynamic-linker,/system/bin/linker -Wl,-e,_start -Wl,--hash-style=sysv \
    $T/bench.o $T/libGLESv2.so $T/libEGL.so $T/libc.so -lcompiler_rt -o out/bench-android 2>$T/link.log ||
$ZIG cc $CF -pie -Wl,-dynamic-linker,/system/bin/linker -Wl,-e,_start -Wl,--hash-style=sysv \
    $T/bench.o $T/libGLESv2.so $T/libEGL.so $T/libc.so -rtlib=compiler-rt -o out/bench-android

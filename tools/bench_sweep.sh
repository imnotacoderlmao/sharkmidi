#!/bin/sh
# builds tools/bench_sweep.c, run from the despair directory:  sh tools/bench_sweep.sh [out]
#   ./bench_sweep -r 5 song.mid
# to compare two versions, build each in its own checkout
set -e
OUT=${1:-bench_sweep}
${CC:-gcc} -O3 -march=native -fno-math-errno -w -I. tools/bench_sweep.c misc/*.c parse/*.c third_party/conmidi_digit_formatter.c -o "$OUT" -lm -lpthread
echo built "./$OUT"

#!/bin/sh
# builds tools/check_simd.c, run from the despair directory:  sh tools/check_simd.sh [out]
#   ./check_simd [seconds] [seed]
# with the address and undefined behaviour checks:  SANITIZE=1 sh tools/check_simd.sh
set -e
OUT=${1:-check_simd}
FLAGS="-O3 -g"
if [ -n "$SANITIZE" ]; then FLAGS="-O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined"; fi
${CC:-gcc} $FLAGS -fno-math-errno -w -I. tools/check_simd.c parse/*.c third_party/conmidi_digit_formatter.c -o "$OUT" -lm -lpthread
echo built "$OUT"

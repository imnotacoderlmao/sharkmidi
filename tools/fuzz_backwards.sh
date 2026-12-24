#!/bin/sh
# builds tools/fuzz_backwards.c, run from the despair directory:  sh tools/fuzz_backwards.sh [out]
#   ./fuzz_backwards -t 60
# with the address and undefined behaviour checks (slower):  SANITIZE=1 sh tools/fuzz_backwards.sh
# with compressed events:  ZSTD=1 sh tools/fuzz_backwards.sh
set -e
OUT=${1:-fuzz_backwards}
FLAGS="-O2 -g"
LIBS="-lm -lpthread"
if [ -n "$SANITIZE" ]; then FLAGS="-O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined"; fi
if [ -n "$ZSTD" ]; then FLAGS="$FLAGS -DZSTD_EVENTS"; LIBS="$LIBS -lzstd"; fi
${CC:-gcc} $FLAGS -fno-math-errno -w -I. tools/fuzz_backwards.c parse/*.c third_party/conmidi_digit_formatter.c -o "$OUT" $LIBS
echo built "./$OUT"

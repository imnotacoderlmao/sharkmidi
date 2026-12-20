#!/bin/sh
# builds tools/bench_sweep.c, run from the despair directory:  sh tools/bench_sweep.sh [out]
#   ./bench_sweep -r 5 song.mid
#   dont_overlap_remove=true sh tools/bench_sweep.sh      (builds ./bench_sweep_dor with every note on kept)
# to compare two versions, build each in its own checkout
set -e
case "$(printf '%s' "${dont_overlap_remove:-false}" | tr '[:upper:]' '[:lower:]')" in
    true) DOR=-DDONT_OVERLAP_REMOVE; OUT=${1:-bench_sweep_dor} ;;
    *)    DOR=;                      OUT=${1:-bench_sweep} ;;
esac
${CC:-gcc} -O3 -fopenmp -march=native -fno-math-errno -w $DOR -I. tools/bench_sweep.c parse/*.c third_party/conmidi_digit_formatter.c -o "$OUT" -lm
echo built "./$OUT"

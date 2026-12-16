#!/bin/sh
# run from the despair directory:  sh tools/bench_sweep.sh [renderer.c [out]]
#   then ./bench_sweep [-r reps] [-c chunk_ticks] file.mid [more.mid ...]
# renderer.c (default render/renderer.c) is not changed: a copy with process_run_events renamed, so the variants can be
# swapped in, is put in tools/.bench. a second renderer.c can be built next to it to compare two versions, e.g.
#   sh tools/bench_sweep.sh render/renderer.c bench_new
#   sh tools/bench_sweep.sh /path/to/renderer.c.orig bench_orig
#   dont_overlap_remove=true sh tools/bench_sweep.sh      (builds ./bench_sweep_dor with every note on kept)
#   ./bench_orig -r 5 song.mid; ./bench_new -r 5 song.mid
# a renderer.c from before the Chan fold (it has kbTab) is detected and built with -DLEGACY_KBTAB
set -e
D=$(pwd)
SRC=${1:-render/renderer.c}
# dont_overlap_remove=true (like the Makefile): every note on is its own note, nothing is merged. the variants that
# hardcode the merging (split by status + inline close) are skipped then
case "$(printf '%s' "${dont_overlap_remove:-false}" | tr '[:upper:]' '[:lower:]')" in
    true) DOR=-DDONT_OVERLAP_REMOVE; OUT=${2:-bench_sweep_dor} ;;
    *)    DOR=;                      OUT=${2:-bench_sweep} ;;
esac
[ -f "$SRC" ] || { echo "no such file: $SRC" >&2; exit 1; }
mkdir -p tools/.bench
TMP=tools/.bench/renderer_$OUT.c
EXTRA=
grep -q 'kbTab' "$SRC" && EXTRA=-DLEGACY_KBTAB
sed -e 's/static int64_t process_run_events(/static int64_t process_run_events_orig(/' \
    -e 's/= process_run_events(/= runfn(/' \
    -e "s#\"\\.\\./#\"$D/#" -e "s#\"renderer.h\"#\"$D/render/renderer.h\"#" -e "s#\"shaders.h\"#\"$D/render/shaders.h\"#" \
    -e "s#\"stretch.h\"#\"$D/render/stretch.h\"#" \
    "$SRC" > "$TMP"
${CC:-gcc} ${BENCH_OPT:--O3} -fopenmp -march=native -fno-math-errno -w $EXTRA $DOR -DBENCH_RENDERER="\"$D/$TMP\"" -I. -Ithird_party/glad/include \
    tools/bench_sweep.c parse/parser.c parse/midistorage.c \
    third_party/conmidi_digit_formatter.c third_party/glad/src/glad.c -o "$OUT" -lm -ldl
echo built ./$OUT from $SRC ${EXTRA:+($EXTRA)} ${DOR:+($DOR)}

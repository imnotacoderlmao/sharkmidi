#!/bin/sh
# runs tools/check_threads.c in GenMC, run from the despair directory:  GENMC=(where it is) sh tools/check_threads.sh
# all cases at the same time, it takes some seconds. what a case finds is in the folder it says
#   KEEP=folder: leave the files there
GENMC=${GENMC:-genmc}
command -v "$GENMC" >/dev/null || { echo "genmc not found. https://github.com/MPI-SWS/genmc, then GENMC=.../genmc sh tools/check_threads.sh"; exit 2; }
P=playback/playback_thread.c
L=synth/sharksynth/live.h
D=${KEEP:-$(mktemp -d)}
mkdir -p "$D"

# the functions as they are in the sources. a line that must be there exactly once is asked for, so nothing goes missing unnoticed
one() { [ "$(grep -cF -- "$2" "$1")" = 1 ] || { echo "$1 has changed, this is not in there once: $2"; exit 2; }; grep -F -- "$2" "$1"; }
fn() { awk -v head="$2" 'index($0, head) == 1 { on = 1; n++ } on { print } on && /^}/ { on = 0 } END { if (n != 1) exit 1 }' "$1" || { echo "$1 has changed, there is no: $2" >&2; exit 2; }; }
{
    one $P 'static struct { _Atomic double time, tick, scale, end; } line;' && one $P 'static atomic_uint lineSeq;' && one $P 'static int lineMoved;' &&
    one $P 'static _Atomic int64_t unsent;' && one $P '#define PUT(to, v)' && one $P '#define GET(from)' &&
    fn $P 'static void line_put(' && fn $P 'double clock_visual(void)' && fn $P 'void clock_start(void)'
} > "$D/clock.raw" || { tail -1 "$D/clock.raw"; exit 2; }
sed 's/^    } while ((seq & 1).*/&\n    SAW_LINE;/' "$D/clock.raw" > "$D/clock.inc"
grep -q SAW_LINE "$D/clock.inc" || { echo "clock_visual has changed, its loop does not end as it did"; exit 2; }
{
    one $L 'typedef struct { double time; uint32_t message; _Atomic uint32_t turn; } LiveEvent;' && echo 'static struct {' && one $L '    LiveEvent* queue;' &&
    one $L '    _Atomic uint32_t written, taken;' && one $L '    _Atomic int running;' && echo '} live;' &&
    fn $L 'static void live_push(' && fn $L 'static void liveSend('
} > "$D/live.inc" || { tail -1 "$D/live.inc"; exit 2; }
{
    one $L 'for (const uint32_t end = i + LIVE_QUEUE; i != end; i++)' && echo '    {' && one $L 'const LiveEvent* e = &live.queue[i & (LIVE_QUEUE - 1)];' &&
    one $L 'if (atomic_load_explicit(&e->turn, memory_order_acquire) != i + 1 || e->time >= to) break;' && echo '        TAKE;' && echo '    }' &&
    one $L 'atomic_store_explicit(&live.taken, i, memory_order_release);'
} > "$D/take.inc" || { tail -1 "$D/take.inc"; exit 2; }
cp tools/check_threads.c "$D/"

run() # name, what it is about, flags
{
    name=$1; about=$2; shift 2
    timeout "${LIMIT:-100}" "$GENMC" --rc11 --unroll=5 --disable-estimation -- -ffp-contract=off -I"$D" "$@" "$D/check_threads.c" > "$D/$name.txt" 2>&1
    code=$?
    n=$(sed -n 's/.*complete executions explored: *//p' "$D/$name.txt")
    if [ $code = 0 ] && [ "${n:-0}" -gt 0 ]; then echo "right    $about ($n orders)"
    elif [ $code = 124 ]; then echo "too long $about"; touch "$D/bad"
    else echo "WRONG    $about: $(grep -m1 -iE 'error|violation|race|assert' "$D/$name.txt"), see $D/$name.txt"; touch "$D/bad"; fi
}
rm -f "$D/bad"
run clock "clock: the screen sees whole lines, never older than the last look at the clock" -DCLOCK &
run start "clock: the same while clock_start is at work" -DCLOCK_START &
run live "live: two threads send into a full queue, nothing is lost or mixed up" -DLIVE &
run wrap "live: the same when the numbers of the events wrap" -DLIVE -DFROM=0xFFFFFFFEu &
run stop "live: somebody still sends while the synth is stopped" -DSTOP &
wait
if [ -e "$D/bad" ]; then exit 1; fi
[ -n "$KEEP" ] || rm -r "$D"

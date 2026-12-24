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
    one $L 'typedef struct LiveQueue' > /dev/null && one $L '} liveIn;' > /dev/null && one $L 'static __thread LiveQueue* liveMine;' > /dev/null &&
    sed -n '/^typedef struct LiveQueue/,/^static __thread LiveQueue\* liveMine;/p' $L | sed 's/_Alignas(64) //'
} > "$D/queue.inc" || { tail -1 "$D/queue.inc"; exit 2; }
{
    one $L 'static void live_give_back(' && fn $L '__attribute__((noinline, cold)) static LiveQueue* live_queue_get(' &&
    fn $L '__attribute__((noinline, cold)) static int live_wait(' && fn $L 'static inline void live_push(' && fn $L 'static inline void liveSend(' &&
    fn $L 'static inline int32_t live_age('
} > "$D/live.raw" || { tail -1 "$D/live.raw"; exit 2; }
# the memory of a new queue comes from new_queue in check_threads.c
sed -e 's/char\* room = calloc(1, sizeof(\*q) + 64);/q = new_queue();/' -e '/feed_need(/d' -e '/q = (LiveQueue\*)(room/d' -e '/q->events = calloc(/d' "$D/live.raw" > "$D/live.inc"
grep -q 'new_queue()' "$D/live.inc" && ! grep -q 'calloc\|room +' "$D/live.inc" || { echo "live_queue_get has changed, it does not get its memory as it did"; exit 2; }
# the loop of live_make_slice, TAKE is in place of what it does with an event
{
    one $L '    LiveQueue* active[LIVE_MERGE];' > /dev/null && one $L '            const float at = ' > /dev/null && one $L '        atomic_store_explicit(&q->taken, i, memory_order_release);' > /dev/null &&
    awk '/^    LiveQueue\* active\[LIVE_MERGE\];/ { on = 1 } /^            const float at = / { print "            TAKE;\n        }"; on = 0 }
         /^        atomic_store_explicit\(&q->taken, i, memory_order_release\);/ { on = 1 } on { print } on && /^    }$/ && ++n == 2 { exit }' $L
} > "$D/take.inc" || { tail -1 "$D/take.inc"; exit 2; }
cp tools/check_threads.c "$D/"

run() # name, what it is about, flags
{
    name=$1; about=$2; shift 2
    timeout "${LIMIT:-100}" "$GENMC" --rc11 --unroll=6 --disable-estimation -- -ffp-contract=off -I"$D" "$@" "$D/check_threads.c" > "$D/$name.txt" 2>&1
    code=$?
    n=$(sed -n 's/.*complete executions explored: *//p' "$D/$name.txt")
    if [ $code = 0 ] && [ "${n:-0}" -gt 0 ]; then echo "right    $about ($n orders)"
    elif [ $code = 124 ]; then echo "too long $about"; touch "$D/bad"
    else echo "WRONG    $about: $(grep -m1 -iE 'error|violation|race|assert' "$D/$name.txt"), see $D/$name.txt"; touch "$D/bad"; fi
}
rm -f "$D/bad"
run clock "clock: the screen sees whole lines, never older than the last look at the clock" -DCLOCK &
run start "clock: the same while clock_start is at work" -DCLOCK_START &
run full "live: a thread sends into its full queue, nothing is lost or mixed up" -DLIVE -DSENDS0=3 -DSENDS1=0 &
run two "live: the same with both sending at once, or one after the other in the same queue" -DLIVE &
run wrap "live: the same when the numbers of the events wrap" -DLIVE -DWRAP &
run stop "live: somebody still sends while the synth is stopped" -DSTOP -DSENDS0=3 &
wait
if [ -e "$D/bad" ]; then exit 1; fi
[ -n "$KEEP" ] || rm -r "$D"

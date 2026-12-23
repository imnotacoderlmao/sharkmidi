// parallel.h - work shared out to all cores, in place of openmp
#ifndef PARALLEL_H
#define PARALLEL_H
#include <stdint.h>
#include <pthread.h>

// how many parts are worth it: the cores this process may use. SHARKMIDI_THREADS in the environment sets another number.
// always 1 with -DSINGLE_THREADED (make multiprocessing=false)
int parallel_max(void);

// calls fn(ctx, part, parts) once for every part from 0 to parts - 1, on several threads (this one too), and returns when all are done.
// a part must not wait for one that has not started: there may be fewer threads than parts, down to one that does them in order. that
// is also what happens when this is called while other work is shared out, from another thread or from inside of a part
void parallel_run(int parts, void (*fn)(void* ctx, int part, int parts), void* ctx);

// for loops whose turns take a different time each: all parts take the next ones from the same counter, which starts at 0
static inline int64_t parallel_next(int64_t* counter, int64_t step) { return __atomic_fetch_add(counter, step, __ATOMIC_RELAXED); }

// for loops whose turns take the same time: the first one of a part. the next part's is where it ends
static inline int64_t parallel_from(int64_t count, int part, int parts) { return count / parts * part + count % parts * part / parts; }
#endif

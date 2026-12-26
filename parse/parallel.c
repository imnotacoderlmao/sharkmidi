#ifndef _GNU_SOURCE
    #define _GNU_SOURCE // for the cores this process may use
#endif
#include "parallel.h"
#include <stdlib.h>
#if defined(_WIN32) || defined(_WIN64)
    #include <windows.h>
#else
    #include <sched.h>
    #include <unistd.h>
#endif
#define MAX_PARTS 256

#ifdef SINGLE_THREADED
int parallel_max(void) { return 1; }

void parallel_run(int parts, void (*fn)(void* ctx, int part, int parts), void* ctx)
{
    for (int i = 0; i < parts; i++) fn(ctx, i, parts);
}
#else
static int usable_cores(void)
{
#if defined(_WIN32) || defined(_WIN64)
    DWORD_PTR mine = 0, all = 0;
    if (GetProcessAffinityMask(GetCurrentProcess(), &mine, &all) && mine) return __builtin_popcountll((unsigned long long)mine);
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    return (int)info.dwNumberOfProcessors;
#else
    #ifdef CPU_COUNT
    cpu_set_t cores;
    if (sched_getaffinity(0, sizeof(cores), &cores) == 0) return CPU_COUNT(&cores);
    #endif
    return (int)sysconf(_SC_NPROCESSORS_ONLN);
#endif
}

int parallel_max(void)
{
    static int known; // two threads that both find it out write the same
    int n = __atomic_load_n(&known, __ATOMIC_RELAXED);
    if (n) return n;
    const char* wanted = getenv("SHARKMIDI_THREADS");
    n = wanted ? atoi(wanted) : 0;
    if (n < 1) n = usable_cores();
    n = n < 1 ? 1 : n > MAX_PARTS ? MAX_PARTS : n;
    __atomic_store_n(&known, n, __ATOMIC_RELAXED);
    return n;
}

// the ones of windows itself: a pthread_cond_t of MinGW is several objects of the kernel, and this is used in every frame that has a lot in it
#if defined(_WIN32) || defined(_WIN64)
    typedef SRWLOCK Lock;
    typedef CONDITION_VARIABLE Signal;
    #define LOCK_INIT SRWLOCK_INIT
    #define SIGNAL_INIT CONDITION_VARIABLE_INIT
    #define lock_take(l) AcquireSRWLockExclusive(l)
    #define lock_try(l) TryAcquireSRWLockExclusive(l)
    #define lock_drop(l) ReleaseSRWLockExclusive(l)
    #define signal_wait(s, l) SleepConditionVariableSRW(s, l, INFINITE, 0)
    #define signal_one(s) WakeConditionVariable(s)
    #define signal_all(s) WakeAllConditionVariable(s)
#else
    typedef pthread_mutex_t Lock;
    typedef pthread_cond_t Signal;
    #define LOCK_INIT PTHREAD_MUTEX_INITIALIZER
    #define SIGNAL_INIT PTHREAD_COND_INITIALIZER
    #define lock_take(l) pthread_mutex_lock(l)
    #define lock_try(l) (pthread_mutex_trylock(l) == 0)
    #define lock_drop(l) pthread_mutex_unlock(l)
    #define signal_wait(s, l) pthread_cond_wait(s, l)
    #define signal_one(s) pthread_cond_signal(s)
    #define signal_all(s) pthread_cond_broadcast(s)
#endif

// the threads are started when they are first needed, and sleep between two calls
static Lock inUse = LOCK_INIT; // by one parallel_run at a time
static Lock lock = LOCK_INIT;  // for the rest
static Signal started = SIGNAL_INIT, finished = SIGNAL_INIT;
static int helpers;
static struct
{
    void (*fn)(void* ctx, int part, int parts);
    void* ctx;
    int parts, next, left; // next: the first part nobody has taken, left: how many are not done
} job;

// with the lock held, which is let go of while a part runs
static void do_parts(void)
{
    while (job.next < job.parts)
    {
        const int part = job.next++;
        lock_drop(&lock);
        job.fn(job.ctx, part, job.parts); // the job stays as it is until all of its parts are done
        lock_take(&lock);
        if (--job.left == 0) signal_one(&finished);
    }
}

static void* helper_entry(void* arg)
{
    (void)arg;
    lock_take(&lock);
    for (;;)
    {
        do_parts();
        signal_wait(&started, &lock);
    }
    return NULL;
}

void parallel_run(int parts, void (*fn)(void* ctx, int part, int parts), void* ctx)
{
    if (parts <= 1 || parallel_max() == 1 || !lock_try(&inUse))
    {
        for (int i = 0; i < parts; i++) fn(ctx, i, parts);
        return;
    }
    lock_take(&lock);
    job.fn = fn;
    job.ctx = ctx;
    job.parts = job.left = parts;
    job.next = 0;
    while (helpers < parts - 1 && helpers < parallel_max() - 1)
    {
        pthread_t thread;
        if (pthread_create(&thread, NULL, helper_entry, NULL) != 0) break; // then the others do more
        pthread_detach(thread);
        helpers++;
    }
    lock_drop(&lock); // or all that wake up wait for it at once
    signal_all(&started);
    lock_take(&lock);
    do_parts();
    while (job.left > 0) signal_wait(&finished, &lock);
    lock_drop(&lock);
    lock_drop(&inUse);
}
#endif

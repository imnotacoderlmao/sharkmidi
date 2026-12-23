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

// the threads are started when they are first needed, and sleep between two calls
static pthread_mutex_t inUse = PTHREAD_MUTEX_INITIALIZER; // by one parallel_run at a time
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;  // for the rest
static pthread_cond_t started = PTHREAD_COND_INITIALIZER, finished = PTHREAD_COND_INITIALIZER;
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
        pthread_mutex_unlock(&lock);
        job.fn(job.ctx, part, job.parts); // the job stays as it is until all of its parts are done
        pthread_mutex_lock(&lock);
        if (--job.left == 0) pthread_cond_signal(&finished);
    }
}

static void* helper_entry(void* arg)
{
    (void)arg;
    pthread_mutex_lock(&lock);
    for (;;)
    {
        do_parts();
        pthread_cond_wait(&started, &lock);
    }
    return NULL;
}

void parallel_run(int parts, void (*fn)(void* ctx, int part, int parts), void* ctx)
{
    if (parts <= 1 || parallel_max() == 1 || pthread_mutex_trylock(&inUse) != 0)
    {
        for (int i = 0; i < parts; i++) fn(ctx, i, parts);
        return;
    }
    pthread_mutex_lock(&lock);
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
    pthread_cond_broadcast(&started);
    do_parts();
    while (job.left > 0) pthread_cond_wait(&finished, &lock);
    pthread_mutex_unlock(&lock);
    pthread_mutex_unlock(&inUse);
}
#endif

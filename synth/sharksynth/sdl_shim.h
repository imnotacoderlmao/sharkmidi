// the few SDL functions the synth uses, on pthreads, so that its files can stay as they are in APlusMidiPlayer
#ifndef SHARKSYNTH_SDL_SHIM_H
#define SHARKSYNTH_SDL_SHIM_H
#include <errno.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdint.h>
#include <stdlib.h>
#include <time.h>
#if defined(_WIN32) || defined(_WIN64)
    #include <windows.h>
#else
    #include <sched.h>
    #include <sys/resource.h>
    #include <sys/syscall.h>
    #include <unistd.h>
#endif

typedef uint64_t Uint64;
typedef sem_t SDL_sem;
typedef pthread_mutex_t SDL_mutex;
typedef pthread_cond_t SDL_cond;
typedef struct { pthread_t id; int (*fn)(void*); void* arg; } SDL_Thread;
#define SDL_THREAD_PRIORITY_LOW 0
#define SDL_getenv getenv

static inline struct timespec shim_after_ms(int ms) // sem_timedwait and pthread_cond_timedwait go by the wall clock
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += (long)(ms % 1000) * 1000000L;
    ts.tv_sec += ms / 1000 + ts.tv_nsec / 1000000000L;
    ts.tv_nsec %= 1000000000L;
    return ts;
}

static inline SDL_sem* SDL_CreateSemaphore(unsigned value)
{
    SDL_sem* s = malloc(sizeof(*s));
    if (s && sem_init(s, 0, value) != 0) { free(s); s = NULL; }
    return s;
}
static inline void SDL_DestroySemaphore(SDL_sem* s) { if (s) { sem_destroy(s); free(s); } }
static inline void SDL_SemPost(SDL_sem* s) { sem_post(s); }
static inline void SDL_SemWait(SDL_sem* s) { while (sem_wait(s) != 0 && errno == EINTR) {} }
static inline void SDL_SemWaitTimeout(SDL_sem* s, int ms)
{
    const struct timespec until = shim_after_ms(ms);
    while (sem_timedwait(s, &until) != 0 && errno == EINTR) {}
}

static inline SDL_mutex* SDL_CreateMutex(void)
{
    SDL_mutex* m = malloc(sizeof(*m));
    if (m) pthread_mutex_init(m, NULL);
    return m;
}
static inline void SDL_LockMutex(SDL_mutex* m) { pthread_mutex_lock(m); }
static inline void SDL_UnlockMutex(SDL_mutex* m) { pthread_mutex_unlock(m); }

static inline SDL_cond* SDL_CreateCond(void)
{
    SDL_cond* c = malloc(sizeof(*c));
    if (c) pthread_cond_init(c, NULL);
    return c;
}
static inline void SDL_CondSignal(SDL_cond* c) { pthread_cond_signal(c); }
static inline void SDL_CondWait(SDL_cond* c, SDL_mutex* m) { pthread_cond_wait(c, m); }
static inline void SDL_CondWaitTimeout(SDL_cond* c, SDL_mutex* m, int ms)
{
    const struct timespec until = shim_after_ms(ms);
    pthread_cond_timedwait(c, m, &until);
}

static void* shim_thread_main(void* arg)
{
    SDL_Thread* t = arg;
    t->fn(t->arg);
    return NULL;
}
static inline SDL_Thread* SDL_CreateThread(int (*fn)(void*), const char* name, void* arg)
{
    (void)name;
    SDL_Thread* t = malloc(sizeof(*t));
    if (!t) return NULL;
    t->fn = fn;
    t->arg = arg;
    if (pthread_create(&t->id, NULL, shim_thread_main, t) != 0) { free(t); return NULL; }
    return t;
}
static inline void SDL_WaitThread(SDL_Thread* t, int* status)
{
    (void)status;
    if (!t) return;
    pthread_join(t->id, NULL);
    free(t);
}
static inline void SDL_SetThreadPriority(int low)
{
    (void)low;
#if defined(_WIN32) || defined(_WIN64)
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
#elif defined(__linux__)
    setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), 19);
#endif
}

static inline Uint64 SDL_GetPerformanceCounter(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (Uint64)ts.tv_sec * 1000000000ull + (Uint64)ts.tv_nsec;
}
static inline Uint64 SDL_GetPerformanceFrequency(void) { return 1000000000ull; }
static inline int SDL_GetCPUCount(void)
{
#if defined(_WIN32) || defined(_WIN64)
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    return (int)info.dwNumberOfProcessors;
#else
    return (int)sysconf(_SC_NPROCESSORS_ONLN);
#endif
}
#endif

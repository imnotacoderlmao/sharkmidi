// the few SDL functions the synth uses, on pthreads or on what windows has, so that its files can stay as they are in APlusMidiPlayer
#ifndef SHARKSYNTH_SDL_SHIM_H
#define SHARKSYNTH_SDL_SHIM_H
#include <errno.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <time.h>
#if defined(_WIN32) || defined(_WIN64)
    #include <windows.h>
    #include "../../playback/timer.h"
#else
    #include <sched.h>
    #include <sys/resource.h>
    #include <sys/syscall.h>
    #include <unistd.h>
#endif

typedef uint64_t Uint64;
typedef struct { pthread_t id; int (*fn)(void*); void* arg; } SDL_Thread;
#define SDL_THREAD_PRIORITY_LOW 0
#define SDL_getenv getenv

#if defined(_WIN32) || defined(_WIN64)
// the pthreads of MinGW are made of several objects of the kernel each, a wait or a wake-up is a handful of system calls. these are at most one, and none when nobody waits
typedef struct { _Atomic int count; HANDLE wake; } SDL_sem; // count: below 0 it is how many wait
typedef SRWLOCK SDL_mutex;
typedef CONDITION_VARIABLE SDL_cond;

static inline SDL_sem* SDL_CreateSemaphore(unsigned value)
{
    SDL_sem* s = malloc(sizeof(*s));
    if (!s) return NULL;
    atomic_init(&s->count, (int)value);
    s->wake = CreateSemaphoreW(NULL, 0, 0x7FFFFFFF, NULL);
    if (!s->wake) { free(s); s = NULL; }
    return s;
}
static inline void SDL_DestroySemaphore(SDL_sem* s) { if (s) { CloseHandle(s->wake); free(s); } }
// whoever waits may free it as soon as it is counted or released, so it is not touched after that
static inline void SDL_SemPost(SDL_sem* s)
{
    HANDLE wake = s->wake;
    if (atomic_fetch_add_explicit(&s->count, 1, memory_order_release) < 0) ReleaseSemaphore(wake, 1, NULL);
}
static inline void SDL_SemWait(SDL_sem* s)
{
    if (atomic_fetch_sub_explicit(&s->count, 1, memory_order_acquire) <= 0) WaitForSingleObject(s->wake, INFINITE);
}
static inline void SDL_SemWaitTimeout(SDL_sem* s, int ms)
{
    if (atomic_fetch_sub_explicit(&s->count, 1, memory_order_acquire) > 0) return;
    HANDLE both[2] = { s->wake, ms < 16 ? os_timer_in((int64_t)ms * 1000) : NULL }; // the timeout of a wait is 15.6 ms at least
    const DWORD got = both[1] ? WaitForMultipleObjects(2, both, FALSE, INFINITE) : WaitForSingleObject(s->wake, (DWORD)ms);
    if (both[1]) CloseHandle(both[1]);
    if (got == WAIT_OBJECT_0) return;
    int count = atomic_load_explicit(&s->count, memory_order_relaxed);
    while (count < 0) // not waiting anymore
        if (atomic_compare_exchange_weak_explicit(&s->count, &count, count + 1, memory_order_relaxed, memory_order_relaxed)) return;
    WaitForSingleObject(s->wake, INFINITE); // it was posted at the last moment, this one has been counted
}

static inline SDL_mutex* SDL_CreateMutex(void)
{
    SDL_mutex* m = malloc(sizeof(*m));
    if (m) InitializeSRWLock(m);
    return m;
}
static inline void SDL_LockMutex(SDL_mutex* m) { AcquireSRWLockExclusive(m); }
static inline void SDL_UnlockMutex(SDL_mutex* m) { ReleaseSRWLockExclusive(m); }

static inline SDL_cond* SDL_CreateCond(void)
{
    SDL_cond* c = malloc(sizeof(*c));
    if (c) InitializeConditionVariable(c);
    return c;
}
static inline void SDL_CondSignal(SDL_cond* c) { WakeConditionVariable(c); }
static inline void SDL_CondWait(SDL_cond* c, SDL_mutex* m) { SleepConditionVariableSRW(c, m, INFINITE, 0); }
static inline void SDL_CondWaitTimeout(SDL_cond* c, SDL_mutex* m, int ms) { SleepConditionVariableSRW(c, m, (DWORD)ms, 0); }
#else
typedef sem_t SDL_sem;
typedef pthread_mutex_t SDL_mutex;
typedef pthread_cond_t SDL_cond;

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
#endif

#if defined(_WIN32) || defined(_WIN64)
// Windows 11 runs the threads of a program that is not looked at slower, on the efficiency cores: 1 forbids that for this thread, 0 leaves it to windows
static inline void shim_full_speed(int on)
{
    struct { ULONG version, control, state; } speed = { 1, on ? 1 : 0, 0 }; // THREAD_POWER_THROTTLING_STATE, older MinGWs don't have it. control 1: the speed
    SetThreadInformation(GetCurrentThread(), (THREAD_INFORMATION_CLASS)3, &speed, sizeof(speed)); // ThreadPowerThrottling. before Windows 10 1709 it only fails
}
#endif

static void* shim_thread_main(void* arg)
{
    SDL_Thread* t = arg;
#if defined(_WIN32) || defined(_WIN64)
    shim_full_speed(1);
#endif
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
    shim_full_speed(0);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
#elif defined(__linux__)
    setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), 19);
#endif
}

static inline Uint64 SDL_GetPerformanceCounter(void)
{
#if defined(_WIN32) || defined(_WIN64)
    return (Uint64)(mono_time() * 1e9);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (Uint64)ts.tv_sec * 1000000000ull + (Uint64)ts.tv_nsec;
#endif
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

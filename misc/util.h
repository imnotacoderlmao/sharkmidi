#ifndef UTIL_H
#define UTIL_H

#include <string.h>
#define MIN(a, b) (((a) < (b)) ? (a) : (b))
#define MAX(a, b) (((a) > (b)) ? (a) : (b))
#define UNLIKELY(x) __builtin_expect(!!(x), 0)
#define LIKELY(x) __builtin_expect(!!(x), 1)
#define onesixtyh 0.016666666

// only the thread entry signature and spawn call differ per platform, the bodies above are shared
#if defined(_WIN32) || defined(_WIN64)
#include <windows.h>
#define THREAD_FN(name) static DWORD WINAPI name(LPVOID arg)
#define THREAD_DONE return 0
static void spawn_thread(LPTHREAD_START_ROUTINE fn, void* arg)
{
    HANDLE handle = CreateThread(NULL, 0, fn, arg, 0, NULL);
    if (handle)
        CloseHandle(handle);
}
#else
#include <pthread.h>
#define THREAD_FN(name) static void* name(void* arg)
#define THREAD_DONE return NULL
static void spawn_thread(void* (*fn)(void*), void* arg)
{
    pthread_t thread;
    if (pthread_create(&thread, NULL, fn, arg) == 0)
        pthread_detach(thread);
}
#endif

#define ROLLING_SIZE 60
#define ROLLING_SECONIDS 1.0
#define BUCKET_DT (ROLLING_SECONIDS / ROLLING_SIZE)

typedef struct {
    double sum_vals[ROLLING_SIZE];  // sum of value*dt per bucket
    double sum_dts[ROLLING_SIZE];   // sum of dt per bucket
    double total_vals, total_delta; // running totals
    double cur_time;                // time elapsed in current bucket
    int head;
} RollingAvg;

static double rolling_avg_update(RollingAvg* ra, double x, double dt)
{
    ra->sum_vals[ra->head] += x * dt;
    ra->sum_dts[ra->head] += dt;
    ra->total_vals += x * dt;
    ra->total_delta += dt;

    ra->cur_time += dt;
    if (UNLIKELY(ra->cur_time >= ROLLING_SECONIDS)) // huge stall: everything is stale
    {      
        memset(ra->sum_vals, 0, sizeof ra->sum_vals); 
        memset(ra->sum_dts, 0, sizeof ra->sum_dts);
        ra->total_vals = x * dt; ra->total_delta = dt;
        ra->sum_vals[0] = ra->total_vals;
        ra->sum_dts[0] = dt;
        ra->head = 0; ra->cur_time = 0.0;
        return x;
    }
    while (ra->cur_time >= BUCKET_DT) 
    {
        ra->cur_time -= BUCKET_DT;
        ra->head = (ra->head + 1) % ROLLING_SIZE;
        ra->total_vals -= ra->sum_vals[ra->head];
        ra->total_delta -= ra->sum_dts[ra->head];
        ra->sum_vals[ra->head] = ra->sum_dts[ra->head] = 0.0;
    }
    return ra->total_delta > 0.0 ? ra->total_vals / ra->total_delta : x;
}

static void rolling_avg_clear(RollingAvg* ra)
{
    memset(ra->sum_vals, 0, sizeof ra->sum_vals); 
    memset(ra->sum_dts, 0, sizeof ra->sum_dts);
    ra->total_delta = ra->total_vals = 0.0;
    ra->head = 0;
}

#endif

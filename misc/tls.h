// tls.h - one pointer for each thread that is quick to read on windows too
//
// __thread is a register and an offset on linux. with most MinGW compilers it is a call of __emutls_get_address, which goes through a pthread key and a lock (20 ns and
// more). a slot of windows is about 2 ns. windows.h is not needed here, it has "near" and "far" as macros
#ifndef TLS_H
#define TLS_H
#if defined(_WIN32) || defined(_WIN64)
#include <pthread.h>
#include <stddef.h>
#include <stdlib.h>
__declspec(dllimport) void* __stdcall TlsGetValue(unsigned long slot);
__declspec(dllimport) int __stdcall TlsSetValue(unsigned long slot, void* value);
__declspec(dllimport) unsigned long __stdcall TlsAlloc(void);
__declspec(dllimport) int __stdcall TlsFree(unsigned long slot);
#define TLS_NO_SLOT 0xFFFFFFFFul // TlsGetValue gives NULL for it

// memory for each thread, zero at first and freed when the thread ends
typedef struct TlsRoom { unsigned long slot; pthread_key_t key; struct TlsRoom* next; } TlsRoom;
#define TLS_ROOM_INIT { TLS_NO_SLOT, 0, NULL }
static __attribute__((unused)) TlsRoom* tlsRooms; // the ones that have a slot
static __attribute__((unused)) pthread_mutex_t tlsLock = PTHREAD_MUTEX_INITIALIZER;

// the first time in a thread. NULL: there is no memory
static __attribute__((noinline, cold, unused)) void* tls_room_new(TlsRoom* t, size_t size)
{
    pthread_mutex_lock(&tlsLock);
    unsigned long slot = t->slot;
    if (slot == TLS_NO_SLOT && pthread_key_create(&t->key, free) == 0) // the key is only there to free it
    {
        slot = TlsAlloc();
        if (slot == TLS_NO_SLOT) pthread_key_delete(t->key);
        else { t->next = tlsRooms; tlsRooms = t; }
        __atomic_store_n(&t->slot, slot, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&tlsLock);
    void* room = slot == TLS_NO_SLOT ? NULL : calloc(1, size);
    if (!room) return NULL;
    pthread_setspecific(t->key, room);
    TlsSetValue(slot, room);
    return room;
}
// a library is unloaded: a process has only 1088 slots, and nobody else gives these back
static __attribute__((destructor, unused)) void tls_rooms_close(void)
{
    for (TlsRoom* t = tlsRooms; t; t = t->next) { pthread_key_delete(t->key); TlsFree(t->slot); }
    tlsRooms = NULL;
}
static inline void* tls_room(TlsRoom* t, size_t size)
{
    void* room = TlsGetValue(__atomic_load_n(&t->slot, __ATOMIC_ACQUIRE));
    return __builtin_expect(room != NULL, 1) ? room : tls_room_new(t, size);
}
#endif
#endif

/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* The host's thread primitives, the same for every driver: a mutex the profiler and the hang report can see, condition
   variables, waits on a word, yielding and the thread's id. No guest type and no setting enters here, so sizes are
   <stdint.h>'s, and the target (scarletnx-platform) links nothing but the system's threads */
#ifndef SNX_PLATFORM_THREAD_H
#define SNX_PLATFORM_THREAD_H
#include <stddef.h>
#include <stdint.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX /* or windows.h defines min and max as macros, which any later use of those names trips over */
#endif
#include <windows.h>
/* A mutex with a static initializer on both hosts; the member is l on both */
typedef struct {
    SRWLOCK l;
    void* _Atomic tracy; /* the profiler's context for a named lock (pm_lock_announce), null otherwise */
} PMutex;
#define PMUTEX_INIT {SRWLOCK_INIT, NULL}
#else
#include <pthread.h>
typedef struct {
    pthread_mutex_t l;
    void* _Atomic tracy; /* the profiler's context for a named lock (pm_lock_announce), null otherwise */
} PMutex;
#define PMUTEX_INIT {PTHREAD_MUTEX_INITIALIZER, NULL}
#endif

void pm_init(PMutex* m);
void pm_destroy(PMutex* m);
void pm_lock(PMutex* m);
void pm_unlock(PMutex* m);
int pm_trylock(PMutex* m); /* 1 when it took the lock, 0 when another thread holds it */
/* The profiler's view of the locks, registered while a run has one attached: pm_lock, pm_unlock and pm_trylock
   report the named locks through it, and its pane shows who held which and who waited how long. Nothing registers
   it on a run without the profiler, so a lock unnamed costs a null check. The reporter's context is the raw
   profiler lock; the admission (who reports on a lock at all) is host.c's, which owns the mutex. */
typedef struct {
    void* (*make)(const char* name);
    void (*free)(void* l);
    void (*wait)(void* l);
    void (*lock)(void* l);
    void (*unlock)(void* l);
    void (*try_lock)(void* l, int acquired);
} PmTracy;
void pm_tracy_register(const PmTracy* t);
void pm_lock_announce(PMutex* m, const char* name); /* names a lock; from then on its locks report */
/* A thread blocked in pm_lock on a mutex another thread holds, or waiting on a condition variable with it (cond 1), for
   a hang report: the host thread, the mutex and the caller's address. A lock taken at once notes nothing */
typedef struct {
    uint64_t tid;
    const void* m;
    const void* at;
    int cond;
} PmWait;
void pm_wait_note(const void* m, const void* at, int cond); /* m NULL: the wait is over */
int pm_waits(PmWait* out, int max);                          /* the waits now, at most max */
const void* pm_wait_base(void); /* an address in this module's data, to name a mutex by its offset from */

/* ---- condition variables, used with a PMutex */
typedef struct {
#if defined(_WIN32)
    CONDITION_VARIABLE c;
#else
    pthread_cond_t c;
#endif
} PCond;
void pc_init(PCond* c);
void pc_signal(PCond* c);
void pc_broadcast(PCond* c);
/* m held. timeout_ns < 0 waits without limit. Returns 1 when the time ran out, 0 when woken (or spuriously) */
int pc_wait(PCond* c, PMutex* m, int64_t timeout_ns);

/* ---- waiting on a word, with no lock (a futex on Linux): plat_wait_word blocks while *w holds v, for at most
   timeout_ns (negative: no limit), and may also return early for no reason; plat_wake_word wakes every thread waiting
   on w, plat_wake_word_one one of them (a lock's next owner, where waking them all has the rest wait again). The waker
   changes *w before it wakes them */
void plat_wait_word(_Atomic uint32_t* w, uint32_t v, int64_t timeout_ns);
void plat_wake_word(_Atomic uint32_t* w);
void plat_wake_word_one(_Atomic uint32_t* w);

/* ---- threads */
typedef void (*PThreadFn)(void* arg);
/* the alternate signal stack of a thread: the crash report needs about 12 KiB, and a thread whose own stack overflowed
   has none left */
#define PLAT_ALT_STACK_SIZE 32768
/* the room Windows keeps for the crash report after a thread's stack overflowed (SetThreadStackGuarantee) */
#define PLAT_STACK_GUARANTEE 32768
/* What a driver does on each thread plat_thread starts: start before fn, end after it (and in plat_thread_exit), on
   the thread itself; created (Windows) on the starting thread with the new thread's handle, which it must not keep
   without its own copy. Any member may be NULL. Set once, before the first thread; the table must outlive them */
typedef struct {
    void (*start)(void);
    void (*end)(void);
#if defined(_WIN32)
    void (*created)(HANDLE h);
#endif
} PThreadHooks;
void plat_thread_hooks(const PThreadHooks* hooks);
/* A detached thread running fn(arg) on a stack of that many bytes (0: the system's default). A thread with the
   default stack, or one of 256 KiB or more, gets room for a crash report after its stack overflows (an alternate
   signal stack, Windows' stack guarantee). 0, or -1 with the reason in errno (GetLastError on Windows) */
int plat_thread(PThreadFn fn, void* arg, size_t stack);
void plat_thread_exit(void); /* ends the calling thread (one plat_thread started) */
/* the host CPUs the process may run on, at most max of them, into ids; 0 where the runtime doesn't choose them (all
   but Linux; Android's CPUs differ in speed). On Linux each thread plat_thread starts may then run on all of them */
int plat_cpus(int* ids, int max);
/* the calling thread runs only on the n host CPUs in ids: 0, or -1 with errno */
int plat_thread_cpus(const int* ids, int n);
/* the calling thread runs on all of the process's host CPUs (plat_cpus), as a thread plat_thread starts does, and so do
   the threads it starts from then on: a library starts its workers on the CPUs of the thread that calls it, which for a
   game thread are its core's share (FFmpeg's and dav1d's, in a codec's open). Its own CPUs before, at most max of them,
   into ids, and their count, for plat_thread_cpus(ids, n) to put back: 0 where the runtime doesn't choose CPUs, or the
   thread ran on all of them already */
int plat_thread_cpus_widen(int* ids, int max);
/* the calling thread runs only where a CPU has nothing else to run: background work the game must not wait for (the
   BC7 encodes of nx/gpu/vk/astc.c). Linux's and Android's SCHED_IDLE, macOS's and iOS's background QoS class, Windows'
   idle priority, nothing elsewhere: 0, or -1 with errno (GetLastError on Windows) */
int plat_thread_idle(void);
/* the calling thread's timed waits end as near to their time as the system can: Linux's timer slack of 1 ns, where
   the default lets one end 50 us late. Nothing elsewhere: 0, or -1 with errno */
int plat_thread_exact_timers(void);
/* thread Quality of Service / scheduling classes: 0, or -1 with errno */
enum {
    PLAT_QOS_BACKGROUND,
    PLAT_QOS_UTILITY,
    PLAT_QOS_DEFAULT,
    PLAT_QOS_USER_INITIATED,
    PLAT_QOS_USER_INTERACTIVE
};
int plat_thread_set_qos(int qos);
/* the calling thread's id, as the system numbers threads (Linux's gettid, kept per thread). Safe in a signal handler
   once the thread has called it one time */
uint32_t plat_tid(void);
/* What the calling thread is doing while it is in code outside the runtime that may crash, a driver compiling a
   pipeline: the crash report of a runtime thread prints it, as the place it gives for such a crash is only the
   library's. A line, cut at PLAT_THREAD_NOTE_SIZE - 1 bytes, kept until plat_thread_note_clear. Per thread */
#define PLAT_THREAD_NOTE_SIZE 512
[[gnu::format(printf, 1, 2)]] void plat_thread_note(const char* fmt, ...);
void plat_thread_note_clear(void);
/* the calling thread's note, "" without one */
const char* plat_thread_note_get(void);
/* the CPU told that this thread spins on a word another thread will change */
static inline void plat_spin_hint(void) {
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    __builtin_arm_yield();
#endif
}
#if defined(_WIN32)
/* asks Windows one time for a 1 ms scheduler tick (its default is 15.6 ms), before the first timed wait */
void plat_timer_1ms(void);
#endif
#endif

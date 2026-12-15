/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* The host's thread primitives (thread.h): the mutexes with the profiler's and the hang report's view of them,
   condition variables, waits on a word, yielding and thread ids, on Windows and on the POSIX systems */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include "common/platform/thread.h"
#include "common/platform/time.h"
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#if !defined(_WIN32)
#include <time.h>
#include <unistd.h>
#if defined(__linux__)
#include <linux/futex.h>
#include <sys/syscall.h>
#endif
#if defined(__FreeBSD__)
#include <sys/types.h>
#include <sys/umtx.h>
#include <pthread_np.h>
#endif
#if defined(__NetBSD__)
#include <sys/futex.h>
#include <sys/syscall.h>
#endif
#endif

/* ================================================================ short waits */
/* A timed wait of the word this short does not go to the system: Linux's futex ends one about 50 us late (the
   timer slack, a wake and a switch), and Windows' WaitOnAddress counts in milliseconds. The thread watches the word's
   cache line instead, where the CPU can: x86's UMONITOR/UMWAIT (WAITPKG) or MONITORX/MWAITX, which wake on a write
   to the line or at a limit of TSC cycles, else a loop with the CPU's spin hint. A write that changes the word ends
   the wait at once, so its waker's plat_wake_word finds nobody in the system and costs what it did */
#if defined(_WIN32)
#define SHORT_WAIT_NS 300000
#else
#define SHORT_WAIT_NS 50000
#endif
/* the TSC cycles of one watch before the clock is read again: under a microsecond at the clocks these CPUs run at */
#define SHORT_WATCH_TSC 2000u
#if defined(__x86_64__) || defined(__i386__)
#include <cpuid.h>
#include <x86intrin.h>
enum { WATCH_NONE = 1, WATCH_UMWAIT, WATCH_MWAITX };
static _Atomic int g_watch; /* 0 until the first short wait asks the CPU */
static int watch_kind(void) {
    int k = atomic_load_explicit(&g_watch, memory_order_relaxed);
    if (k) return k;
    unsigned a = 0, b = 0, c = 0, d = 0;
    k = WATCH_NONE;
    if (__get_cpuid_count(7, 0, &a, &b, &c, &d) && (c >> 5 & 1)) k = WATCH_UMWAIT; /* CPUID.7.0:ECX.WAITPKG */
    else if (__get_cpuid(0x80000001u, &a, &b, &c, &d) && (c >> 29 & 1)) k = WATCH_MWAITX; /* ECX.MONITORX */
    atomic_store_explicit(&g_watch, k, memory_order_relaxed);
    return k;
}
/* C0.1 (control 1): the lighter state, which wakes sooner than C0.2 */
[[gnu::target("waitpkg")]] static void watch_umwait(_Atomic uint32_t* w, uint32_t v) {
    _umonitor((void*)w);
    if (atomic_load_explicit(w, memory_order_acquire) == v) _umwait(1, __rdtsc() + SHORT_WATCH_TSC);
}
/* extension 2: MWAITX ends at the timer's count, hint 0 */
[[gnu::target("mwaitx")]] static void watch_mwaitx(_Atomic uint32_t* w, uint32_t v) {
    _mm_monitorx((void*)w, 0, 0);
    if (atomic_load_explicit(w, memory_order_acquire) == v) _mm_mwaitx(2, 0, SHORT_WATCH_TSC);
}
static void watch_word(_Atomic uint32_t* w, uint32_t v) {
    switch (watch_kind()) {
    case WATCH_UMWAIT: watch_umwait(w, v); break;
    case WATCH_MWAITX: watch_mwaitx(w, v); break;
    default: _mm_pause(); break;
    }
}
#else
static void watch_word(_Atomic uint32_t* w, uint32_t v) {
    (void)w;
    (void)v;
#if defined(__aarch64__) || defined(__arm__)
    __asm__ volatile("yield");
#elif defined(__riscv)
    __asm__ volatile(".insn i 0x0F, 0, x0, x0, 0x010"); /* pause (Zihintpause), a hint where there is none */
#endif
}
#endif
/* 1 when the wait was short and is over: the word changed, or the time went by */
static int short_wait(_Atomic uint32_t* w, uint32_t v, int64_t timeout_ns) {
    if (timeout_ns <= 0 || timeout_ns > SHORT_WAIT_NS) return 0;
    const uint64_t end = plat_ns() + (uint64_t)timeout_ns;
    while (atomic_load_explicit(w, memory_order_acquire) == v && plat_ns() < end) watch_word(w, v);
    return 1;
}

/* The waits pm_lock and pc_wait note while they block: a slot per thread, taken the first time it waits, read by the
   hang report while the threads run (each field alone is atomic; a report may catch a wait as it changes) */
#define PM_WAITS 512 /* a game's guest threads and the runtime's own: one large game has over 200 */
static struct {
    _Atomic uint64_t tid;
    const void* _Atomic m;
    const void* _Atomic at;
    _Atomic int cond;
} g_pm_wait[PM_WAITS];
/* Written once per thread, on its first wait, and read by the hang report. */
static _Atomic unsigned g_pm_nwait;
/* The slots of threads that have ended, a bit each, taken again before a new one: a game whose threads come and go
   would leave the report without the later ones. A thread gives its slot back through a key of its own (pm_slot_end),
   and not from thread_spawn.c: one that the system or a library made gives it back too, and neither file needs the
   other */
static _Atomic uint64_t g_pm_free[(PM_WAITS + 63) / 64];
/* This thread's own state in the host's lock bookkeeping: the hang report's slot, its id, and the note the crash
   report prints (plat_thread_note). One struct, so the thread takes a single TLS slot for all of it. On Darwin the
   first access may allocate, which a signal handler must not, so each thread touches it (plat_tid) before it can
   fault */
typedef struct {
    int slot;     /* the hang report's, -1 until this thread waits once (pm_wait_note) */
    uint32_t tid; /* plat_tid's, taken once: it is a system call, and pm_lock reads it on every call */
    char note[PLAT_THREAD_NOTE_SIZE]; /* "" without one */
} PmThread;
static _Thread_local PmThread t_pm = {-1, 0, ""};
void plat_thread_note(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    if (vsnprintf(t_pm.note, sizeof t_pm.note, fmt, ap) < 0) t_pm.note[0] = 0;
    va_end(ap);
}
void plat_thread_note_clear(void) { t_pm.note[0] = 0; }
const char* plat_thread_note_get(void) { return t_pm.note; }
/* a slot of a thread that has ended, else the next new one: PM_WAITS when there is none */
static int pm_slot_take(void) {
    for (int k = 0; k < (int)(sizeof g_pm_free / sizeof *g_pm_free); k++) {
        uint64_t w = atomic_load_explicit(&g_pm_free[k], memory_order_relaxed);
        for (int b = 0; w; b++, w >>= 1) {
            if (!(w & 1)) continue;
            uint64_t bit = (uint64_t)1 << b;
            if (atomic_fetch_and_explicit(&g_pm_free[k], ~bit, memory_order_acquire) & bit) return k * 64 + b;
        }
    }
    unsigned n = atomic_fetch_add_explicit(&g_pm_nwait, 1, memory_order_relaxed);
    return n < PM_WAITS ? (int)n : PM_WAITS;
}
/* a thread ended: its slot i is another's to take. The slot is the key's value, as the thread-locals may be gone by now
   (Darwin frees them first): t_pm is then a new one, and has none */
static void pm_slot_end(int i) {
    if (t_pm.slot == i) t_pm.slot = -1;
    if (i < 0 || i >= PM_WAITS) return;
    atomic_store_explicit(&g_pm_wait[i].m, NULL, memory_order_release);
    atomic_fetch_or_explicit(&g_pm_free[i / 64], (uint64_t)1 << (i % 64), memory_order_release);
}
/* the key whose destructor is pm_slot_end: without one (none is left), slots are not given back, which is said once */
#if defined(_WIN32)
static struct {
    INIT_ONCE once;
    DWORD key;
} g_pm_key = {INIT_ONCE_STATIC_INIT, FLS_OUT_OF_INDEXES};
static void WINAPI pm_key_end(void* p) {
    if (p) pm_slot_end((int)(intptr_t)p - 1);
}
static BOOL CALLBACK pm_key_make(PINIT_ONCE once, void* param, void** ctx) {
    (void)once;
    (void)param;
    (void)ctx;
    g_pm_key.key = FlsAlloc(pm_key_end);
    if (g_pm_key.key == FLS_OUT_OF_INDEXES)
        fprintf(stderr,
                "ScarletNX: no fiber-local slot for the threads' ends (error %lu): the hang report keeps the slots of "
                "the threads that end\n",
                (unsigned long)GetLastError());
    return TRUE;
}
static void pm_slot_watch(void) {
    InitOnceExecuteOnce(&g_pm_key.once, pm_key_make, NULL, NULL);
    if (g_pm_key.key != FLS_OUT_OF_INDEXES) (void)FlsSetValue(g_pm_key.key, (void*)(intptr_t)(t_pm.slot + 1));
}
#else
static struct {
    pthread_once_t once;
    pthread_key_t key;
    int error;
} g_pm_key = {.once = PTHREAD_ONCE_INIT};
static void pm_key_end(void* p) { pm_slot_end((int)(intptr_t)p - 1); }
static void pm_key_make(void) {
    g_pm_key.error = pthread_key_create(&g_pm_key.key, pm_key_end);
    if (g_pm_key.error)
        fprintf(stderr,
                "ScarletNX: no pthread key for the threads' ends (%s): the hang report keeps the slots of the threads "
                "that end\n",
                strerror(g_pm_key.error));
}
static void pm_slot_watch(void) {
    pthread_once(&g_pm_key.once, pm_key_make);
    if (!g_pm_key.error) (void)pthread_setspecific(g_pm_key.key, (void*)(intptr_t)(t_pm.slot + 1));
}
#endif
void pm_wait_note(const void* m, const void* at, int cond) {
    int i = t_pm.slot;
    if (i < 0) {
        i = t_pm.slot = pm_slot_take();
        if (i < PM_WAITS) {
            atomic_store_explicit(&g_pm_wait[i].tid, plat_tid(), memory_order_relaxed);
            pm_slot_watch();
        }
    }
    if (i >= PM_WAITS) return;
    atomic_store_explicit(&g_pm_wait[i].at, at, memory_order_relaxed);
    atomic_store_explicit(&g_pm_wait[i].cond, cond, memory_order_relaxed);
    atomic_store_explicit(&g_pm_wait[i].m, m, memory_order_release);
}
int pm_waits(PmWait* out, int max) {
    unsigned n = atomic_load_explicit(&g_pm_nwait, memory_order_relaxed);
    int k = 0;
    if (n > PM_WAITS) n = PM_WAITS;
    for (unsigned i = 0; i < n && k < max; i++) {
        const void* m = atomic_load_explicit(&g_pm_wait[i].m, memory_order_acquire);
        if (!m) continue;
        out[k].tid = atomic_load_explicit(&g_pm_wait[i].tid, memory_order_relaxed);
        out[k].m = m;
        out[k].at = atomic_load_explicit(&g_pm_wait[i].at, memory_order_relaxed);
        out[k].cond = atomic_load_explicit(&g_pm_wait[i].cond, memory_order_relaxed);
        k++;
    }
    return k;
}
const void* pm_wait_base(void) { return g_pm_wait; }

/* The profiler's reporters, set once while a run has one attached; the named locks report through them. The
   server's lock pane holds 64 threads a lock, with the guard a mere assert, so a 65th would corrupt it.
   Nothing here is paid for until a reporter registers: the gates of pm_lock, pm_unlock and pm_trylock read one
   relaxed flag and nothing else. */
#define PM_TRACY_THREADS 64
typedef struct {
    void* l; /* the profiler's lock context, from make */
    _Atomic uint32_t nthreads;
    _Atomic uint64_t tid[PM_TRACY_THREADS];
} PmNamed;
static const PmTracy* _Atomic g_pm_tracy;
static _Atomic int g_pm_tracy_on; /* the one flag pm_lock reads; set once, never cleared */
/* locks named before a reporter registered (a client started later, F10's): attached when one registers */
#define PM_PENDING 16
static struct {
    PMutex* m;
    const char* name;
} g_pm_pending[PM_PENDING];
static _Atomic unsigned g_pm_npending;

/* every announced lock, kept so a report can name one. The pending table above is emptied when a reporter registers,
   and the name is wanted long after that: the runtime announces seven locks or so, once each */
#define PM_NAMED_MAX 32
static struct {
    const char* name;
    const PMutex* _Atomic m;
} g_pm_named[PM_NAMED_MAX];
static _Atomic unsigned g_pm_named_n;

/* the name a lock was announced with, or NULL. A report reads it: every slot is written once, name before the pointer,
   so a lock that is visible has its name as well */
const char* pm_lock_name(const PMutex* m) {
    unsigned n = atomic_load_explicit(&g_pm_named_n, memory_order_acquire);
    for (unsigned i = 0; i < n && i < PM_NAMED_MAX; i++)
        if (atomic_load_explicit(&g_pm_named[i].m, memory_order_acquire) == m) return g_pm_named[i].name;
    return NULL;
}

/* 1 when this thread may report on the lock: its id is in the table, or a slot took it. The table is read and
   filled without a lock (each slot alone is atomic; a duplicate of one thread's id only wastes a slot). */
static int pm_named_admit(PmNamed* c) {
    uint64_t t = plat_tid(), none;
    uint32_t i, n = atomic_load_explicit(&c->nthreads, memory_order_acquire);
    if (n > PM_TRACY_THREADS) n = PM_TRACY_THREADS;
    for (i = 0; i < n; i++)
        if (atomic_load_explicit(&c->tid[i], memory_order_relaxed) == t) return 1;
    if (n >= PM_TRACY_THREADS) return 0; /* the pane's cap */
    for (; i < PM_TRACY_THREADS; i++) {
        none = 0;
        if (atomic_compare_exchange_strong_explicit(&c->tid[i], &none, t, memory_order_acq_rel, memory_order_acquire)) {
            if (i >= n) atomic_store_explicit(&c->nthreads, i + 1, memory_order_release);
            return 1;
        }
        if (none == t) return 1; /* a racing insert of this thread's own id took the slot first */
    }
    return 0;
}
static void pm_named_attach(PMutex* m, const char* name, const PmTracy* t) {
    PmNamed* c;
    if (atomic_load_explicit(&m->tracy, memory_order_acquire)) return;
    c = malloc(sizeof *c);
    if (!c) return;
    c->l = t->make(name);
    atomic_store_explicit(&c->nthreads, 0, memory_order_relaxed);
    memset(c->tid, 0, sizeof c->tid);
    atomic_store_explicit(&m->tracy, c, memory_order_release);
}
void pm_tracy_register(const PmTracy* t) {
    atomic_store_explicit(&g_pm_tracy, t, memory_order_release);
    unsigned n = atomic_load_explicit(&g_pm_npending, memory_order_acquire);
    for (unsigned i = 0; i < n && i < PM_PENDING; i++)
        pm_named_attach(g_pm_pending[i].m, g_pm_pending[i].name, t);
    atomic_store_explicit(&g_pm_npending, 0, memory_order_release);
    /* last, so a pm_lock that finds the flag open sees a reporter and every lock already attached */
    atomic_store_explicit(&g_pm_tracy_on, 1, memory_order_release);
}
void pm_lock_announce(PMutex* m, const char* name) {
    const PmTracy* t = atomic_load_explicit(&g_pm_tracy, memory_order_acquire);
    unsigned n;
    if (atomic_load_explicit(&m->tracy, memory_order_acquire)) return; /* once-only: one context a lock */
    /* kept for a report, which names a lock that has stopped: the pending table below is emptied at register */
    n = atomic_fetch_add_explicit(&g_pm_named_n, 1, memory_order_acq_rel);
    if (n < PM_NAMED_MAX) {
        g_pm_named[n].name = name;
        atomic_store_explicit(&g_pm_named[n].m, m, memory_order_release);
    } else {
        atomic_store_explicit(&g_pm_named_n, PM_NAMED_MAX, memory_order_release);
    }
    if (t) {
        pm_named_attach(m, name, t);
        return;
    }
    /* claimed by the count the add returns, never a re-read: two threads announcing at once each keep their
       own slot, and no slot is written that the register would then walk past */
    n = atomic_fetch_add_explicit(&g_pm_npending, 1, memory_order_acq_rel);
    if (n < PM_PENDING) {
        g_pm_pending[n].m = m;
        g_pm_pending[n].name = name;
        return;
    }
    /* the runtime names seven locks in all; the count is clamped so the register stops with the table's own */
    atomic_store_explicit(&g_pm_npending, PM_PENDING, memory_order_release);
}
static PmNamed* pm_named(const PMutex* m) { return atomic_load_explicit(&m->tracy, memory_order_acquire); }

#if defined(_WIN32)
/* ================================================================ mutexes */
void pm_init(PMutex* m) {
    atomic_store_explicit(&m->tracy, NULL, memory_order_relaxed);
    InitializeSRWLock(&m->l);
}
/* The mutex must be quiescent when this runs (see pm_destroy below). */
void pm_destroy(PMutex* m) {
    PmNamed* c = atomic_exchange_explicit(&m->tracy, NULL, memory_order_acq_rel);
    if (c) {
        const PmTracy* t = atomic_load_explicit(&g_pm_tracy, memory_order_acquire);
        if (t) t->free(c->l);
        free(c); /* the wrapper is this module's, the lock context the profiler's */
    }
}
/* The three gates read g_pm_tracy_on once and take the plain path while it is closed. An announce that lands
   while a lock is being taken is read again after it is held, so the release never finds no obtain to pair
   with. */
void pm_lock(PMutex* m) {
    if (!atomic_load_explicit(&g_pm_tracy_on, memory_order_relaxed)) {
        AcquireSRWLockExclusive(&m->l);
        return;
    }
    PmNamed* c = pm_named(m);
    if (TryAcquireSRWLockExclusive(&m->l)) {
        if (!c) c = pm_named(m);
        if (c && pm_named_admit(c))
            atomic_load_explicit(&g_pm_tracy, memory_order_relaxed)
                ->try_lock(c->l, 1); /* the count the release balances */
        return;
    }
    if (c && pm_named_admit(c)) atomic_load_explicit(&g_pm_tracy, memory_order_relaxed)->wait(c->l);
    pm_wait_note(m, __builtin_return_address(0), 0);
    AcquireSRWLockExclusive(&m->l);
    if (c && pm_named_admit(c)) atomic_load_explicit(&g_pm_tracy, memory_order_relaxed)->lock(c->l);
    pm_wait_note(NULL, NULL, 0);
}
void pm_unlock(PMutex* m) {
    PmNamed* c = atomic_load_explicit(&g_pm_tracy_on, memory_order_relaxed) ? pm_named(m) : NULL;
    /* reported while it is held, as Tracy's own Lockable does (BeforeUnlock): another thread's lock of it,
       once it is let go, reaches the profiler after this release */
    if (c && pm_named_admit(c)) atomic_load_explicit(&g_pm_tracy, memory_order_relaxed)->unlock(c->l);
    ReleaseSRWLockExclusive(&m->l);
}
int pm_trylock(PMutex* m) {
    int got = TryAcquireSRWLockExclusive(&m->l) != 0;
    if (!got || !atomic_load_explicit(&g_pm_tracy_on, memory_order_relaxed)) return got;
    PmNamed* c = pm_named(m);
    if (c && pm_named_admit(c)) atomic_load_explicit(&g_pm_tracy, memory_order_relaxed)->try_lock(c->l, 1);
    return got;
}

/* ================================================================ timer resolution */
/* The scheduler's default tick is 15.6 ms: asked once for 1 ms before the first timed wait (plat_sleep_ns's
   high-resolution timer needs none). winmm is loaded here so the runtime doesn't link it */
static _Atomic int g_period_asked;
void plat_timer_1ms(void) {
    HMODULE winmm;
    if (atomic_load_explicit(&g_period_asked, memory_order_acquire) ||
        atomic_exchange_explicit(&g_period_asked, 1, memory_order_acq_rel))
        return;
    winmm = LoadLibraryW(L"winmm.dll");
    if (winmm) {
        FARPROC f = GetProcAddress(winmm, "timeBeginPeriod");
        UINT(WINAPI * begin)(UINT);
        if (f) {
            memcpy(&begin, &f, sizeof begin);
            begin(1);
        }
    }
}

/* ================================================================ condition variables */
void pc_init(PCond* c) { InitializeConditionVariable(&c->c); }
void pc_signal(PCond* c) { WakeConditionVariable(&c->c); }
void pc_broadcast(PCond* c) { WakeAllConditionVariable(&c->c); }
static int cond_wait(PCond* c, PMutex* m, int64_t timeout_ns) {
    DWORD ms = INFINITE;
    if (timeout_ns >= 0) {
        /* whole milliseconds rounded up, in uint64_t so a timeout near INT64_MAX can't overflow, and kept below INFINITE
           so a long timeout neither wraps in the DWORD nor becomes a wait without end */
        uint64_t r = (uint64_t)timeout_ns / 1000000u + ((uint64_t)timeout_ns % 1000000u != 0);
        ms = r >= (uint64_t)INFINITE ? INFINITE - 1 : (DWORD)r;
        plat_timer_1ms();
    }
    if (SleepConditionVariableSRW(&c->c, &m->l, ms, 0)) return 0;
    return GetLastError() == ERROR_TIMEOUT;
}
/* the wait noted while it lasts, for a hang report (pm_waits) */
int pc_wait(PCond* c, PMutex* m, int64_t timeout_ns) {
    int r;
    pm_wait_note(m, __builtin_return_address(0), 1);
    r = cond_wait(c, m, timeout_ns);
    pm_wait_note(NULL, NULL, 0);
    return r;
}

void plat_wait_word(_Atomic uint32_t* w, uint32_t v, int64_t timeout_ns) {
    if (short_wait(w, v, timeout_ns)) return;
    DWORD ms = INFINITE;
    if (timeout_ns >= 0) {
        uint64_t r = (uint64_t)timeout_ns / 1000000u + ((uint64_t)timeout_ns % 1000000u != 0); /* as cond_wait rounds it */
        ms = r >= (uint64_t)INFINITE ? INFINITE - 1 : (DWORD)r;
        plat_timer_1ms();
    }
    WaitOnAddress(w, &v, sizeof v, ms);
}
void plat_wake_word(_Atomic uint32_t* w) { WakeByAddressAll(w); }
void plat_wake_word_one(_Atomic uint32_t* w) { WakeByAddressSingle(w); }

uint32_t plat_tid(void) { return (uint32_t)GetCurrentThreadId(); }
#else
/* ================================================================ mutexes */
void pm_init(PMutex* m) {
    atomic_store_explicit(&m->tracy, NULL, memory_order_relaxed);
    pthread_mutex_init(&m->l, NULL);
}
/* The mutex must be quiescent when this runs: a thread inside pm_lock reads m->tracy and the context it points
   at, and this frees both. Every lock is destroyed at exit, after the threads that used it have joined. */
void pm_destroy(PMutex* m) {
    PmNamed* c = atomic_exchange_explicit(&m->tracy, NULL, memory_order_acq_rel);
    if (c) {
        const PmTracy* t = atomic_load_explicit(&g_pm_tracy, memory_order_acquire);
        if (t) t->free(c->l);
        free(c);
    }
    pthread_mutex_destroy(&m->l);
}
void pm_lock(PMutex* m) {
    if (!atomic_load_explicit(&g_pm_tracy_on, memory_order_relaxed)) {
        pthread_mutex_lock(&m->l);
        return;
    }
    PmNamed* c = pm_named(m);
    if (pthread_mutex_trylock(&m->l) == 0) {
        if (!c) c = pm_named(m);
        if (c && pm_named_admit(c))
            atomic_load_explicit(&g_pm_tracy, memory_order_relaxed)
                ->try_lock(c->l, 1); /* the count the release balances */
        return;
    }
    if (c && pm_named_admit(c)) atomic_load_explicit(&g_pm_tracy, memory_order_relaxed)->wait(c->l);
    pm_wait_note(m, __builtin_return_address(0), 0);
    pthread_mutex_lock(&m->l);
    if (c && pm_named_admit(c)) atomic_load_explicit(&g_pm_tracy, memory_order_relaxed)->lock(c->l);
    pm_wait_note(NULL, NULL, 0);
}
void pm_unlock(PMutex* m) {
    PmNamed* c = atomic_load_explicit(&g_pm_tracy_on, memory_order_relaxed) ? pm_named(m) : NULL;
    /* reported while it is held, as Tracy's own Lockable does (BeforeUnlock): another thread's lock of it,
       once it is let go, reaches the profiler after this release */
    if (c && pm_named_admit(c)) atomic_load_explicit(&g_pm_tracy, memory_order_relaxed)->unlock(c->l);
    pthread_mutex_unlock(&m->l);
}
int pm_trylock(PMutex* m) {
    int got = pthread_mutex_trylock(&m->l) == 0;
    if (!got || !atomic_load_explicit(&g_pm_tracy_on, memory_order_relaxed)) return got;
    PmNamed* c = pm_named(m);
    if (c && pm_named_admit(c)) atomic_load_explicit(&g_pm_tracy, memory_order_relaxed)->try_lock(c->l, 1);
    return got;
}

/* ================================================================ condition variables */
void pc_init(PCond* c) {
#if defined(__APPLE__)
    pthread_cond_init(&c->c, NULL); /* Darwin has no clock attribute: timed waits are relative there */
#else
    pthread_condattr_t a;
    pthread_condattr_init(&a);
    pthread_condattr_setclock(&a, CLOCK_MONOTONIC); /* deadlines don't move when the wall clock is set */
    pthread_cond_init(&c->c, &a);
    pthread_condattr_destroy(&a);
#endif
}
void pc_signal(PCond* c) { pthread_cond_signal(&c->c); }
void pc_broadcast(PCond* c) { pthread_cond_broadcast(&c->c); }
static int cond_wait(PCond* c, PMutex* m, int64_t timeout_ns) {
    struct timespec ts;
    int r;
    if (timeout_ns < 0) {
        pthread_cond_wait(&c->c, &m->l);
        return 0;
    }
#if defined(__APPLE__)
    ts.tv_sec = (time_t)(timeout_ns / 1000000000);
    ts.tv_nsec = (long)(timeout_ns % 1000000000);
    r = pthread_cond_timedwait_relative_np(&c->c, &m->l, &ts);
#else
    {
        uint64_t sec;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        sec = (uint64_t)timeout_ns / 1000000000u;
        ts.tv_nsec += (long)((uint64_t)timeout_ns % 1000000000u);
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_nsec -= 1000000000L;
            sec++;
        }
        ts.tv_sec = (time_t)((uint64_t)ts.tv_sec + sec);
    }
    r = pthread_cond_timedwait(&c->c, &m->l, &ts);
#endif
    return r == ETIMEDOUT;
}
/* the wait noted while it lasts, for a hang report (pm_waits) */
int pc_wait(PCond* c, PMutex* m, int64_t timeout_ns) {
    int r;
    pm_wait_note(m, __builtin_return_address(0), 1);
    r = cond_wait(c, m, timeout_ns);
    pm_wait_note(NULL, NULL, 0);
    return r;
}

#if defined(__APPLE__)
/* libSystem's, which libc++'s atomic waits use too: the public os_sync_wait_on_address needs macOS 14.4 */
extern int __ulock_wait(uint32_t operation, void* addr, uint64_t value, uint32_t timeout_us);
extern int __ulock_wake(uint32_t operation, void* addr, uint64_t wake_value);
#define SNX_UL_COMPARE_AND_WAIT 1u
#define SNX_ULF_WAKE_ALL        0x100u
#define SNX_ULF_NO_ERRNO        0x1000000u
#endif
void plat_wait_word(_Atomic uint32_t* w, uint32_t v, int64_t timeout_ns) {
    if (short_wait(w, v, timeout_ns)) return;
#if defined(__linux__)
    struct timespec ts;
    if (timeout_ns >= 0) {
        ts.tv_sec = (time_t)(timeout_ns / 1000000000);
        ts.tv_nsec = (long)(timeout_ns % 1000000000);
    }
    syscall(SYS_futex, w, FUTEX_WAIT_PRIVATE, v, timeout_ns >= 0 ? &ts : NULL, NULL, 0);
#elif defined(__FreeBSD__)
    struct _umtx_time ut = {0};
    if (timeout_ns < 0) {
        _umtx_op(w, UMTX_OP_WAIT_UINT_PRIVATE, v, NULL, NULL);
        return;
    }
    ut._timeout.tv_sec = (time_t)(timeout_ns / 1000000000);
    ut._timeout.tv_nsec = (long)(timeout_ns % 1000000000);
    ut._clockid = CLOCK_MONOTONIC;
    _umtx_op(w, UMTX_OP_WAIT_UINT_PRIVATE, v, (void*)(uintptr_t)sizeof ut, &ut);
#elif defined(__NetBSD__)
    /* NetBSD's __futex takes Linux's operations, a relative timeout for FUTEX_WAIT included */
    struct timespec ts;
    if (timeout_ns >= 0) {
        ts.tv_sec = (time_t)(timeout_ns / 1000000000);
        ts.tv_nsec = (long)(timeout_ns % 1000000000);
    }
    syscall(SYS___futex, w, FUTEX_WAIT | FUTEX_PRIVATE_FLAG, v, timeout_ns >= 0 ? &ts : NULL, NULL, 0, 0);
#else
    /* 0 waits without limit: a timeout is at least a microsecond, and at most what the 32 bits hold */
    uint64_t us = timeout_ns < 0 ? 0 : (uint64_t)timeout_ns / 1000u + 1u;
    __ulock_wait(SNX_UL_COMPARE_AND_WAIT | SNX_ULF_NO_ERRNO, w, v, us > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)us);
#endif
}
void plat_wake_word(_Atomic uint32_t* w) {
#if defined(__linux__)
    syscall(SYS_futex, w, FUTEX_WAKE_PRIVATE, INT_MAX, NULL, NULL, 0);
#elif defined(__FreeBSD__)
    _umtx_op(w, UMTX_OP_WAKE_PRIVATE, INT_MAX, NULL, NULL);
#elif defined(__NetBSD__)
    syscall(SYS___futex, w, FUTEX_WAKE | FUTEX_PRIVATE_FLAG, INT_MAX, NULL, NULL, 0, 0);
#else
    __ulock_wake(SNX_UL_COMPARE_AND_WAIT | SNX_ULF_WAKE_ALL | SNX_ULF_NO_ERRNO, w, 0);
#endif
}
void plat_wake_word_one(_Atomic uint32_t* w) {
#if defined(__linux__)
    syscall(SYS_futex, w, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0);
#elif defined(__FreeBSD__)
    _umtx_op(w, UMTX_OP_WAKE_PRIVATE, 1, NULL, NULL);
#elif defined(__NetBSD__)
    syscall(SYS___futex, w, FUTEX_WAKE | FUTEX_PRIVATE_FLAG, 1, NULL, NULL, 0, 0);
#else
    __ulock_wake(SNX_UL_COMPARE_AND_WAIT | SNX_ULF_NO_ERRNO, w, 0);
#endif
}

uint32_t plat_tid(void) {
    /* kept per thread: vk_lock asks it on every acquire, thousands of times a frame in one game, and on Linux each was
       a system call */
    if (!t_pm.tid) {
#if defined(__linux__)
        t_pm.tid = (uint32_t)syscall(SYS_gettid);
#elif defined(__APPLE__)
        uint64_t t = 0;
        pthread_threadid_np(NULL, &t);
        t_pm.tid = (uint32_t)t;
#elif defined(__FreeBSD__)
        t_pm.tid = (uint32_t)pthread_getthreadid_np();
#else
        t_pm.tid = (uint32_t)(uintptr_t)pthread_self();
#endif
    }
    return t_pm.tid;
}
#endif

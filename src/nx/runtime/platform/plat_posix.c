/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* The platform layer on Linux, Android, FreeBSD and Apple systems: threads, condition variables, the guest's address
   space with written-page tracking, the environment and the crash handler
   (plat_sdl.c has the libraries and path queries, common/platform the clocks, sleeping and files) */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE /* REG_RIP, pipe2 */
#endif
#include "nx/runtime/platform/plat.h"
#include "common/utilities/bits.h"
#include "common/platform/vm.h"
#include "common/utilities/run_mark.h"
#include "nx/runtime/main.h"
#include "nx/runtime/nce/nce.h"
#include "nx/runtime/platform/log.h"
#include "nx/runtime/platform/tracy.h"
#include "snx_settings.h"
#include <SDL3/SDL_thread.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <TargetConditionals.h>
#include <sys/ucontext.h>
#if !TARGET_OS_IPHONE
#include <IOKit/ps/IOPowerSources.h>
#endif
#else
#include <ucontext.h>
#endif
#if defined(__FreeBSD__)
#include <sys/types.h>
#include <sys/umtx.h>
#endif
#if defined(__linux__)
#include <linux/falloc.h>
#include <linux/fs.h>
#include <linux/futex.h>
#include <linux/netlink.h>
#include <linux/userfaultfd.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#if defined(__aarch64__)
#include <asm/sigcontext.h> /* the signal frame's ESR record (context_write) */
#endif
#if !defined(__ANDROID__) && defined(__has_include)
#if __has_include(<linux/udmabuf.h>)
#include <linux/udmabuf.h> /* plat_gpu_buffer_dmabuf */
#define SNX_UDMABUF 1
#endif
#endif
#endif
#include <dlfcn.h> /* Android's libnativewindow (plat_gpu_buffer) */
#include <stdatomic.h>
#if defined(__ANDROID__)
#include <android/hardware_buffer.h>
#include <jni.h>
#include <sys/system_properties.h>
#endif
#if defined(__APPLE__)
#include <mach/mach.h>
#endif
#if defined(__APPLE__) || defined(__FreeBSD__)
#include <sys/sysctl.h>
#endif
#if defined(__FreeBSD__)
#include <sys/types.h>
#include <sys/umtx.h>
#endif
#if defined(__NetBSD__)
#include <sys/futex.h>
#include <sys/syscall.h>
#endif

#ifndef MAP_NORESERVE
#define MAP_NORESERVE 0 /* FreeBSD never reserves swap for a mapping */
#endif
#ifndef MAP_ANONYMOUS
#define MAP_ANONYMOUS MAP_ANON
#endif

/* ================================================================ threads */
/* touches t_plat_posix, which the fault handlers use, before the thread can fault */
static void wp_thread_start(void);
/* what each thread plat_thread starts (common/platform/thread.c) does here: the fault handlers' state touched before it
   can fault, and SDL's per-thread state (plat_sdl.c's calls set its error text) ended with it. A constructor, so it is
   in place before any thread, in the runtime and in each test that compiles this file */
static void sdl_thread_end(void) { SDL_CleanupTLS(); }
[[gnu::constructor]] static void plat_posix_threads(void) {
    static const PThreadHooks hooks = {wp_thread_start, sdl_thread_end};
    plat_thread_hooks(&hooks);
}

/* ================================================================ the host's power source */
/* the watcher's thread marks this; the main thread takes it, so only there does the runtime ask SDL for the new state */
static _Atomic int g_power_changed;
void plat_power_mark_changed(void) { atomic_store_explicit(&g_power_changed, 1, memory_order_release); }
int plat_power_take_change(void) { return atomic_exchange_explicit(&g_power_changed, 0, memory_order_acq_rel); }
#if !defined(__ANDROID__)
int plat_trim_level_take(void) { return -1; } /* Android's alone */
#endif
#if defined(__linux__) && !defined(__ANDROID__)
/* The kernel's uevents on NETLINK_KOBJECT_UEVENT: a power_supply change (the charger in or out) marks the change. The
   thread blocks in recv, so nothing polls the state */
static void power_watch_thread(void* arg) {
    int fd = (int)(intptr_t)arg;
    char buf[4096];
    SNX_THREAD_NAME("power watch");
    for (;;) {
        ssize_t n = recv(fd, buf, sizeof buf, 0);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            break;
        }
        if (memmem(buf, (size_t)n, "SUBSYSTEM=power_supply", 23)) plat_power_mark_changed();
    }
    close(fd);
}
int plat_power_watch(void) {
    static int started;
    struct sockaddr_nl sa;
    int fd;
    if (started) return 0;
    fd = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC, NETLINK_KOBJECT_UEVENT);
    if (fd < 0) return -1;
    memset(&sa, 0, sizeof sa);
    sa.nl_family = AF_NETLINK;
    sa.nl_groups = 1;
    if (bind(fd, (struct sockaddr*)&sa, sizeof sa)) {
        close(fd);
        return -1;
    }
    if (plat_thread(power_watch_thread, (void*)(intptr_t)fd, 0)) {
        close(fd);
        return -1;
    }
    started = 1;
    return 0;
}
#elif defined(__ANDROID__)
/* GameActivity's receiver calls this when the charger comes or goes */
JNIEXPORT void JNICALL Java_org_scarletnx_GameActivity_nativePowerChanged(JNIEnv* env, jobject thiz);
JNIEXPORT void JNICALL Java_org_scarletnx_GameActivity_nativePowerChanged(JNIEnv* env, jobject thiz) {
    (void)env;
    (void)thiz;
    plat_power_mark_changed();
}
int plat_power_watch(void) { return 0; } /* the receiver is registered with the activity */
/* GameActivity's onTrimMemory, with its level, before SDL's low memory event that carries none */
static _Atomic int g_trim_level = -1;
JNIEXPORT void JNICALL Java_org_scarletnx_GameActivity_nativeTrimMemory(JNIEnv* env, jobject thiz, jint level);
JNIEXPORT void JNICALL Java_org_scarletnx_GameActivity_nativeTrimMemory(JNIEnv* env, jobject thiz, jint level) {
    (void)env;
    (void)thiz;
    atomic_store_explicit(&g_trim_level, (int)level, memory_order_release);
}
int plat_trim_level_take(void) { return atomic_exchange_explicit(&g_trim_level, -1, memory_order_acq_rel); }
#elif defined(__APPLE__) && TARGET_OS_IPHONE
/* iOS's battery state notification is in apple.m, which the app links */
[[gnu::weak]] extern int snx_apple_power_watch(void);
int plat_power_watch(void) { return snx_apple_power_watch ? snx_apple_power_watch() : -1; }
#elif defined(__APPLE__)
/* macOS's IOKit power source run loop: the thread blocks in the run loop, so nothing polls the state */
static void apple_power_changed(void* context) {
    (void)context;
    plat_power_mark_changed();
}
static void apple_power_thread(void* arg) {
    CFRunLoopSourceRef source = IOPSNotificationCreateRunLoopSource(apple_power_changed, NULL);
    (void)arg;
    SNX_THREAD_NAME("power watch");
    if (!source) return;
    CFRunLoopAddSource(CFRunLoopGetCurrent(), source, kCFRunLoopDefaultMode);
    CFRunLoopRun();
}
int plat_power_watch(void) {
    if (plat_thread(apple_power_thread, NULL, 0)) return -1;
    return 0;
}
#else
int plat_power_watch(void) { return -1; } /* no watcher here: the caller polls */
#endif
#if defined(__linux__) && !defined(__ANDROID__)
/* The kernel's pressure stall information for memory: the trigger wakes the thread when the system's tasks together
   waited for memory past PSI_TRIGGER's share of a window, the thrashing before the OOM killer ends a process with no
   signal it can catch. 2 s is the shortest window a process without privileges may ask; a kernel before 6.5 refuses
   that, and one built without PSI has no file */
#define PSI_FILE    "/proc/pressure/memory"
#define PSI_TRIGGER "some 200000 2000000" /* 0.2 s of stall in a window of 2 s */
static int (*g_psi_say)(const char* why); /* set while the watch runs */
static void psi_thread(void* arg) {
    int fd = (int)(intptr_t)arg;
    SNX_THREAD_NAME("memory pressure");
    for (;;) {
        struct pollfd p = {fd, POLLPRI, 0};
        char now[256], why[320];
        ssize_t n;
        if (poll(&p, 1, -1) < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (p.revents & (POLLERR | POLLNVAL)) break;
        /* the file's first line, the pressure now: "some avg10=... avg60=... avg300=... total=..." */
        n = pread(fd, now, sizeof now - 1, 0);
        now[n > 0 ? n : 0] = 0;
        now[strcspn(now, "\n")] = 0;
        snprintf(why, sizeof why,
                 "the system's tasks waited for memory 0.2 s of 2 s, Linux's pressure trigger \"" PSI_TRIGGER
                 "\" (now %s)",
                 now[0] ? now : "unread");
        if (!g_psi_say(why)) break;
    }
    close(fd);
}
int plat_memory_watch(int (*say)(const char* why)) {
    static const char trigger[] = PSI_TRIGGER;
    char why[256];
    int fd;
    if (g_psi_say) return 0;
    fd = open(PSI_FILE, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0 || write(fd, trigger, sizeof trigger) < 0) {
        snx_os_error(why, sizeof why);
        LOG("memory: no watch of the system's memory pressure: " PSI_FILE " %s: %s\n",
            fd < 0 ? "does not open" : "refuses the trigger \"" PSI_TRIGGER "\"", why);
        if (fd >= 0) close(fd);
        return -1;
    }
    g_psi_say = say;
    if (plat_thread(psi_thread, (void*)(intptr_t)fd, 0)) {
        snx_os_error(why, sizeof why);
        LOG("memory: no watch of the system's memory pressure: its thread does not start: %s\n", why);
        g_psi_say = NULL;
        close(fd);
        return -1;
    }
    return 0;
}
#else
int plat_memory_watch(int (*say)(const char* why)) {
    (void)say;
    return -1;
}
#endif
#if defined(__linux__) && !defined(__ANDROID__)
/* the text after "key" (and a '=' or ':' with the spaces around it) on the first line of path that starts with it,
   unquoted; out empty when there's none */
static void file_value(const char* path, const char* key, char* out, size_t cap) {
    char line[512];
    size_t k = strlen(key), n;
    FILE* f = fopen(path, "r");
    out[0] = 0;
    if (!f) return;
    while (fgets(line, sizeof line, f)) {
        char* v = line + k;
        if (strncmp(line, key, k)) continue;
        while (*v == ' ' || *v == '\t') v++;
        if (*v != '=' && *v != ':') continue;
        v++;
        while (*v == ' ' || *v == '\t' || *v == '"') v++;
        n = strcspn(v, "\"\n");
        if (n >= cap) n = cap - 1;
        memcpy(out, v, n);
        out[n] = 0;
        break;
    }
    fclose(f);
}
#endif
#if defined(__APPLE__) || defined(__FreeBSD__)
static void sysctl_text(const char* name, char* out, size_t cap) {
    size_t n = cap;
    if (sysctlbyname(name, out, &n, NULL, 0) || !n) n = 1;
    out[n < cap ? n - 1 : cap - 1] = 0;
}
#endif
void plat_system_info(char* out, size_t cap) {
    char os[128] = {0}, cpu[128] = {0}, *c = cpu;
    struct utsname u;
    unsigned long long ram = 0;
    long threads = sysconf(_SC_NPROCESSORS_ONLN);
    size_t n;
    if (uname(&u)) memset(&u, 0, sizeof u);
#if defined(__APPLE__)
    {
        char v[32];
        size_t len = sizeof ram;
        sysctl_text("kern.osproductversion", v, sizeof v);
        snprintf(os, sizeof os, "%s %s (Darwin %s)", TARGET_OS_IPHONE ? "iOS" : "macOS", v, u.release);
        sysctl_text("machdep.cpu.brand_string", cpu, sizeof cpu);
        if (sysctlbyname("hw.memsize", &ram, &len, NULL, 0)) ram = 0;
    }
#else
#if defined(__ANDROID__)
    {
        char v[PROP_VALUE_MAX] = {0};
        __system_property_get("ro.build.version.release", v);
        snprintf(os, sizeof os, "Android %s (Linux %s)", v, u.release);
        __system_property_get("ro.soc.model", cpu);
    }
#elif defined(__linux__)
    {
        char name[96];
        file_value("/etc/os-release", "PRETTY_NAME", name, sizeof name);
        if (!name[0]) file_value("/usr/lib/os-release", "PRETTY_NAME", name, sizeof name);
        snprintf(os, sizeof os, "%s (Linux %s)", name[0] ? name : "Linux", u.release);
        file_value("/proc/cpuinfo", "model name", cpu, sizeof cpu); /* x86's; Arm's /proc/cpuinfo names no model */
    }
#else
    snprintf(os, sizeof os, "%s %s", u.sysname, u.release);
#if defined(__FreeBSD__)
    sysctl_text("hw.model", cpu, sizeof cpu);
#endif
#endif
    {
        long pages = sysconf(_SC_PHYS_PAGES), page = sysconf(_SC_PAGESIZE);
        if (pages > 0 && page > 0) ram = (unsigned long long)pages * (unsigned long long)page;
    }
#endif
    while (*c == ' ') c++; /* some CPUs pad their brand string */
    for (n = strlen(c); n && c[n - 1] == ' '; n--) c[n - 1] = 0;
    snprintf(out, cap, "%s%s%s, %ld threads, %llu GB RAM", os, *c ? ", " : "", c, threads > 0 ? threads : 0,
             (ram + (512ull << 20)) >> 30);
}
void plat_exit_now(int code) {
    fflush(NULL);
    snx_run_mark_end(); /* an exit: _exit runs no atexit handler */
    _exit(code);
}

/* ================================================================ the guest's address space */
/* Written-page tracking (Linux 6.7 and later): the reservation is registered with a userfaultfd in asynchronous
   write-protect mode, so the kernel unprotects a page on its first write (the guest's, or a read() into guest memory)
   with no handler thread, and PAGEMAP_SCAN lists the written pages and protects them again in one call. The
   userfaultfd is kept open for the whole run; only the ranges a cache scans are ever protected again. Registration
   belongs to a mapping: a range mapped again with MAP_FIXED (the alias pool's, below) is registered again, or a scan
   over it fails. g_pagemap goes back to -1 when that fails, so every scan says -1 and the caches compare contents */
static _Atomic int g_pagemap = -1;
/* PROT_EXEC on all of the guest's memory, when its code runs natively (NCE, plat_vm_reserve_at), else 0 */
static int g_vm_exec;
#if defined(__linux__) && defined(PAGEMAP_SCAN) && defined(UFFD_FEATURE_WP_ASYNC) && defined(UFFD_USER_MODE_ONLY)
#define SNX_UFFD 1
static int g_uffd = -1;
#if defined(UFFD_FEATURE_MINOR_SHMEM) && defined(UFFDIO_CONTINUE)
#define SNX_UFFD_MINOR 1
#endif
#endif

#if SNX_UFFD_MINOR
static int g_uffd_minor; /* the userfaultfd takes minor faults on shared memory: traps work (plat_trap_init) */
#endif
static int g_uffd_minor_on(void) {
#if SNX_UFFD_MINOR
    return g_uffd_minor;
#else
    return 0;
#endif
}

static int ww_register(u8* p, u64 size) {
#if SNX_UFFD
    struct uffdio_register reg;
    if (g_uffd < 0) return 0;
    memset(&reg, 0, sizeof reg);
    reg.range.start = (u64)(uintptr_t)p;
    reg.range.len = size;
    reg.mode = UFFDIO_REGISTER_MODE_WP;
    return ioctl(g_uffd, UFFDIO_REGISTER, &reg) ? -1 : 0;
#else
    (void)p;
    (void)size;
    return 0;
#endif
}

#if SNX_UFFD
/* a userfaultfd with these features (faults from user mode only: the unprivileged kind), or -1 */
static int uffd_open(u64 features) {
    struct uffdio_api api;
    long fd = syscall(SYS_userfaultfd, O_CLOEXEC | O_NONBLOCK | UFFD_USER_MODE_ONLY);
    if (fd < 0) return -1;
    memset(&api, 0, sizeof api);
    api.api = UFFD_API;
    api.features = features;
    if (ioctl((int)fd, UFFDIO_API, &api)) {
        close((int)fd);
        return -1;
    }
    return (int)fd;
}
#endif

/* One userfaultfd serves the written-page tracking and the traps (a mapping is registered with one at most). Without
   minor faults (before Linux 5.13) it does the tracking alone; write_tracking=2 leaves it the traps alone. Where it
   can't track writes, protection does (wp_init, below) */
static void wp_init(u8* p, u64 size, int track);
/* memory_traps=1: traps by protection (plat_trap_init) on a Linux whose userfaultfd could take them */
static int traps_by_signal(void) { return g_settings.memory_traps == 1; }
static int g_uffd_minor_on(void);
void plat_vm_track(u8* p, u64 size) {
    int by_signal = g_settings.write_tracking == 1, no_ww = g_settings.write_tracking == 2;
#if defined(__APPLE__)
    /* Auto compares contents on Apple rather than taking page protection: measured on an M5 with one game, the
       protection lost writes (a 3D layer frozen over a live UI for two minutes while the game ran) and ran at 6.6
       frames a second, where comparing contents stayed correct at 14.2, same save, same script. write_tracking=1
       still tracks writes by page protection, for its own diagnosis */
    if (!by_signal) no_ww = 1;
#endif
#if SNX_UFFD
    int fd = -1, pm;
    u64 wp = no_ww || by_signal ? 0 : UFFD_FEATURE_WP_ASYNC | UFFD_FEATURE_WP_UNPOPULATED;
#if SNX_UFFD_MINOR
    fd = uffd_open(wp | UFFD_FEATURE_MINOR_SHMEM | UFFD_FEATURE_THREAD_ID);
    g_uffd_minor = fd >= 0;
#endif
    if (fd < 0 && wp) fd = uffd_open(wp);
    if (fd >= 0) {
        g_uffd = fd; /* before any thread that reads it: mem_init runs on the main thread at startup */
        if (wp && !ww_register(p, size)) {
            pm = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
            if (pm >= 0) {
                atomic_store_explicit(&g_pagemap, pm, memory_order_relaxed);
                if (g_settings.write_tracking_hot_pages == 1)
                    WARN(
                        "memory: write_tracking_hot_pages=1 leaves pages hot only where page protection tracks the writes, "
                        "and userfaultfd tracks them here (write_tracking=0): no page is hot this run\n");
                if (traps_by_signal()) wp_init(p, size, 0); /* the states for the traps alone */
                return;
            }
            {
                struct uffdio_range r = {(u64)(uintptr_t)p, size};
                ioctl(g_uffd, UFFDIO_UNREGISTER, &r);
            }
        }
    }
#endif
    (void)by_signal;
    if (no_ww && g_settings.write_tracking_hot_pages == 1)
        WARN("memory: write_tracking_hot_pages=1 leaves pages hot only where page protection tracks the writes, and "
             "%s tracks none: no page is hot this run\n",
             g_settings.write_tracking == 2 ? "write_tracking=2" : "Apple's default (write_tracking=0)");
    /* the states also serve traps by protection, where userfaultfd's minor faults don't (plat_trap_init) */
    if (!no_ww || !g_uffd_minor_on() || traps_by_signal()) wp_init(p, size, !no_ww);
}
/* a range mapped again: registered again, or tracking off for the run (the pagemap stays open, as a scan on another
   thread may be using it) */
static void ww_remapped(u8* p, u64 size) {
    if (atomic_load_explicit(&g_pagemap, memory_order_acquire) < 0 || !ww_register(p, size)) return;
    atomic_store_explicit(&g_pagemap, -1, memory_order_release);
    WARN("memory: could not watch remapped guest memory for writes (error %d): caches compare contents now\n", errno);
}

/* Written-page tracking by protection, where the kernel tracks no writes (FreeBSD, Android, Linux before 6.7;
   write_tracking=1 takes it on Apple, which compares contents by default, and on a later Linux, to test it): a scan
   makes the written pages it reports read only, and the
   first write to one faults. The fault handler (wp_fault, on the faulting thread) makes the page writable again and
   notes it written, and the write goes on. Each host page of the reservation has a state byte: WP_MAPPED while the
   reservation's own protection lets it be written (committed, or a view of the pool), WP_CLEAN while no write came
   since a scan reported it, WP_PROT while the tracking holds it read only, and WP_LOCK while one thread changes its
   protection: a scan, a fault, or a mapping change (plat_vm_commit and the others), which the tracking's protection
   must not undo nor outlive. A page without WP_PROT is never WP_CLEAN. WP_ARMED marks a page a trap holds
   (plat_trap_arm): scans skip it, as Linux's skip a trapped range, since its consumers look the ownership up instead,
   and it reads as written once the trap lets it go. A system call doesn't fault into the handler:
   it fails with EFAULT on a read-only page, so the runtime opens what the kernel will write first (plat_ww_open), and
   scans leave those pages alone until it is done (plat_ww_close). Each run of protected pages is a mapping of its own
   to the kernel, and Linux limits a process's mappings (vm.max_map_count): there the tracking and the traps hold no
   more pages than half what the limit leaves free (a trap's pages count too, as their runs split mappings as well),
   and a written page past that reads as written at every scan. When a protection change fails for want of mappings
   anyway (ENOMEM: the rest of the process took more than the limit assumed), the budget comes down to half what is
   held then and the tracking lets every page it holds go (wp_shed), which only ever merges mappings */
#define WP_MAPPED 1u
#define WP_CLEAN  2u
#define WP_PROT   4u
#define WP_LOCK   8u
#define WP_ARMED  16u
#define WP_TRAP   32u /* inaccessible for a trap by protection (plat_trap_arm): a fault waits for its landing */
/* the states, a byte per host page of the reservation; NULL without this tracking or the traps' */
static _Atomic u8* _Atomic g_wp;
static int g_wp_track; /* scans are the states' (written-page tracking by protection) */
static u8* g_wp_base;
static u64 g_wp_pages;
static unsigned g_wp_shift; /* the host's page, log2 */
static _Atomic u64 g_wp_budget; /* atomic: pages the tracking and the traps may hold at once */
static _Atomic u64 g_wp_held;   /* atomic: pages they hold now (WP_PROT or WP_TRAP) */
static _Atomic u32 g_wp_opened; /* atomic: moves whenever pages become writable (a fault's, a mapping change's) */
/* Hot pages (write_tracking_hot_pages 1 or 2): a page the scans of its leaf report written WP_HOT_AFTER times in a row is left
   writable, and reported written by every scan after without its fault, as a page written in every epoch would be;
   at its WP_HOT_AFTER + WP_HOT_FOR-th report in a row it is protected again and counted from zero, so a page no longer
   written goes quiet. A scan that finds it unwritten, a trap or a mapping change starts its count over. Reporting a
   page written when it wasn't costs a cache a hash, but a render target's write-back a pixel: it keeps memory's bytes
   on the pages written since its baseline, so it protects its hot pages again first (plat_ww_cool). The count, a byte
   per host page, changes under the page's lock */
#define WP_HOT_AFTER 2
#define WP_HOT_FOR   32
static _Atomic u8* g_wp_hot;   /* the counts; NULL with write_tracking_hot_pages=0 */
static _Atomic u64 g_wp_hot_n; /* atomic: pages hot now (counted WP_HOT_AFTER or more) */
/* A mark per group of pages that a scan has something to do in: a page of it became written, or has a hot count. The
   scans read a state for each page of the leaves checks need, thousands in a scan and hundreds of thousands of scans
   a minute, with a few written pages in one group of twelve. The state of a page is stored before its mark, and a
   scan that takes in a whole group takes the mark before it reads the states: a write that a scan misses left a mark
   for the next one. A scan of a part of a group leaves the mark, for the pages it doesn't read. NULL: scans read
   every page */
#define WP_GROUP_SHIFT 6
#define WP_GROUP_MASK  (((u64)1 << WP_GROUP_SHIFT) - 1)
static _Atomic u8* g_wp_marks;
/* this thread's state. The fault handlers read it, so wp_thread_start touches it before the thread can fault: on
   Darwin a thread's first access to a _Thread_local variable may allocate, which a signal handler mustn't */
static _Thread_local struct {
    /* the address a fault on a writable page was let go again at, and g_wp_opened then */
    void* _Atomic wp_retried;
    _Atomic u32 wp_retried_at;
    void* _Atomic frz_retried; /* the address a thawed write was let go again at once (frozen_wait) */
    int freezing;              /* this thread froze the range frozen now (plat_freeze to plat_thaw) */
    /* and moved it with what the write tracking says of it kept (WwKept): the thaw's to keep */
    int frz_kept;
    int crashed;       /* this thread faulted already */
} t_plat_posix;
/* a range frozen while it is copied (plat_freeze, below) */
static u8* _Atomic g_frz_lo, *_Atomic g_frz_hi;
static _Atomic int g_frozen; /* a futex word: 1 while frozen */
static void fault_handler_install(void);
/* Ranges the kernel is writing now (plat_ww_open to plat_ww_close), which scans don't protect again. A slot is claimed
   (busy), filled, then published (its bit in g_ww_open_live) before any of its pages is opened, so a scan that locks
   such a page finds it published */
#define WW_OPEN_N 32
static _Atomic int g_ww_open_busy[WW_OPEN_N]; /* atomic: claimed */
static u8* g_ww_open_lo[WW_OPEN_N];
static u8* g_ww_open_hi[WW_OPEN_N];
static _Atomic u32 g_ww_open_live; /* atomic: the published slots, a bit each, read in one load */
typedef char snx_ww_open_in_a_word[WW_OPEN_N <= 32 ? 1 : -1];

static void wp_thread_start(void) {
    atomic_store_explicit(&t_plat_posix.wp_retried, NULL, memory_order_relaxed);
    atomic_store_explicit(&t_plat_posix.wp_retried_at, 0, memory_order_relaxed);
    atomic_store_explicit(&t_plat_posix.frz_retried, NULL, memory_order_relaxed);
    (void)plat_tid();
}

static u8 wp_lock(u64 i) {
    u8 s = atomic_load_explicit(&atomic_load_explicit(&g_wp, memory_order_relaxed)[i], memory_order_relaxed);
    for (;;) {
        if (s & WP_LOCK) { /* held by a scan, a mapping change or another fault, for one system call */
            sched_yield();
            s = atomic_load_explicit(&atomic_load_explicit(&g_wp, memory_order_relaxed)[i], memory_order_relaxed);
        } else if (atomic_compare_exchange_weak_explicit(&atomic_load_explicit(&g_wp, memory_order_relaxed)[i], &s,
                                                         (u8)(s | WP_LOCK), memory_order_acquire, memory_order_relaxed))
            return s;
    }
}
/* page i has something for the next scan to do */
static void wp_mark(u64 i) {
    if (g_wp_marks) atomic_store_explicit(&g_wp_marks[i >> WP_GROUP_SHIFT], 1, memory_order_seq_cst);
}
/* Every state but the lock's comes through here, so a page that becomes written can't miss its mark */
static void wp_unlock(u64 i, u8 s) {
    atomic_store_explicit(&atomic_load_explicit(&g_wp, memory_order_relaxed)[i], s, memory_order_release);
    if ((s & (WP_MAPPED | WP_CLEAN | WP_ARMED | WP_TRAP)) == WP_MAPPED) wp_mark(i);
}
/* page i's count starts over (its lock held) */
static void wp_hot_over(u64 i) {
    u8 n = g_wp_hot ? atomic_load_explicit(&g_wp_hot[i], memory_order_relaxed) : 0;
    if (!n) return;
    if (n >= WP_HOT_AFTER) atomic_fetch_sub_explicit(&g_wp_hot_n, 1, memory_order_relaxed);
    atomic_store_explicit(&g_wp_hot[i], 0, memory_order_relaxed);
}
/* page i, locked, written and about to be reported by a scan: 1 when it stays writable, hot; 0 when it is protected */
static int wp_hot_report(u64 i) {
    unsigned n;
    if (!g_wp_hot) return 0;
    n = atomic_load_explicit(&g_wp_hot[i], memory_order_relaxed) + 1u;
    if (n == WP_HOT_AFTER + WP_HOT_FOR) { /* protected again, and hot again only after WP_HOT_AFTER reports */
        wp_hot_over(i);
        return 0;
    }
    if (n == WP_HOT_AFTER) atomic_fetch_add_explicit(&g_wp_hot_n, 1, memory_order_relaxed);
    atomic_store_explicit(&g_wp_hot[i], (u8)n, memory_order_relaxed);
    wp_mark(i); /* the next scan must look: if the page isn't written then, its count starts over */
    return n >= WP_HOT_AFTER;
}
/* the host pages [*lo, *hi) of [p, p + size), within the reservation: 0, or -1 when there are none */
static int wp_pages(const u8* p, u64 size, u64* lo, u64* hi) {
    u64 mask = ((u64)1 << g_wp_shift) - 1, a, e, end = g_wp_pages << g_wp_shift;
    if (!atomic_load_explicit(&g_wp, memory_order_relaxed) || !size || p >= g_wp_base + end || p + size <= g_wp_base)
        return -1;
    a = p > g_wp_base ? (u64)(p - g_wp_base) : 0;
    e = (u64)(p + size - g_wp_base);
    if (e > end) e = end;
    *lo = a >> g_wp_shift;
    *hi = (e + mask) >> g_wp_shift;
    return 0;
}
/* locks the states of [p, p + size) for a change of the pages' protection that leaves them in state to (wp_let). A
   page without a state that gets none isn't locked: only mapping changes give one, and mem.c makes one at a time */
static void wp_hold(const u8* p, u64 size, u8 to) {
    u64 i, lo, hi;
    if (wp_pages(p, size, &lo, &hi)) return;
    for (i = lo; i < hi; i++)
        if (to || atomic_load_explicit(&atomic_load_explicit(&g_wp, memory_order_relaxed)[i], memory_order_relaxed))
            wp_lock(i);
}
/* the change wp_hold locked them for is done: the pages are in state to now (changed), or as they were but written:
   a change that failed partway (an mprotect, a mapping) may have made some writable */
static void trap_wake(void);
/* a page the tracking holds read only and unwritten, with no trap's part in it: the thaw of a range moved with its
   states kept leaves it so (plat_thaw) */
static int wp_quiet(u8 s) {
    return (s & (WP_MAPPED | WP_CLEAN | WP_PROT | WP_ARMED | WP_TRAP)) == (WP_MAPPED | WP_CLEAN | WP_PROT);
}
static void wp_let_but(const u8* p, u64 size, u8 to, int changed, int quiet_stay) {
    u64 i, lo, hi, freed = 0;
    int woken = 0;
    if (wp_pages(p, size, &lo, &hi)) return;
    /* before the first page is let go: a fault that finds one writable must find the count moved (wp_fault) */
    if (changed && to) atomic_fetch_add_explicit(&g_wp_opened, 1, memory_order_seq_cst);
    for (i = lo; i < hi; i++) {
        u8 s = atomic_load_explicit(&atomic_load_explicit(&g_wp, memory_order_relaxed)[i], memory_order_relaxed);
        if (!to && !s) continue;
        if (quiet_stay && wp_quiet(s)) {
            wp_unlock(i, (u8)(s & ~WP_LOCK));
            continue;
        }
        if (changed && (s & (WP_PROT | WP_TRAP))) freed++;
        if (changed && (s & WP_TRAP)) woken = 1;
        if (changed) wp_hot_over(i);
        wp_unlock(i, changed ? to : (u8)(s & ~(WP_LOCK | WP_CLEAN)));
    }
    if (freed) atomic_fetch_sub_explicit(&g_wp_held, freed, memory_order_relaxed);
    if (woken) trap_wake();
}
static void wp_let(const u8* p, u64 size, u8 to, int changed) { wp_let_but(p, size, to, changed, 0); }
/* the change wp_hold locked them for wrote none of them and left each page's protection as its state has it: the
   pages as they were, with to */
static void wp_let_same(const u8* p, u64 size, u8 to) {
    u64 i, lo, hi;
    if (wp_pages(p, size, &lo, &hi)) return;
    for (i = lo; i < hi; i++) {
        u8 s = atomic_load_explicit(&atomic_load_explicit(&g_wp, memory_order_relaxed)[i], memory_order_relaxed);
        if (!to && !s) continue;
        wp_unlock(i, (u8)((s & ~WP_LOCK) | to));
    }
}
/* whether a is in the range frozen now: the freeze's to answer (frozen_wait) */
static int frozen_at(const void* a) {
    return atomic_load_explicit(&g_frozen, memory_order_seq_cst) &&
           (const u8*)a >= atomic_load_explicit(&g_frz_lo, memory_order_acquire) &&
           (const u8*)a < atomic_load_explicit(&g_frz_hi, memory_order_acquire);
}
/* whether the kernel is writing page i now (plat_ww_open) */
static int wp_kernel_writing(u64 i) {
    u8* a = g_wp_base + (i << g_wp_shift);
    u8* e = a + ((u64)1 << g_wp_shift);
    for (u32 live = atomic_load_explicit(&g_ww_open_live, memory_order_seq_cst); live; live &= live - 1) {
        u32 k = snx_ctz32(live);
        if (g_ww_open_lo[k] < e && g_ww_open_hi[k] > a) return 1;
    }
    return 0;
}
/* a protection change failed for want of mappings: the budget comes down to half what is held, and every page the
   tracking holds read only is let go, which merges mappings and splits none (a run of them is whole mappings, but
   where it meets a frozen page: a run that fails is tried again once the others merged). Runs only atomics and
   mprotect, so a fault handler may call it, holding no page's lock */
static void wp_shed(void) {
    u64 i, run = 0, n = 0, k, pass;
    atomic_store_explicit(&g_wp_budget, atomic_load_explicit(&g_wp_held, memory_order_relaxed) / 2,
                          memory_order_relaxed);
    for (pass = 0; pass < 2; pass++)
        for (i = 0; i <= g_wp_pages; i++) {
            if (i < g_wp_pages &&
                (atomic_load_explicit(&atomic_load_explicit(&g_wp, memory_order_relaxed)[i], memory_order_relaxed) &
                 WP_PROT)) {
                if (wp_lock(i) & WP_PROT) {
                    if (!n) run = i;
                    n++;
                    continue;
                }
                wp_unlock(i, (u8)(atomic_load_explicit(&atomic_load_explicit(&g_wp, memory_order_relaxed)[i],
                                                       memory_order_relaxed) &
                                  ~WP_LOCK));
            }
            if (!n) continue;
            if (!mprotect(g_wp_base + (run << g_wp_shift), (size_t)(n << g_wp_shift), PROT_READ | PROT_WRITE | g_vm_exec)) {
                atomic_fetch_sub_explicit(&g_wp_held, n, memory_order_relaxed);
                atomic_fetch_add_explicit(&g_wp_opened, 1, memory_order_seq_cst);
                for (k = run; k < run + n; k++)
                    wp_unlock(k, (u8)((atomic_load_explicit(&atomic_load_explicit(&g_wp, memory_order_relaxed)[k],
                                                            memory_order_relaxed) &
                                       WP_ARMED) |
                                      WP_MAPPED));
            } else
                for (k = run; k < run + n; k++)
                    wp_unlock(k, (u8)(atomic_load_explicit(&atomic_load_explicit(&g_wp, memory_order_relaxed)[k],
                                                           memory_order_relaxed) &
                                      ~(WP_LOCK | WP_CLEAN)));
            n = 0;
        }
}
/* n more pages held, within the budget: 1, or 0 when it has no room for them */
static int wp_reserve(u64 n) {
    u64 held = atomic_load_explicit(&g_wp_held, memory_order_relaxed);
    do {
        if (held + n > atomic_load_explicit(&g_wp_budget, memory_order_relaxed)) return 0;
    } while (!atomic_compare_exchange_weak_explicit(&g_wp_held, &held, held + n, memory_order_relaxed,
                                                    memory_order_relaxed));
    return 1;
}
/* Traps by protection (Linux without userfaultfd's minor faults, or memory_traps=1): plat_trap_arm makes the
   pool pages inaccessible (WP_TRAP), and a guest access faults into the handler (wp_fault) on the faulting thread.
   That thread posts the page to the trap thread, which calls the fault callback in ordinary thread context, and waits
   in the handler, on a futex, until some trap lets pages go (g_trap_gen moves); then the access goes again, and faults
   again if its page is still held. The callback lands the page through the mirror and calls plat_trap_continue, which
   opens the pages. Nothing but atomics, mprotect and futexes runs in the handler */
static _Atomic int g_trap_signal;            /* plat_trap_* are this backend's */
static void (*_Atomic g_trap_told)(u32 tid); /* plat_trap_waiting's */
static void (*g_trap_cb)(u8* p, int write, u32 tid);
#define TRAP_RING 256u
typedef struct {
    u8* p;
    u32 tid;
    _Atomic u32 seq; /* seq: the Vyukov queue's turn */
    int write;
} TrapMsg;
static TrapMsg g_trap_ring[TRAP_RING];
static _Atomic u32 g_trap_head; /* atomic: the next slot a fault claims */
static u32 g_trap_tail;   /* the trap thread's */
static _Atomic u32 g_trap_posted; /* atomic, a futex word: moves with each message */
static _Atomic u32 g_trap_gen;    /* atomic, a futex word: moves when a trap lets pages go */
#define TRAP_WAITERS 256
static _Atomic u32 g_trap_waiting[TRAP_WAITERS]; /* atomic: the threads waiting in a trap, for plat_thread_in_fault */
static _Atomic u32 g_trap_unlisted; /* atomic: threads waiting with no room in that table, which makes it unsure */
/* What each listed waiter faulted at, for plat_dump_fault_thread: its handler waits on a futex, so /proc shows that
   wait's registers, not the access's. Written before the waiter posts its page, which the trap thread reads before it
   reports */
typedef struct {
    uintptr_t at, pc, sp, lr; /* lr: the return address a register holds (aarch64's x30), 0 where there is none */
} TrapWaitCtx;
static TrapWaitCtx g_trap_wait_ctx[TRAP_WAITERS];
static void context_frame(void* ctx, TrapWaitCtx* w);

/* A wait while *w is v, and the wake of every waiter on w: a futex on Linux, _umtx_op's private word waits on FreeBSD
   (both system calls, safe in a signal handler), else a yield. With the yield on FreeBSD the trap thread spun while
   nothing was posted, and each thread waiting in a trap too: in a racing game's race the trap thread held 44 to 87% of
   a core of six doing nothing */
static void trap_futex_wait(_Atomic u32* w, u32 v) {
#if defined(__linux__)
    syscall(SYS_futex, w, FUTEX_WAIT_PRIVATE, v, NULL, NULL, 0);
#elif defined(__FreeBSD__)
    _umtx_op(w, UMTX_OP_WAIT_UINT_PRIVATE, v, NULL, NULL);
#else
    (void)w, (void)v;
    sched_yield();
#endif
}
static void trap_futex_wake(_Atomic u32* w) {
#if defined(__linux__)
    syscall(SYS_futex, w, FUTEX_WAKE_PRIVATE, INT_MAX, NULL, NULL, 0);
#elif defined(__FreeBSD__)
    _umtx_op(w, UMTX_OP_WAKE_PRIVATE, INT_MAX, NULL, NULL);
#else
    (void)w;
#endif
}
/* in the handler: page i is held by a trap, faulted at a with the context ctx. Posts it and waits for a trap to let
   pages go */
static void trap_wait(u64 i, int write, void* a, void* ctx) {
    u32 gen = atomic_load_explicit(&g_trap_gen, memory_order_seq_cst), tid = plat_tid(), pos, k, none = 0;
    int slot = -1;
    TrapMsg* m;
    for (k = 0; k < TRAP_WAITERS && slot < 0; k++, none = 0)
        if (atomic_compare_exchange_strong_explicit(&g_trap_waiting[k], &none, tid, memory_order_acq_rel,
                                                    memory_order_relaxed))
            slot = (int)k;
    if (slot < 0)
        atomic_fetch_add_explicit(&g_trap_unlisted, 1, memory_order_acq_rel);
    else {
        g_trap_wait_ctx[slot].at = (uintptr_t)a;
        context_frame(ctx, &g_trap_wait_ctx[slot]);
    }
    for (;;) { /* a slot whose turn it is: a full ring waits for the trap thread */
        pos = atomic_load_explicit(&g_trap_head, memory_order_relaxed);
        m = &g_trap_ring[pos % TRAP_RING];
        k = atomic_load_explicit(&m->seq, memory_order_acquire);
        if (k == pos) {
            if (atomic_compare_exchange_weak_explicit(&g_trap_head, &pos, pos + 1, memory_order_relaxed,
                                                      memory_order_relaxed))
                break;
        } else if ((i32)(k - pos) < 0)
            sched_yield();
    }
    m->p = g_wp_base + (i << g_wp_shift);
    m->tid = tid;
    m->write = write;
    atomic_store_explicit(&m->seq, pos + 1, memory_order_release);
    atomic_fetch_add_explicit(&g_trap_posted, 1, memory_order_seq_cst);
    trap_futex_wake(&g_trap_posted);
    while (
        (atomic_load_explicit(&atomic_load_explicit(&g_wp, memory_order_relaxed)[i], memory_order_acquire) & WP_TRAP) &&
        atomic_load_explicit(&g_trap_gen, memory_order_seq_cst) == gen)
        trap_futex_wait(&g_trap_gen, gen);
    if (slot >= 0)
        atomic_store_explicit(&g_trap_waiting[slot], 0, memory_order_release);
    else
        atomic_fetch_sub_explicit(&g_trap_unlisted, 1, memory_order_release);
}
static void* trap_signal_thread(void* arg) {
    (void)arg;
    SNX_THREAD_NAME("memory traps");
    for (;;) {
        u32 seen = atomic_load_explicit(&g_trap_posted, memory_order_seq_cst);
        for (;;) {
            TrapMsg* m = &g_trap_ring[g_trap_tail % TRAP_RING];
            TrapMsg got;
            if (atomic_load_explicit(&m->seq, memory_order_acquire) != g_trap_tail + 1) break;
            got = *m;
            atomic_store_explicit(&m->seq, g_trap_tail + TRAP_RING, memory_order_release);
            g_trap_tail++;
            void (*told)(u32) = atomic_load_explicit(&g_trap_told, memory_order_acquire);
            if (told) told(got.tid);
            g_trap_cb(got.p, got.write, got.tid);
        }
        trap_futex_wait(&g_trap_posted, seen);
    }
    return NULL;
}

/* A fault at a, in the signal handler: 1 when it was the tracking's and the access may go again. A fault on a page the
   tracking doesn't hold but that is writable now was another thread's to open, between this fault and the lock: it
   goes again too. Only when it faults again at the same address with no page opened since is it not the
   tracking's (a page whose state is wrong, which must end the process rather than spin). A page that isn't mapped
   is never the tracking's */
static int wp_fault(void* a, int write, void* ctx) {
    _Atomic u8* w = atomic_load_explicit(&g_wp, memory_order_acquire);
    u64 i, page = (u64)1 << g_wp_shift;
    u8 s;
    if (!w || (u8*)a < g_wp_base || (u64)((u8*)a - g_wp_base) >> g_wp_shift >= g_wp_pages) return 0;
    i = (u64)((u8*)a - g_wp_base) >> g_wp_shift;
    s = wp_lock(i);
    if (frozen_at(a)) { /* the freeze holds it read only */
        wp_unlock(i, s);
        return 0;
    }
    if (s & WP_TRAP) { /* a trap's: lands on the trap thread, then the access goes again */
        wp_unlock(i, s);
        trap_wait(i, write, a, ctx);
        return 1;
    }
    if (!(s & WP_PROT)) {
        u32 opened = atomic_load_explicit(&g_wp_opened, memory_order_seq_cst);
        wp_unlock(i, s);
        if (!(s & WP_MAPPED) || (atomic_load_explicit(&t_plat_posix.wp_retried, memory_order_relaxed) == a &&
                                 atomic_load_explicit(&t_plat_posix.wp_retried_at, memory_order_relaxed) == opened))
            return 0;
        atomic_store_explicit(&t_plat_posix.wp_retried, a, memory_order_relaxed);
        atomic_store_explicit(&t_plat_posix.wp_retried_at, opened, memory_order_relaxed);
        return 1;
    }
    if (mprotect(g_wp_base + (i << g_wp_shift), (size_t)page, PROT_READ | PROT_WRITE | g_vm_exec)) {
        int why = errno;
        wp_unlock(i, s);
        if (why != ENOMEM) return 0;
        wp_shed(); /* opening one page splits a mapping: open them all, which splits none, and go again */
        return 1;
    }
    atomic_fetch_sub_explicit(&g_wp_held, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_wp_opened, 1, memory_order_seq_cst);
    wp_unlock(i, (u8)((s & WP_ARMED) | WP_MAPPED)); /* written, and writable */
    return 1;
}
/* the locked written pages [i, i + n): reported, and held read only when the budget allows */
static void wp_protect(u64 i, u64 n, void (*cb)(u8* p, u64 size)) {
    u8* a = g_wp_base + (i << g_wp_shift);
    u64 k, add = 0, len = n << g_wp_shift;
    u8 to;
    int shed = 0, prot_ok = 0, failed = 0;
    SNX_ZONE(z_protect, "plat page protect");
    for (k = i; k < i + n; k++)
        if (!(atomic_load_explicit(&atomic_load_explicit(&g_wp, memory_order_relaxed)[k], memory_order_relaxed) &
              WP_PROT))
            add++;
    if (!wp_reserve(add))
        to = 0; /* left writable, and written: reported again by the next scan */
    else if (mprotect(a, (size_t)len, PROT_READ | g_vm_exec)) {
        /* it may have changed part of the run: held, but written, so a fault opens it and the next scan tries again */
        to = WP_MAPPED | WP_PROT;
        shed = errno == ENOMEM;
        failed = !shed;
    } else {
        to = WP_MAPPED | WP_PROT | WP_CLEAN;
        prot_ok = 1;
    }
    /* 2: ENOMEM shed, 3: mprotect failed, 1: read only, 0: left writable */
    SNX_ZONE_VALUE(z_protect, shed ? 2 : failed ? 3 : to ? 1 : 0);
    if (prot_ok && n) SNX_PLOT("plat pages protected", (double)n);
    for (k = i; k < i + n; k++)
        wp_unlock(k, to ? to
                        : (u8)(atomic_load_explicit(&atomic_load_explicit(&g_wp, memory_order_relaxed)[k],
                                                    memory_order_relaxed) &
                               ~WP_LOCK));
    cb(a, len);
    if (shed) wp_shed();
}
static int wp_scan(u8* p, u64 size, void (*cb)(u8* p, u64 size)) {
    u64 i, lo, hi, run = 0, n = 0, page = (u64)1 << g_wp_shift;
    if (wp_pages(p, size, &lo, &hi)) return size ? -1 : 0;
    for (i = lo; i < hi; i++) {
        if (g_wp_marks && (i == lo || !(i & WP_GROUP_MASK))) { /* a group starts, or the first one's part of it */
            u64 group = i >> WP_GROUP_SHIFT, next = (group + 1) << WP_GROUP_SHIFT;
            if (!atomic_load_explicit(&g_wp_marks[group], memory_order_acquire)) {
                if (n) wp_protect(run, n, cb);
                n = 0;
                i = (next < hi ? next : hi) - 1;
                continue;
            }
            if (!(i & WP_GROUP_MASK) && next <= hi)
                (void)atomic_exchange_explicit(&g_wp_marks[group], 0, memory_order_seq_cst);
        }
        u8 s = atomic_load_explicit(&atomic_load_explicit(&g_wp, memory_order_relaxed)[i], memory_order_relaxed);
        if ((s & (WP_MAPPED | WP_CLEAN | WP_ARMED | WP_TRAP)) == WP_MAPPED) {
            s = wp_lock(i);
            /* written, and no system call writing it: locked until its run is protected */
            if ((s & (WP_MAPPED | WP_CLEAN | WP_ARMED | WP_TRAP)) == WP_MAPPED && !wp_kernel_writing(i)) {
                if (!wp_hot_report(i)) {
                    if (!n) run = i;
                    n++;
                    continue;
                }
                if (n) wp_protect(run, n, cb);
                n = 0;
                wp_unlock(i, s); /* hot: written, and left writable */
                cb(g_wp_base + (i << g_wp_shift), page);
                continue;
            }
            wp_unlock(i, s);
        } else if (g_wp_hot && atomic_load_explicit(&g_wp_hot[i], memory_order_relaxed)) {
            s = wp_lock(i); /* not written since the last scan, or a trap's: its count starts over */
            if ((s & (WP_MAPPED | WP_CLEAN | WP_ARMED | WP_TRAP)) != WP_MAPPED) wp_hot_over(i);
            wp_unlock(i, s);
        }
        if (n) wp_protect(run, n, cb);
        n = 0;
    }
    if (n) wp_protect(run, n, cb);
    return 0;
}
/* [p, p + size) armed for a trap, or let go by it (armed 0): written then, through the mirror, which the tracking
   doesn't see */
static void wp_armed(const u8* p, u64 size, int armed) {
    u64 i, lo, hi;
    if (wp_pages(p, size, &lo, &hi)) return;
    for (i = lo; i < hi; i++) {
        u8 s = wp_lock(i);
        wp_unlock(i, (u8)(armed ? s | WP_ARMED : s & ~(WP_ARMED | WP_CLEAN)));
    }
}
static void wp_init(u8* p, u64 size, int track) {
    u64 page = (u64)sysconf(_SC_PAGESIZE), budget = ~(u64)0;
    unsigned shift = 0;
    void* s;
    while (((u64)1 << shift) < page) shift++;
    s = mmap(NULL, (size_t)(size >> shift), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (s == MAP_FAILED) return;
#if defined(__linux__)
    {
        FILE* f = fopen("/proc/sys/vm/max_map_count", "r");
        unsigned long long limit = 0;
        if (f) {
            if (fscanf(f, "%llu", &limit) != 1) limit = 0;
            fclose(f);
        }
        /* 65530 by default; SteamOS and Arch raise it past a million, where the tracking has no limit of its own */
        if (limit && limit < (1u << 20)) budget = limit > 16384 ? (limit - 16384) / 2 : 0;
    }
#endif
    fault_handler_install();
    /* mem_init, on the main thread before any other: a later reservation (a test's) takes the tracking over */
    g_wp_base = p;
    g_wp_pages = size >> shift;
    g_wp_shift = shift;
    atomic_store_explicit(&g_wp_budget, budget, memory_order_relaxed);
    g_wp_track = track;
    if (track && g_settings.write_tracking_hot_pages) { /* 1, or 2 (Auto): on wherever protection tracks */
        void* h = mmap(NULL, (size_t)(size >> shift), PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (h == MAP_FAILED)
            WARN(
                "memory: write_tracking_hot_pages=%d needs %llu bytes for its counts, which mmap refused (error %d): no "
                "page is hot this run\n",
                g_settings.write_tracking_hot_pages, (unsigned long long)(size >> shift), errno);
        else {
            g_wp_hot = (_Atomic u8*)h;
            LOG("memory: hot pages (write_tracking_hot_pages=%d): a page written in %d scans in a row stays writable "
                "for %d\n",
                g_settings.write_tracking_hot_pages, WP_HOT_AFTER, WP_HOT_FOR);
        }
    }
    if (track) {
        void* m = mmap(NULL, (size_t)((size >> shift >> WP_GROUP_SHIFT) + 1), PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (m != MAP_FAILED) g_wp_marks = (_Atomic u8*)m;
    }
    wp_thread_start();
    atomic_store_explicit(&g_wp, (_Atomic u8*)s, memory_order_release);
}
/* whether [p, e) meets the range frozen now */
static int frozen_over(const u8* p, const u8* e) {
    return atomic_load_explicit(&g_frozen, memory_order_seq_cst) &&
           p < atomic_load_explicit(&g_frz_hi, memory_order_acquire) &&
           e > atomic_load_explicit(&g_frz_lo, memory_order_acquire);
}
static void frozen_until_thaw(const u8* p, const u8* e) {
    while (frozen_over(p, e)) { trap_futex_wait((_Atomic u32*)&g_frozen, 1); }
}
void plat_ww_open(u8* p, u64 size) {
    u64 i, lo, hi, run = 0, n = 0, k;
    int slot, mine;
    if (!g_wp_track || wp_pages(p, size, &lo, &hi)) return;
    /* a slot of the ranges scans leave alone, published before any page opens */
    for (;;) {
        for (slot = 0; slot < WW_OPEN_N; slot++) {
            int free = 0;
            if (atomic_compare_exchange_strong_explicit(&g_ww_open_busy[slot], &free, 1, memory_order_acquire,
                                                        memory_order_relaxed))
                break;
        }
        if (slot < WW_OPEN_N) break;
        sched_yield(); /* as many system calls writing guest memory at once as there are slots */
    }
    g_ww_open_lo[slot] = p;
    g_ww_open_hi[slot] = p + size;
    atomic_fetch_or_explicit(&g_ww_open_live, 1u << slot, memory_order_seq_cst);
    /* a range being moved (plat_freeze) takes the write when the move is done: opened now, the kernel would write
       the old pages, which the move has copied already. The thread that moves it writes at once, as its write is the
       move's own (plat_alias_read into the pages a failed move left), and waiting for its own thaw would never end */
    mine = t_plat_posix.freezing;
    if (!mine) frozen_until_thaw(p, p + size); /* the wait stays out of the zone */
    SNX_ZONE(z_wwopen, "plat ww open");
    SNX_ZONE_TEXT(z_wwopen, mine ? "own move" : "other thread");
    for (i = lo; i <= hi; i++) {
        /* every page locked, not only those held now: a scan that locked one before the range was published may be
           about to protect it, and holds it until it has */
        if (i < hi) {
            u8 s = wp_lock(i);
            if ((s & WP_PROT) && (mine || !frozen_at(g_wp_base + (i << g_wp_shift)))) {
                if (!n) run = i;
                n++;
                continue;
            }
            wp_unlock(i, s);
        }
        if (!n) continue;
        if (!mprotect(g_wp_base + (run << g_wp_shift), (size_t)(n << g_wp_shift), PROT_READ | PROT_WRITE | g_vm_exec)) {
            atomic_fetch_sub_explicit(&g_wp_held, n, memory_order_relaxed);
            atomic_fetch_add_explicit(&g_wp_opened, 1, memory_order_seq_cst);
            SNX_PLOT("plat pages opened", (double)n);
            for (k = run; k < run + n; k++)
                wp_unlock(k, (u8)((atomic_load_explicit(&atomic_load_explicit(&g_wp, memory_order_relaxed)[k],
                                                        memory_order_relaxed) &
                                   WP_ARMED) |
                                  WP_MAPPED));
        } else /* left for the system call to fail on, which it reports */
            for (k = run; k < run + n; k++)
                wp_unlock(k, (u8)(atomic_load_explicit(&atomic_load_explicit(&g_wp, memory_order_relaxed)[k],
                                                       memory_order_relaxed) &
                                  ~(WP_LOCK | WP_CLEAN)));
        n = 0;
    }
}
void plat_ww_close(u8* p, u64 size) {
    if (!g_wp_track || !atomic_load_explicit(&g_wp, memory_order_relaxed)) return;
    for (u32 live = atomic_load_explicit(&g_ww_open_live, memory_order_seq_cst); live; live &= live - 1) {
        u32 k = snx_ctz32(live);
        /* the bit this close took, so two closes of one range free two slots */
        if (g_ww_open_lo[k] == p && g_ww_open_hi[k] == p + size &&
            atomic_fetch_and_explicit(&g_ww_open_live, ~(1u << k), memory_order_seq_cst) & 1u << k) {
            atomic_store_explicit(&g_ww_open_busy[k], 0, memory_order_release);
            return;
        }
    }
}
int plat_ww_hot_in(const u8* p, u64 size) {
    u64 i, lo, hi;
    if (!g_wp_hot || !atomic_load_explicit(&g_wp_hot_n, memory_order_relaxed) || wp_pages(p, size, &lo, &hi)) return 0;
    for (i = lo; i < hi; i++)
        if (atomic_load_explicit(&g_wp_hot[i], memory_order_relaxed) >= WP_HOT_AFTER) return 1;
    return 0;
}
void plat_ww_cool(u8* p, u64 size, void (*cb)(u8* p, u64 size)) {
    u64 i, lo, hi, run = 0, n = 0;
    if (!g_wp_hot || !atomic_load_explicit(&g_wp_hot_n, memory_order_relaxed) || wp_pages(p, size, &lo, &hi)) return;
    /* each hot page locked, its count over, and protected in runs and reported (wp_protect), as a scan does */
    for (i = lo; i < hi; i++) {
        if (atomic_load_explicit(&g_wp_hot[i], memory_order_relaxed) >= WP_HOT_AFTER) {
            u8 s = wp_lock(i);
            wp_hot_over(i);
            if ((s & (WP_MAPPED | WP_CLEAN | WP_ARMED | WP_TRAP)) == WP_MAPPED && !wp_kernel_writing(i)) {
                if (!n) run = i;
                n++;
                continue;
            }
            wp_unlock(i, s);
        }
        if (n) wp_protect(run, n, cb);
        n = 0;
    }
    if (n) wp_protect(run, n, cb);
}

#if defined(__linux__) && defined(PAGEMAP_SCAN)
/* A trap letting pages go maps them (UFFDIO_CONTINUE) in minor mode, which PAGEMAP_SCAN skips, and then registers them
   for the write watch again, where they read as written: a thread writes them in between, and a scan then would stand
   for its write epoch without the write (gpu/vk: vk_written_since scans memory once an epoch). So a let-go waits for
   the scans running when it starts, and those that start after wait for it to end. Registered before they are mapped,
   the pages would read as written to a scan in between and again once mapped (the mapping drops the scan's marker),
   the second time as the CPU's write, not the landing's (vk_ww_landed) */
static _Atomic int g_ww_letgo; /* atomic: 1 while a let-go maps and registers pages */
static _Atomic int g_ww_scans; /* atomic: the scans running */
static void ww_scans_begin(void) {
    for (;;) {
        while (atomic_load_explicit(&g_ww_letgo, memory_order_seq_cst)) sched_yield();
        atomic_fetch_add_explicit(&g_ww_scans, 1, memory_order_seq_cst);
        if (!atomic_load_explicit(&g_ww_letgo, memory_order_seq_cst)) return;
        atomic_fetch_sub_explicit(&g_ww_scans, 1, memory_order_seq_cst); /* a let-go started first: it goes first */
    }
}
static void ww_scans_end(void) { atomic_fetch_sub_explicit(&g_ww_scans, 1, memory_order_seq_cst); }
#endif

/* What the written-page tracking says of a range kept across a move of its pages that keeps their bytes
   (plat_vm_share, plat_vm_unshare and plat_alias_map, on a range its caller froze). A mapping made again reads as
   written whole, and a move writes nothing: what took that report for the CPU's writes loaded a guest page over the
   pixels the GPU had drawn there and not yet written back, and a scan between an owner's move into the pool and its
   trap had the image stored there keep memory's bytes over its next store (memory/own.c's own_begin). The range stays
   read only from the freeze to plat_thaw, so no write comes between. The kernel's tracking: the pages a scan would report before the move are noted (written, a bit a page), no
   scan runs meanwhile (g_ww_letgo, as a trap's let-go holds them), and the others are protected again once the new
   mapping is registered. Tracking by protection keeps each page's state and protection through the move instead
   (wp_let_same) */
typedef struct {
    u64* written; /* NULL: nothing noted, and the range reads as written after the move */
    int held;     /* the scans wait */
} WwKept;
/* whether [p, p + size) is the range this thread froze (plat_freeze): it takes no write until plat_thaw */
static int frozen_whole(const u8* p, u64 size) {
    return t_plat_posix.freezing && p == atomic_load_explicit(&g_frz_lo, memory_order_relaxed) &&
           p + size == atomic_load_explicit(&g_frz_hi, memory_order_relaxed);
}
#if defined(__linux__) && defined(PAGEMAP_SCAN)
/* PAGEMAP_SCAN over [p, p + size) for the written pages: noted in written (a bit a page of page bytes), or with
   written NULL protected again, so that they read as unwritten. 0, or -1 with errno */
static int ww_walk_written(int pm, u8* p, u64 size, u64 page, u64* written) {
    struct page_region regions[64];
    u64 start = (u64)(uintptr_t)p, end = start + size;
    while (start < end) {
        struct pm_scan_arg arg = {.size = sizeof arg,
                                  .flags = written ? 0 : PM_SCAN_WP_MATCHING,
                                  .start = start,
                                  .end = end,
                                  .vec = (u64)(uintptr_t)regions,
                                  .vec_len = sizeof regions / sizeof *regions,
                                  .category_mask = PAGE_IS_WRITTEN,
                                  .return_mask = PAGE_IS_WRITTEN};
        const int n = ioctl(pm, PAGEMAP_SCAN, &arg);
        if (n < 0) return -1;
        for (int i = 0; written && i < n; i++)
            for (u64 a = regions[i].start; a < regions[i].end; a += page) {
                const u64 k = (a - (u64)(uintptr_t)p) / page;
                written[k >> 6] |= (u64)1 << (k & 63);
            }
        /* a full vector may have stopped the walk early: on from where it stopped */
        if ((u64)n < arg.vec_len || !arg.walk_end || arg.walk_end >= end) break;
        start = arg.walk_end;
    }
    return 0;
}
#endif
/* before the move of frozen [p, p + size): what a scan would report of it noted, and the scans held */
static WwKept ww_keep(u8* p, u64 size) {
    WwKept k = {NULL, 0};
#if defined(__linux__) && defined(PAGEMAP_SCAN)
    const u64 page = (u64)sysconf(_SC_PAGESIZE);
    const int pm = atomic_load_explicit(&g_pagemap, memory_order_acquire);
    int none = 0;
    /* the tracking whose scans answer (plat_ww_scan): by protection, its states are kept where they are */
    if (pm < 0 || (atomic_load_explicit(&g_wp, memory_order_acquire) && g_wp_track)) return k;
    while (
        !atomic_compare_exchange_strong_explicit(&g_ww_letgo, &none, 1, memory_order_seq_cst, memory_order_seq_cst)) {
        none = 0;
        sched_yield();
    }
    while (atomic_load_explicit(&g_ww_scans, memory_order_seq_cst)) sched_yield();
    k.held = 1;
    k.written = (u64*)calloc((size_t)((size / page + 63) / 64), sizeof *k.written);
    if (k.written && ww_walk_written(pm, p, size, page, k.written)) {
        const int why = errno;
        free(k.written);
        k.written = NULL;
        errno = why;
    }
    if (!k.written)
        WARN_LIMIT(4,
                   "memory: which pages of %llu KiB of guest memory were written could not be read before they moved "
                   "(error %d): all of them read as written at the next scan\n",
                   (unsigned long long)(size >> 10), errno);
#else
    (void)p, (void)size;
#endif
    return k;
}
/* after it, the new mapping registered: with moved, the pages noted unwritten read so again; the scans go on */
static void ww_kept(WwKept* k, u8* p, u64 size, int moved) {
#if defined(__linux__) && defined(PAGEMAP_SCAN)
    const u64 page = (u64)sysconf(_SC_PAGESIZE), pages = size / page;
    const int pm = atomic_load_explicit(&g_pagemap, memory_order_acquire);
    for (u64 i = 0, run = 0; k->written && moved && pm >= 0 && i <= pages; i++) {
        if (i < pages && !(k->written[i >> 6] >> (i & 63) & 1)) continue;
        if (i > run && ww_walk_written(pm, p + run * page, (i - run) * page, page, NULL))
            WARN_LIMIT(4,
                       "memory: %llu KiB of guest memory moved could not be watched for writes again (error %d): they "
                       "read as written at the next scan\n",
                       (unsigned long long)((i - run) * page >> 10), errno);
        run = i + 1;
    }
    free(k->written);
    k->written = NULL;
    if (k->held) atomic_store_explicit(&g_ww_letgo, 0, memory_order_seq_cst);
    k->held = 0;
#else
    (void)k, (void)p, (void)size, (void)moved;
#endif
}

int plat_ww_scan(u8* p, u64 size, void (*cb)(u8* p, u64 size)) {
    if (atomic_load_explicit(&g_wp, memory_order_acquire) && g_wp_track) return wp_scan(p, size, cb);
#if defined(__linux__) && defined(PAGEMAP_SCAN)
    struct page_region regions[64];
    struct pm_scan_arg arg;
    u64 mask = (u64)sysconf(_SC_PAGESIZE) - 1; /* the kernel's pages: PAGEMAP_SCAN wants its bounds on them */
    u64 start = (u64)(uintptr_t)p & ~mask, end = ((u64)(uintptr_t)p + size + mask) & ~mask;
    int pm = atomic_load_explicit(&g_pagemap, memory_order_acquire);
    if (pm < 0) return -1;
    ww_scans_begin();
    while (start < end) {
        int i, n;
        memset(&arg, 0, sizeof arg);
        arg.size = sizeof arg;
        /* no PM_SCAN_CHECK_WPASYNC: a range not registered for the write watch (an owned span, in minor mode for its
           trap: plat_trap_arm) is skipped rather than failing the scan with EPERM. Its consumers use the ownership
           map (docs/layers/gpu/ownership.md) */
        arg.flags = PM_SCAN_WP_MATCHING;
        arg.start = start;
        arg.end = end;
        arg.vec = (u64)(uintptr_t)regions;
        arg.vec_len = sizeof regions / sizeof *regions;
        arg.category_mask = PAGE_IS_WRITTEN;
        arg.return_mask = PAGE_IS_WRITTEN;
        n = ioctl(pm, PAGEMAP_SCAN, &arg);
        if (n < 0) {
            ww_scans_end();
            return -1;
        }
        for (i = 0; i < n; i++) cb((u8*)(uintptr_t)regions[i].start, regions[i].end - regions[i].start);
        /* a full vector may have stopped the walk early: go on from where it stopped */
        if ((u64)n < arg.vec_len || !arg.walk_end || arg.walk_end >= end) break;
        start = arg.walk_end;
    }
    ww_scans_end();
    return 0;
#else
    (void)p;
    (void)size;
    (void)cb;
    return -1;
#endif
}

static int g_host_page_said; /* plat_vm_page told why it refused host_page */
u64 plat_vm_page(void) {
    long host = sysconf(_SC_PAGESIZE);
    u64 page = host > 0 ? (u64)host : 4096, v = g_settings.host_page_size > 0 ? (u64)g_settings.host_page_size : 0;
    if (!v) return page;
    if (v >= page && v <= SNX_PLAT_PAGE_MAX && !(v & (v - 1))) return v; /* the host's pages can't be split */
    if (!g_host_page_said) { /* mem_init asks first, on the main thread at startup */
        g_host_page_said = 1;
        WARN("memory: host_page=%llu is not a power of two from the host's page, %llu bytes, to %llu: the runtime "
             "works in %llu-byte pages\n",
             (unsigned long long)v, (unsigned long long)page, (unsigned long long)SNX_PLAT_PAGE_MAX,
             (unsigned long long)page);
    }
    return page;
}
int plat_address_space(u64* mapped, u64* largest_free) {
    u64 total = 0, hole = 0, last = 0;
#if defined(__linux__)
    /* each mapping's range, in address order, a line each */
    char line[PATH_MAX + 128];
    unsigned long long lo, hi;
    FILE* f = fopen("/proc/self/maps", "r");
    if (!f) return 0;
    while (fgets(line, sizeof line, f)) {
        if (sscanf(line, "%llx-%llx ", &lo, &hi) != 2 || hi <= lo) continue;
        total += hi - lo;
        if (last && lo > last && lo - last > hole) hole = lo - last;
        last = hi;
    }
    fclose(f);
#elif defined(__APPLE__)
    vm_address_t at = 0;
    for (;;) {
        vm_size_t size = 0;
        vm_region_basic_info_data_64_t info;
        mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t object = MACH_PORT_NULL;
        if (vm_region_64(mach_task_self(), &at, &size, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &count,
                         &object) != KERN_SUCCESS)
            break;
        total += size;
        if (last && at > last && at - last > hole) hole = at - last;
        last = at + size;
        at = last;
    }
#else
    (void)last;
#endif
    if (!total) return 0;
    *mapped = total;
    *largest_free = hole;
    return 1;
}
/* aligned to SNX_PLAT_PAGE_MAX, so guest addresses sit at the same place in any page plat_vm_page may work in as their
   host addresses */
u8* plat_vm_reserve(u64 size) { return (u8*)plat_mem_reserve(size, SNX_PLAT_PAGE_MAX); }
u8* plat_vm_reserve_unwatched(u64 size) {
    (void)size;
    errno = ENOSYS;
    return NULL;
}
u8* plat_vm_reserve_at(u64 addr, u64 size) {
#if defined(MAP_FIXED_NOREPLACE) /* NCE's hosts */
    u8* p;
    if (addr % plat_vm_page()) return NULL;
    p = (u8*)plat_mem_reserve_at(addr, size);
    if (p) g_vm_exec = PROT_EXEC;
    return p;
#else
    (void)addr;
    (void)size;
    errno = ENOSYS;
    return NULL;
#endif
}
#if defined(__APPLE__)
/* the host pages of the file slots a decommit left in memory: a punched hole drops a range's pages but a wired one
   (a GPU's import of it, uma.c), whose bytes stay, as the GPU's reads need until the import goes, and which the
   page's next commit would read; noted here, and zeroed at that commit (files_stale_zero). Few: the pages of an
   import a decommit falls on */
static struct {
    pthread_mutex_t lock;
    u8** page;
    size_t n, cap;
} g_stale = {.lock = PTHREAD_MUTEX_INITIALIZER};
static void files_stale_note(u8* p, u64 len) {
    const u64 page = (u64)sysconf(_SC_PAGESIZE);
    char in[256];
    for (u64 at = 0; at < len; at += sizeof in * page) {
        u64 pages = (len - at) / page < sizeof in ? (len - at) / page : sizeof in;
        if (mincore(p + at, (size_t)(pages * page), in)) {
            WARN_LIMIT(4,
                       "memory: which of %llu KiB of the game's memory files stayed in memory past their decommit "
                       "is not known (error %d): their next commit may read their old bytes\n",
                       (unsigned long long)((pages * page) >> 10), errno);
            continue;
        }
        pthread_mutex_lock(&g_stale.lock);
        for (u64 k = 0; k < pages; ++k) {
            if (!(in[k] & MINCORE_INCORE)) continue;
            if (g_stale.n == g_stale.cap) {
                size_t cap = g_stale.cap ? 2 * g_stale.cap : 16;
                u8** more = (u8**)realloc(g_stale.page, cap * sizeof *more);
                if (!more) fatal("No memory to note %zu pages of the game's memory files a decommit left", cap);
                g_stale.page = more;
                g_stale.cap = cap;
            }
            g_stale.page[g_stale.n++] = p + at + k * page;
        }
        pthread_mutex_unlock(&g_stale.lock);
    }
}
/* the pages of [p, p + size) a decommit left in memory, zeroed: the range is committed, writable */
static void files_stale_zero(u8* p, u64 size) {
    const u64 page = (u64)sysconf(_SC_PAGESIZE);
    pthread_mutex_lock(&g_stale.lock);
    for (size_t i = 0; i < g_stale.n;) {
        u8* at = g_stale.page[i];
        if (at >= p && at < p + size) {
            memset(at, 0, (size_t)page);
            g_stale.page[i] = g_stale.page[--g_stale.n];
        } else
            ++i;
    }
    pthread_mutex_unlock(&g_stale.lock);
}
#endif
int plat_vm_commit(u8* p, u64 size) {
    int r;
    wp_hold(p, size, WP_MAPPED);
    r = plat_mem_protect(p, size, PLAT_MEM_READ | PLAT_MEM_WRITE | (g_vm_exec ? PLAT_MEM_EXEC : 0u));
#if defined(__APPLE__)
    if (!r && plat_vm_files_slot(p, NULL, NULL)) files_stale_zero(p, size);
#endif
    wp_let(p, size, WP_MAPPED, !r);
    return r;
}
/* The file slots (plat_vm_files): set once at startup (guest_files, before kernel_init) and kept to the end. A slot is
   1 GiB, or larger where that keeps the reservation within FILES_MAX descriptors */
#define FILE_SLOT (1ull << 30)
#define FILES_MAX 64
/* what a SIGBUS on a committed page of the file slots says: past the write tracking and the freeze, a page in or out
   failed */
#define FILES_IO  "guest memory: a page of the game's memory files could not be read or written (the disk may be full)"
static struct {
    u8* base;
    u64 size, slot;
    int* fd; /* a descriptor for each slot; NULL without the slots */
} g_files;
int plat_vm_files_slot(const u8* p, int* fd, u64* off) {
    u64 at = (u64)((uintptr_t)p - (uintptr_t)g_files.base);
    if (!g_files.fd || at >= g_files.size) return 0;
    if (fd) *fd = g_files.fd[at / g_files.slot];
    if (off) *off = at % g_files.slot;
    return 1;
}
/* a SIGBUS at a that FILES_IO explains: in the file slots, on a page committed (WP_MAPPED) where the states say. Darwin
   gives SIGBUS for a protection fault too, as on an uncommitted page, which is the game's bad access */
static int files_io(const void* a) {
    if (!plat_vm_files_slot((const u8*)a, NULL, NULL)) return 0;
    _Atomic u8* w = atomic_load_explicit(&g_wp, memory_order_acquire);
    u64 i = (u64)((uintptr_t)a - (uintptr_t)g_wp_base) >> g_wp_shift;
    return !w || i >= g_wp_pages || (atomic_load_explicit(&w[i], memory_order_relaxed) & WP_MAPPED);
}
#if defined(__APPLE__)
static int files_punch(int fd, u64 off, u64 len) {
    fpunchhole_t ph = {0};
    ph.fp_offset = (off_t)off;
    ph.fp_length = (off_t)len;
    return fcntl(fd, F_PUNCHHOLE, &ph);
}
/* one unlinked file of len bytes in dir at p, PROT_NONE: its descriptor, or -1 with errno */
static int files_slot(u8* p, u64 len, const char* dir, int probe) {
    char path[PATH_MAX];
    if (snprintf(path, sizeof path, "%s/snx-guest-XXXXXX", dir) >= (int)sizeof path) {
        errno = ENAMETOOLONG;
        return -1;
    }
    int fd = mkostemp(path, O_CLOEXEC);
    if (fd < 0) return -1;
    if (unlink(path)) { /* a named file would keep the game's memory past its end */
        int e = errno;
        close(fd);
        errno = e;
        return -1;
    }
    /* the size first: Darwin gives SIGBUS on a mapped page past a file's end. The probe asks the disk for the punch
       that every decommit needs, so a disk without it keeps anonymous memory instead of ending the game later */
    if (ftruncate(fd, (off_t)len) || (probe && (pwrite(fd, "", 1, 0) != 1 || files_punch(fd, 0, plat_vm_page()))) ||
        mmap(p, (size_t)len, PROT_NONE, MAP_SHARED | MAP_FIXED, fd, 0) == MAP_FAILED) {
        int e = errno;
        close(fd);
        errno = e;
        return -1;
    }
    return fd;
}
#endif
int plat_vm_files(u8* base, u64 size, const char* dir) {
#if defined(__APPLE__)
    u64 slot = FILE_SLOT;
    while ((size + slot - 1) / slot > FILES_MAX) slot <<= 1;
    u64 n = (size + slot - 1) / slot, i;
    int* fd = (int*)calloc((size_t)n, sizeof *fd);
    if (!fd) return -1;
    for (i = 0; i < n; i++) {
        u64 len = size - i * slot < slot ? size - i * slot : slot;
        fd[i] = files_slot(base + i * slot, len, dir, i == 0);
        if (fd[i] < 0) break;
    }
    if (i < n) {
        int e = errno;
        while (i--) close(fd[i]);
        /* a hole here would let the host map into the guest's addresses */
        if (mmap(base, (size_t)size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0) ==
            MAP_FAILED)
            fatal("Could not reserve the game's memory again after its files failed (error %d)", errno);
        free(fd);
        errno = e;
        return -1;
    }
    int cls = fcntl(fd[0], F_GETPROTECTIONCLASS);
    if (cls < 0)
        LOG("memory: the guest files have no data protection class: %s\n", strerror(errno));
    else
        LOG("memory: the guest files have data protection class %d\n", cls);
    g_files.base = base; /* before the game's threads */
    g_files.size = size;
    g_files.slot = slot;
    g_files.fd = fd;
    return 0;
#else
    (void)base;
    (void)size;
    (void)dir;
    errno = ENOSYS;
    return -1;
#endif
}

void plat_vm_decommit(u8* p, u64 size) {
    wp_hold(p, size, 0);
#if defined(__APPLE__)
    if (plat_vm_files_slot(p, NULL, NULL)) {
        if (!size || !plat_vm_files_slot(p + size - 1, NULL, NULL))
            fatal("A decommit of %llu KiB runs past the game's memory files", (unsigned long long)(size >> 10));
        /* the file mapping stays: fresh anonymous pages would count against the app's limit again */
        for (u64 done = 0, len; done < size; done += len) {
            int fd;
            u64 off;
            plat_vm_files_slot(p + done, &fd, &off);
            len = g_files.slot - off < size - done ? g_files.slot - off : size - done;
            if (!files_punch(fd, off, len)) {
                files_stale_note(p + done, len);
                continue;
            }
            /* the range must still read zero at its next commit: zeroed in place, its blocks kept */
            WARN_LIMIT(4, "memory: could not free %llu KiB of the game's memory files (error %d): zeroed in place\n",
                       (unsigned long long)(len >> 10), errno);
            if (mprotect(p + done, (size_t)len, PROT_READ | PROT_WRITE))
                fatal("Could not free %llu KiB of the game's memory files (error %d)", (unsigned long long)(len >> 10),
                      errno);
            memset(p + done, 0, (size_t)len);
        }
        mprotect(p, (size_t)size, PROT_NONE);
        wp_let(p, size, 0, 1);
        return;
    }
#endif
#if defined(__linux__)
    madvise(p, (size_t)size, MADV_DONTNEED);
    mprotect(p, (size_t)size, PROT_NONE);
#else
    (void)plat_mem_decommit(p, size); /* fresh pages: only Linux's MADV_DONTNEED drops the contents */
#endif
    wp_let(p, size, 0, 1);
}
int plat_vm_share(u8* p, int fd, u64 off, u64 size) {
#if defined(__linux__)
    u8* view = (u8*)mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)off);
    int r = 0;
    if (view == (u8*)MAP_FAILED) return -1;
    /* frozen, the range is mapped read only until plat_thaw and keeps what the written-page tracking says of it
       (WwKept); not frozen, it reads as written, as any mapping made again */
    const int frozen = frozen_whole(p, size);
    WwKept kept = {NULL, 0};
    if (frozen) kept = ww_keep(p, size);
    memcpy(view, p, (size_t)size);
    wp_hold(p, size, WP_MAPPED);
    if (mmap(p, (size_t)size, (frozen ? PROT_READ : PROT_READ | PROT_WRITE) | g_vm_exec, MAP_SHARED | MAP_FIXED, fd,
             (off_t)off) == MAP_FAILED) {
        /* a failed MAP_FIXED may have taken p's pages with it: fresh ones with the copy */
        r = mmap(p, (size_t)size, PROT_READ | PROT_WRITE | g_vm_exec, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) ==
                    MAP_FAILED
                ? -2
                : -3;
        if (r == -3) memcpy(p, view, (size_t)size);
    }
    if (frozen && !r) {
        wp_let_same(p, size, WP_MAPPED);
        t_plat_posix.frz_kept = 1;
    } else
        wp_let(p, size, WP_MAPPED, 1);
    munmap(view, (size_t)size);
    if (r != -2) ww_remapped(p, size); /* a new mapping either way */
    ww_kept(&kept, p, size, !r);
    return r;
#else
    (void)p, (void)fd, (void)off, (void)size;
    errno = ENOSYS;
    return -1;
#endif
}
int plat_vm_unshare(u8* p, u64 size) {
#if defined(__linux__)
    /* a copy in fresh pages moved over p in one step, so nothing reads p half replaced */
    u8* copy = (u8*)mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE | g_vm_exec, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    int r;
    if (copy == (u8*)MAP_FAILED) return -1;
    WwKept kept = {NULL, 0};
    int frozen = frozen_whole(p, size);
    if (frozen) kept = ww_keep(p, size);
    memcpy(copy, p, (size_t)size);
    /* frozen, the copy moves over p read only, as p is until plat_thaw (WwKept) */
    if (frozen && mprotect(copy, (size_t)size, PROT_READ | g_vm_exec)) frozen = 0;
    wp_hold(p, size, WP_MAPPED);
    r = mremap(copy, (size_t)size, (size_t)size, MREMAP_MAYMOVE | MREMAP_FIXED, p) == MAP_FAILED;
    if (frozen && !r) {
        wp_let_same(p, size, WP_MAPPED);
        t_plat_posix.frz_kept = 1;
    } else
        wp_let(p, size, WP_MAPPED, !r);
    if (r) {
        munmap(copy, (size_t)size);
        ww_kept(&kept, p, size, 0);
        return -2; /* MREMAP_FIXED may have unmapped p first */
    }
    ww_remapped(p, size);
    ww_kept(&kept, p, size, frozen);
    return 0;
#else
    (void)p, (void)size;
    errno = ENOSYS;
    return -1;
#endif
}
#if defined(__ANDROID__)
/* AHardwareBuffer's functions from libnativewindow, looked up when first used: the app runs from Android 5 (API 21),
   and they came with Android 8 (API 26) */
static struct {
    int (*allocate)(const AHardwareBuffer_Desc*, AHardwareBuffer**);
    int (*send)(const AHardwareBuffer*, int);
    void (*_Atomic release)(AHardwareBuffer*);
} g_ahb;
static int ahb_load(void) {
    void* so;
    if (atomic_load_explicit(&g_ahb.release, memory_order_acquire)) return 0;
    if (!(so = dlopen("libnativewindow.so", RTLD_NOW | RTLD_LOCAL))) return -1;
    g_ahb.allocate = (int (*)(const AHardwareBuffer_Desc*, AHardwareBuffer**))dlsym(so, "AHardwareBuffer_allocate");
    g_ahb.send = (int (*)(const AHardwareBuffer*, int))dlsym(so, "AHardwareBuffer_sendHandleToUnixSocket");
    void (*release)(AHardwareBuffer*) = (void (*)(AHardwareBuffer*))dlsym(so, "AHardwareBuffer_release");
    if (!g_ahb.allocate || !g_ahb.send || !release) return -1;
    atomic_store_explicit(&g_ahb.release, release, memory_order_release);
    return 0;
}
#endif
int plat_gpu_buffer(u64 size, int* fd, void** handle) {
    *fd = -1;
    *handle = NULL;
#if defined(__ANDROID__)
    /* CPU_*_OFTEN: cached pages, which the GPU sees coherently (the CPU's bandwidth there is malloc's) */
    AHardwareBuffer_Desc d = {.width = (uint32_t)size,
                              .height = 1,
                              .layers = 1,
                              .format = AHARDWAREBUFFER_FORMAT_BLOB,
                              .usage = AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN | AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN |
                                       AHARDWAREBUFFER_USAGE_GPU_DATA_BUFFER};
    AHardwareBuffer* b = NULL;
    int sv[2], fds[16], n = 0;
    if (ahb_load()) {
        errno = ENOSYS; /* Android before 8 */
        return -1;
    }
    if (size > UINT32_MAX || g_ahb.allocate(&d, &b)) {
        errno = size > UINT32_MAX ? EFBIG : ENOMEM;
        return -1;
    }
    /* its dma-buf is the handle's first descriptor: the NDK hands the handle out only through a socket */
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv)) {
        atomic_load_explicit(&g_ahb.release, memory_order_relaxed)(b);
        return -1;
    }
    if (!g_ahb.send(b, sv[0])) {
        char data[1024], ctl[CMSG_SPACE(sizeof(int) * 16)];
        struct iovec io = {data, sizeof data};
        struct msghdr mh = {.msg_iov = &io, .msg_iovlen = 1, .msg_control = ctl, .msg_controllen = sizeof ctl};
        if (recvmsg(sv[1], &mh, MSG_CMSG_CLOEXEC) >= 0)
            for (struct cmsghdr* cm = CMSG_FIRSTHDR(&mh); cm; cm = CMSG_NXTHDR(&mh, cm))
                if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS)
                    for (size_t k = 0; k < (cm->cmsg_len - CMSG_LEN(0)) / sizeof(int) && n < 16; k++)
                        memcpy(&fds[n++], CMSG_DATA(cm) + k * sizeof(int), sizeof(int));
    }
    close(sv[0]);
    close(sv[1]);
    for (int k = 1; k < n; k++) close(fds[k]);
    if (!n || lseek(fds[0], 0, SEEK_END) < (off_t)size) {
        if (n) close(fds[0]);
        atomic_load_explicit(&g_ahb.release, memory_order_relaxed)(b);
        errno = ENODEV; /* a handle without a dma-buf that large */
        return -1;
    }
    *fd = fds[0];
    *handle = b;
    return 0;
#elif defined(__linux__) && defined(SYS_memfd_create)
    /* sealed against shrinking, which udmabuf asks of a memfd it makes a dma-buf of (plat_gpu_buffer_dmabuf) */
    long f = syscall(SYS_memfd_create, "snx-gpu-buffer", 1u /* MFD_CLOEXEC */ | 2u /* MFD_ALLOW_SEALING */);
    void* view;
    if (f < 0) return -1;
    if (ftruncate((int)f, (off_t)size) || fcntl((int)f, F_ADD_SEALS, F_SEAL_SHRINK) ||
        (view = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED, (int)f, 0)) == MAP_FAILED) {
        int e = errno;
        close((int)f);
        errno = e;
        return -1;
    }
    *fd = (int)f;
    *handle = view;
    return 0;
#else
    (void)size;
    errno = ENOSYS;
    return -1;
#endif
}
void plat_gpu_buffer_free(int fd, void* handle, u64 size) {
    if (fd >= 0) close(fd);
#if defined(__ANDROID__)
    (void)size;
    if (handle) atomic_load_explicit(&g_ahb.release, memory_order_relaxed)((AHardwareBuffer*)handle);
#else
    if (handle) munmap(handle, (size_t)size);
#endif
}
/* Linux's udmabuf: /dev/udmabuf, opened once (-2 not tried yet, -1 not available) */
#if SNX_UDMABUF
static _Atomic int g_udmabuf = -2;
static int udmabuf_dev(void) {
    int fd = atomic_load_explicit(&g_udmabuf, memory_order_acquire);
    if (fd != -2) return fd;
    fd = open("/dev/udmabuf", O_RDWR | O_CLOEXEC);
    int was = -2;
    if (!atomic_compare_exchange_strong_explicit(&g_udmabuf, &was, fd < 0 ? -1 : fd, memory_order_acq_rel,
                                                 memory_order_acquire)) {
        if (fd >= 0) close(fd);
        return was;
    }
    return fd < 0 ? -1 : fd;
}
#endif
u64 plat_dmabuf_limit(void) {
#if SNX_UDMABUF
    if (udmabuf_dev() < 0) return 0;
    /* the module's size_limit_mb, which root sets: 64 on SteamOS's kernel, larger upstream, and INT_MAX (no limit) on
       some. Unread, the old default. Any value whose bytes a u64 holds is taken: the INT_MAX of no limit was refused
       as garbage, and one desktop's regions stayed at 64 MiB, so a 15 MiB storage buffer beside imports a 100 MiB
       region would have held was copied on the CPU twice a frame (32 MiB, 1.7 ms of the renderer thread) */
    u64 mb = 64;
    int f = open("/sys/module/udmabuf/parameters/size_limit_mb", O_RDONLY | O_CLOEXEC);
    if (f >= 0) {
        char buf[24];
        ssize_t n = read(f, buf, sizeof buf - 1);
        close(f);
        if (n > 0) {
            buf[n] = 0;
            char* end;
            unsigned long long v = strtoull(buf, &end, 10);
            if (end != buf && v > 0 && v < (1ull << 43)) mb = v;
        }
    }
    return mb << 20;
#else
    return 0;
#endif
}
int plat_gpu_buffer_dmabuf(int fd, u64 size) {
#if SNX_UDMABUF
    int dev = udmabuf_dev();
    if (dev < 0) {
        errno = ENODEV;
        return -1;
    }
    struct udmabuf_create c;
    memset(&c, 0, sizeof c);
    c.memfd = (__u32)fd;
    c.flags = UDMABUF_FLAGS_CLOEXEC;
    c.offset = 0;
    c.size = size;
    return ioctl(dev, UDMABUF_CREATE, &c);
#else
    (void)fd;
    (void)size;
    errno = ENOSYS;
    return -1;
#endif
}
int plat_gpu_buffer_dmabuf_parts(const PlatDmaPart* parts, u32 n) {
#if SNX_UDMABUF
    int dev = udmabuf_dev();
    if (dev < 0) {
        errno = ENODEV;
        return -1;
    }
    if (!n) {
        errno = EINVAL;
        return -1;
    }
    struct udmabuf_create_list* l = malloc(sizeof *l + sizeof l->list[0] * n);
    if (!l) return -1;
    l->flags = UDMABUF_FLAGS_CLOEXEC;
    l->count = n;
    for (u32 i = 0; i < n; i++)
        l->list[i] = (struct udmabuf_create_item){.memfd = (__u32)parts[i].fd, .offset = parts[i].off, .size = parts[i].size};
    const int r = ioctl(dev, UDMABUF_CREATE_LIST, l);
    const int e = errno;
    free(l);
    errno = e;
    return r;
#else
    (void)parts, (void)n;
    errno = ENOSYS;
    return -1;
#endif
}

/* the alias pool's memfd, whose name its mappings carry in Linux's /proc/self/maps */
#define ALIAS_NAME "snx-alias"
#if defined(__linux__)
#define ALIAS_MAPS "/memfd:" ALIAS_NAME " (deleted)"
/* Each whole line of the maps read from fd, to line(line, ctx), which stops the reading by returning nonzero. 0 at the
   end of the file or when line stopped it; -1 when a read fails (errno), which says nothing of what follows: the
   caller must not take the lines it did not get as unmapped. read(2) into a buffer of its own, so a crash handler may
   call it */
static int maps_lines(int fd, int (*line)(char*, void*), void* ctx) {
    char buf[8192];
    size_t have = 0;
    for (;;) {
        ssize_t n = read(fd, buf + have, sizeof buf - 1 - have);
        char *at = buf, *nl;
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return -1;
        if (n == 0) return 0;
        have += (size_t)n;
        while ((nl = (char*)memchr(at, '\n', have - (size_t)(at - buf)))) {
            *nl = 0;
            if (line(at, ctx)) return 0;
            at = nl + 1;
        }
        have -= (size_t)(at - buf);
        memmove(buf, at, have);
        if (have == sizeof buf - 1) have = 0; /* a line longer than the buffer, none of /proc/self/maps' */
    }
}
/* plat_vm_foreign over one reading of the maps */
typedef struct {
    u64 lo, hi, cursor; /* the range, and how far the lines read so far reach into it */
    int (*own)(u64 a, u64 b);
    char* out;
    size_t size, at;
    int found;
} Foreign;
/* one more thing of the process in the range, said after the ones before as far as out holds it */
static void foreign_add(Foreign* f, const char* what, u64 a, u64 b, const char* perms, const char* name) {
    f->found++;
    if (f->at < f->size) {
        int n = snprintf(f->out + f->at, f->size - f->at, "%s%s %#llx-%#llx%s%s%s%s", f->at ? "; " : "", what,
                         (unsigned long long)a, (unsigned long long)b, perms ? " " : "", perms ? perms : "",
                         name ? " " : "", name ? name : "");
        f->at += n > 0 ? (size_t)n : 0;
        if (f->at >= f->size) f->at = f->size; /* cut: out ends where it was full */
    }
}
/* A run the maps listed with nothing in it, unless it is mapped whole now. The maps are read in pieces while other
   threads map and unmap, and a kernel that finds its place again by the mappings it listed may miss one that changed
   between two pieces: msync, which fails with ENOMEM on a range with a hole, asks again. A system call, so a crash
   handler may call it */
static int unmapped(u64 a, u64 b) {
    int err = errno, hole = msync((void*)(uintptr_t)a, (size_t)(b - a), MS_ASYNC) != 0;
    errno = err;
    return hole;
}
/* one line of /proc/self/maps: start-end perms offset dev inode [name] */
static int foreign_line(char* line, void* ctx) {
    Foreign* f = (Foreign*)ctx;
    unsigned long long a, b;
    char perms[8];
    int name_at = 0;
    const char* name;
    if (sscanf(line, "%llx-%llx %7s %*s %*s %*s %n", &a, &b, perms, &name_at) < 3 || b <= f->lo) return 0;
    if (a >= f->hi) return 1; /* the maps are in address order: the rest lies past the range */
    if (a > f->cursor && unmapped(f->cursor, a)) foreign_add(f, "nothing mapped at", f->cursor, a, NULL, NULL);
    if (b > f->cursor) f->cursor = b;
    name = name_at ? line + name_at : "";
    if (name[0] && strcmp(name, ALIAS_MAPS) && !(f->own && f->own(a > f->lo ? a : f->lo, b < f->hi ? b : f->hi)))
        foreign_add(f, "mapped at", a, b, perms, name);
    return 0;
}
/* plat_vm_foreign over the maps read from fd */
static int foreign_scan(int fd, u64 lo, u64 hi, int (*own)(u64 a, u64 b), char* out, size_t size) {
    Foreign f = {.lo = lo, .hi = hi, .cursor = lo, .own = own, .out = out, .size = size};
    if (size) out[0] = 0;
    if (maps_lines(fd, foreign_line, &f)) {
        if (size) out[0] = 0;
        return -1;
    }
    if (f.cursor < hi && unmapped(f.cursor, hi)) foreign_add(&f, "nothing mapped at", f.cursor, hi, NULL, NULL);
    return f.found;
}
#endif
int plat_vm_foreign(u64 lo, u64 hi, int (*own)(u64 a, u64 b), char* out, size_t size) {
#if defined(__linux__)
    int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC), found, err;
    if (size) out[0] = 0;
    if (fd < 0) return -1;
    found = foreign_scan(fd, lo, hi, own, out, size);
    err = errno;
    close(fd);
    errno = err;
    return found;
#else
    (void)lo, (void)hi, (void)own;
    if (size) out[0] = 0;
    errno = ENOSYS;
    return -1;
#endif
}

/* The alias pool (Linux, Android and FreeBSD from 14): one memfd, as large as asked and sparse, whose pages mem.c maps
   at guest addresses with MAP_SHARED, so two addresses of the reservation (and a service's mapping outside it) are the
   same pages, and a freed range is punched out so it reads zero when handed out again: fallocate's
   FALLOC_FL_PUNCH_HOLE, and FreeBSD's fspacectl SPACECTL_DEALLOC. The other systems here keep mem.c's copies: the pool
   is untested there (Apple has shm_open, whose descriptors can't be read or written, and no way to free part of one) */
#if defined(__FreeBSD__) && defined(SPACECTL_DEALLOC) && defined(MFD_CLOEXEC)
#define SNX_ALIAS_FREEBSD 1
#endif
static int g_alias = -1, g_alias_sealed;
static u64 g_alias_size;
int plat_alias_fd(void) { return g_alias_sealed ? g_alias : -1; }

int plat_alias_init(u64 size) {
#if defined(__linux__) && defined(SYS_memfd_create) && defined(FALLOC_FL_PUNCH_HOLE)
    /* sealable, so a dma-buf may take its pages (udmabuf wants F_SEAL_SHRINK and no F_SEAL_WRITE); punching a hole
       is still allowed */
    long fd = syscall(SYS_memfd_create, ALIAS_NAME, 1u /* MFD_CLOEXEC */ | 2u /* MFD_ALLOW_SEALING */);
    if (fd < 0) fd = syscall(SYS_memfd_create, ALIAS_NAME, 1u /* MFD_CLOEXEC */);
    if (fd < 0) return -1;
    if (ftruncate((int)fd, (off_t)size)) {
        close((int)fd);
        return -1;
    }
    g_alias_sealed = !fcntl((int)fd, F_ADD_SEALS, F_SEAL_SHRINK);
    g_alias = (int)fd; /* mem_init, before any other thread */
    g_alias_size = size;
    return 0;
#elif defined(SNX_ALIAS_FREEBSD)
    int fd = memfd_create(ALIAS_NAME, MFD_CLOEXEC);
    if (fd < 0) return -1;
    if (ftruncate(fd, (off_t)size)) {
        close(fd);
        return -1;
    }
    g_alias = fd; /* mem_init, before any other thread */
    g_alias_size = size;
    return 0;
#else
    (void)size;
    return -1;
#endif
}
int plat_alias_map(u8* p, u64 off, u64 size) {
    int r;
    if (g_alias < 0) return -1;
    /* frozen, the range holds the bytes the pool's pages were given (mem.c's promote_nl): mapped read only until
       plat_thaw, it keeps what the written-page tracking says of it (WwKept); not frozen, it reads as written, as any
       mapping made again */
    const int frozen = frozen_whole(p, size);
    WwKept kept = {NULL, 0};
    if (frozen) kept = ww_keep(p, size);
    wp_hold(p, size, WP_MAPPED);
    r = mmap(p, (size_t)size, (frozen ? PROT_READ : PROT_READ | PROT_WRITE) | g_vm_exec, MAP_SHARED | MAP_FIXED,
             g_alias, (off_t)off) == MAP_FAILED;
    if (frozen && !r) {
        wp_let_same(p, size, WP_MAPPED);
        t_plat_posix.frz_kept = 1;
    } else
        wp_let(p, size, WP_MAPPED, !r);
    if (r) {
        ww_kept(&kept, p, size, 0);
        return -1;
    }
    ww_remapped(p, size);
    ww_kept(&kept, p, size, frozen);
    return 0;
}
int plat_alias_unmap(u8* p, u64 size) {
    int r;
    wp_hold(p, size, 0);
    r = plat_mem_decommit(p, size);
    wp_let(p, size, 0, !r);
    if (r) return -1;
    ww_remapped(p, size); /* the anonymous mapping is a new one too */
    return 0;
}
int plat_vm_map_fd(u8* p, u64 size, int fd, u64 off, u64 allocation_size) {
    int r;
    if (!size || off > allocation_size || size > allocation_size - off || allocation_size > SIZE_MAX) return -1;
    wp_hold(p, size, WP_MAPPED);
    r = mmap(p, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, (off_t)off) == MAP_FAILED;
#if defined(__linux__)
    if (r) {
        /* NVIDIA's dma-buf mmap rejects a nonzero offset. mremap moves a subrange of a full zero-offset mapping,
           preserving the same pages at both guest addresses. A copy cannot preserve writes through either alias. */
        void* base = mmap(NULL, (size_t)allocation_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (base != MAP_FAILED) {
            uintptr_t a = (uintptr_t)base, b = (uintptr_t)p;
            if (b >= a ? b - a >= allocation_size : a - b >= size)
                r = mremap((u8*)base + off, (size_t)size, (size_t)size, MREMAP_MAYMOVE | MREMAP_FIXED, p) == MAP_FAILED;
            if (r)
                munmap(base, (size_t)allocation_size);
            else {
                /* The moved range is now a hole that another thread can map. Release only our remaining pages. */
                if (off) munmap(base, (size_t)off);
                u64 tail = allocation_size - off - size;
                if (tail) munmap((u8*)base + off + size, (size_t)tail);
            }
        }
    }
#endif
    wp_let(p, size, WP_MAPPED, !r);
    return r ? -1 : 0;
}
void plat_vm_fd_close(int fd) {
    if (fd >= 0) close(fd);
}
int plat_alias_write(u64 off, const void* src, u64 size) {
    const u8* s = (const u8*)src;
    while (size) {
        ssize_t n = pwrite(g_alias, s, (size_t)size, (off_t)off);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            return -1;
        }
        s += n, off += (u64)n, size -= (u64)n;
    }
    return 0;
}
int plat_alias_read(u64 off, void* dst, u64 size) {
    u8* d = (u8*)dst;
    u64 left = size;
    int r = 0, why = 0;
    /* the kernel writes dst, guest memory when mem.c gives a view's source its own pages again: a scan on another
       thread (the renderer's) that protects one of them before the read reaches it fails the read with EFAULT */
    plat_ww_open(d, size);
    while (left) {
        ssize_t n = pread(g_alias, d + (size - left), (size_t)left, (off_t)(off + (size - left)));
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            why = n ? errno : ENXIO; /* the pool ends before off: lseek's SEEK_DATA says so past a file's end */
            r = -1;
            break;
        }
        left -= (u64)n;
    }
    plat_ww_close(d, size);
    if (r) errno = why;
    return r;
}
void plat_alias_free(u64 off, u64 size) {
#if defined(__linux__) && defined(FALLOC_FL_PUNCH_HOLE)
    if (g_alias >= 0 && fallocate(g_alias, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)off, (off_t)size))
        fatal("Could not free %llu KiB of the alias pool (error %d)", (unsigned long long)(size >> 10), errno);
#elif defined(SNX_ALIAS_FREEBSD)
    /* fspacectl can stop short of the range, with what is left in its last argument */
    struct spacectl_range range = {(off_t)off, (off_t)size};
    while (g_alias >= 0 && range.r_len > 0)
        if (fspacectl(g_alias, SPACECTL_DEALLOC, &range, 0, &range) && errno != EINTR)
            fatal("Could not free %llu KiB of the alias pool (error %d)", (unsigned long long)(size >> 10), errno);
#else
    (void)off;
    (void)size;
#endif
}
u8* plat_alias_host(u64 off, u64 size) {
    void* p;
    if (g_alias < 0) return NULL;
    p = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED, g_alias, (off_t)off);
    return p == MAP_FAILED ? NULL : (u8*)p;
}
void plat_alias_host_free(u8* p, u64 size) { munmap(p, (size_t)size); }
void plat_thread_where(u32 tid, char* out, size_t n) {
    snprintf(out, n, "?");
#if defined(__linux__)
    char path[64], buf[256], chan[64] = "";
    ssize_t len;
    int fd;
    snprintf(path, sizeof path, "/proc/self/task/%u/stat", (unsigned)tid);
    if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0) return;
    len = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (len <= 0) return;
    buf[len] = 0;
    const char* state = strrchr(buf, ')'); /* after the name, which may hold anything */
    if (!state || state[1] != ' ' || !state[2]) return;
    snprintf(path, sizeof path, "/proc/self/task/%u/wchan", (unsigned)tid);
    if ((fd = open(path, O_RDONLY | O_CLOEXEC)) >= 0) {
        len = read(fd, chan, sizeof chan - 1);
        close(fd);
        chan[len > 0 ? len : 0] = 0;
    }
    snprintf(out, n, "%c%s%s", state[2], chan[0] && strcmp(chan, "0") ? " " : "", strcmp(chan, "0") ? chan : "");
#else
    (void)tid;
#endif
}
/* /proc's view of the thread: running (R) is no wait, and a sleep's wait channel names the kernel function it sleeps
   in, handle_userfault for a trap. "0" or nothing when the kernel won't name it (no kallsyms): unknown */
int plat_thread_in_fault(u32 tid) {
    if (atomic_load_explicit(&g_trap_signal, memory_order_acquire)) { /* waiting in the handler (trap_wait) */
        u32 k;
        for (k = 0; k < TRAP_WAITERS; k++)
            if (atomic_load_explicit(&g_trap_waiting[k], memory_order_acquire) == tid) return 1;
        return atomic_load_explicit(&g_trap_unlisted, memory_order_acquire) ? -1 : 0; /* it may be one not listed */
    }
#if defined(__linux__)
    char path[64], buf[256];
    const char* state;
    ssize_t n;
    int fd;
    snprintf(path, sizeof path, "/proc/self/task/%u/stat", (unsigned)tid);
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) return -1;
    buf[n] = 0;
    state = strrchr(buf, ')'); /* after the name, which may hold anything */
    if (!state || state[1] != ' ') return -1;
    if (state[2] == 'R') return 0;
    snprintf(path, sizeof path, "/proc/self/task/%u/wchan", (unsigned)tid);
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) return -1;
    buf[n] = 0;
    if (!strcmp(buf, "0")) return -1;
    return !strcmp(buf, "handle_userfault");
#else
    (void)tid;
    return -1; /* traps are userfaultfd's, Linux's */
#endif
}

#if defined(__linux__)
/* Read proc metadata, never the stopped thread's guest memory. A blocked user-space fault has syscall=-1,
   followed by SP and PC; a blocked syscall has six arguments before them. */
static int fault_proc_line(u32 tid, const char* file, char* buf, size_t cap) {
    char path[96];
    ssize_t n;
    int fd, error;
    snprintf(path, sizeof path, "/proc/self/task/%u/%s", tid, file);
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        WARN("ownership-fault: %s unavailable (errno=%d)\n", file, errno);
        return 0;
    }
    n = read(fd, buf, cap - 1);
    error = errno;
    close(fd);
    if (n <= 0) {
        WARN("ownership-fault: %s unavailable (read=%ld errno=%d)\n", file, (long)n, n < 0 ? error : 0);
        return 0;
    }
    buf[n] = 0;
    buf[strcspn(buf, "\n")] = 0;
    return 1;
}

/* Report mapping-relative and file offsets even in stripped builds, without dladdr's dynamic-loader lock.
   Stack words are only candidates, not unwound frames. */
static void fault_code_mapping(uintptr_t pc, const char* kind, size_t slot) {
    FILE* f = fopen("/proc/self/maps", "r");
    char line[1024], perms[5];
    unsigned long long lo, hi, off;
    int found = 0;
    if (!f) {
        WARN("ownership-fault: maps unavailable (errno=%d)\n", errno);
        return;
    }
    while (fgets(line, sizeof line, f)) {
        if (sscanf(line, "%llx-%llx %4s %llx", &lo, &hi, perms, &off) != 4 || pc < lo || pc >= hi || perms[2] != 'x')
            continue;
        line[strcspn(line, "\n")] = 0;
        WARN("ownership-fault: %s[%zu] host=%llx mapping+%llx file-offset=%llx map=%s\n", kind, slot,
             (unsigned long long)pc, (unsigned long long)pc - lo, off + (unsigned long long)pc - lo, line);
        found = 1;
        break;
    }
    fclose(f);
    if (!found && !strcmp(kind, "pc"))
        WARN("ownership-fault: pc=%llx has no executable mapping (possibly changed)\n", (unsigned long long)pc);
}

static void fault_stack_candidates(uintptr_t sp) {
    uintptr_t words[128];
    FILE* f = fopen("/proc/self/maps", "r");
    char line[1024], perms[5];
    unsigned long long lo, hi;
    size_t bytes = 0, i;
    ssize_t n;
    struct iovec local, remote;
    if (!f) {
        WARN("ownership-fault: stack candidates unavailable (maps errno=%d)\n", errno);
        return;
    }
    while (fgets(line, sizeof line, f)) {
        int name = 0;
        if (sscanf(line, "%llx-%llx %4s %*s %*s %*s %n", &lo, &hi, perms, &name) != 3 || !name || sp < lo || sp >= hi)
            continue;
        /* Native stacks only: anonymous private RW, [stack], or a thread's stack as bionic names it. Owned guest
           pool pages are shared mappings. Excluding them prevents the diagnostic itself blocking on a userfaultfd
           page. */
        if (!strcmp(perms, "rw-p") &&
            (!line[name] || !strncmp(line + name, "[stack]", 7) || !strncmp(line + name, "[anon:stack_and_tls:", 20)))
            bytes = hi - sp < sizeof words ? (size_t)(hi - sp) : sizeof words;
        break;
    }
    fclose(f);
    if (!bytes) {
        WARN("ownership-fault: stack candidates unavailable (SP is not in a private native stack mapping)\n");
        return;
    }
    local.iov_base = words;
    local.iov_len = bytes;
    remote.iov_base = (void*)sp;
    remote.iov_len = bytes;
    /* Android API 21 has no libc declaration for process_vm_readv. Use the kernel interface, as the
       userfaultfd paths do, and keep the diagnostic optional if the syscall is unavailable or denied. */
    n = syscall(SYS_process_vm_readv, getpid(), &local, 1ul, &remote, 1ul, 0ul);
    if (n <= 0) {
        WARN("ownership-fault: stack candidates unavailable (read=%ld errno=%d)\n", (long)n, n < 0 ? errno : 0);
        return;
    }
    WARN("ownership-fault: scanning %ld native stack bytes for possible callers; candidates are NOT a backtrace\n",
         (long)n);
    for (i = 0; i < (size_t)n / sizeof words[0]; i++)
        fault_code_mapping(words[i], "stack-candidate", i * sizeof words[0]);
}
#endif

void plat_dump_fault_thread(u32 tid) {
#if defined(__linux__)
    char buf[512], *p, *end;
    unsigned long long regs[8];
    long call;
    unsigned n = 0, expected;
    if (fault_proc_line(tid, "comm", buf, sizeof buf)) WARN("ownership-fault: thread-name=%s\n", buf);
    /* a protection trap's waiter sits in its handler's futex, which is all /proc shows: the access's own context,
       as the handler found it */
    if (atomic_load_explicit(&g_trap_signal, memory_order_acquire)) {
        u32 k;
        for (k = 0; k < TRAP_WAITERS && atomic_load_explicit(&g_trap_waiting[k], memory_order_acquire) != tid; k++) {}
        if (k < TRAP_WAITERS) {
            const TrapWaitCtx* w = &g_trap_wait_ctx[k];
            WARN("ownership-fault: thread %u faulted at host-pc=%llx host-sp=%llx access-address=%llx (the handler's "
                 "context)\n",
                 tid, (unsigned long long)w->pc, (unsigned long long)w->sp, (unsigned long long)w->at);
            fault_code_mapping(w->pc, "pc", 0);
            if (w->lr) fault_code_mapping(w->lr, "lr", 0);
            if (w->sp)
                fault_stack_candidates(w->sp);
            else
                WARN("ownership-fault: stack candidates unavailable (this host's context gives no stack pointer)\n");
            return;
        }
        WARN("ownership-fault: thread %u is not among the %d trap waiters listed: /proc's view of its wait follows\n",
             tid, TRAP_WAITERS);
    }
    if (fault_proc_line(tid, "wchan", buf, sizeof buf)) WARN("ownership-fault: wait-channel=%s\n", buf);
    if (!fault_proc_line(tid, "syscall", buf, sizeof buf)) return;
    call = strtol(buf, &p, 10);
    if (p == buf) {
        WARN("ownership-fault: host registers unavailable (%s)\n", buf);
        return;
    }
    while (n < 8) {
        regs[n] = strtoull(p, &end, 0);
        if (end == p) break;
        n++;
        p = end;
    }
    expected = call == -1 ? 2 : 8;
    if (n != expected) {
        WARN("ownership-fault: host registers unavailable (unexpected syscall record)\n");
        return;
    }
    WARN("ownership-fault: blocked-thread=%u syscall=%ld host-pc=%llx host-sp=%llx\n", tid, call, regs[n - 1],
         regs[n - 2]);
    fault_code_mapping((uintptr_t)regs[n - 1], "pc", 0);
    fault_stack_candidates((uintptr_t)regs[n - 2]);
#else
    WARN("ownership-fault: host context unavailable for thread %u on this platform\n", tid);
#endif
}
u8* plat_alias_mirror(void) {
    static u8* _Atomic mirror;
    u8 *m = atomic_load_explicit(&mirror, memory_order_acquire), *none = NULL;
    void* v;
    if (m || g_alias < 0) return m;
    v = mmap(NULL, (size_t)g_alias_size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_NORESERVE, g_alias, 0);
    if (v == MAP_FAILED) return NULL;
    /* the first one made stays: a thread that made another at the same time unmaps its own */
    if (!atomic_compare_exchange_strong_explicit(&mirror, &none, (u8*)v, memory_order_acq_rel, memory_order_acquire)) {
        munmap(v, (size_t)g_alias_size);
        return none;
    }
    return (u8*)v;
}

void plat_trap_waiting(void (*waiting)(u32 tid)) { atomic_store_explicit(&g_trap_told, waiting, memory_order_release); }

/* ---- traps: userfaultfd minor faults on the pool's pages, answered on a thread of their own. A reader takes each
   fault from the userfaultfd as it comes, tells of its thread (plat_trap_waiting), and queues it for the landing
   thread: a landing can wait for the GPU for seconds, and a fault read only after it kept its thread's emulated core
   all that time */
#if SNX_UFFD_MINOR
#define TRAP_QUEUE 1024u
static void (*g_trap_fault)(u8* p, int write, u32 tid);
static struct {
    u8* p;
    u32 tid;
    int write;
} g_trap_queue[TRAP_QUEUE];
static u32 g_trap_qhead, g_trap_qtail; /* under g_trap_qlk: the reader adds at head, the landing thread takes at tail */
static pthread_mutex_t g_trap_qlk = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_trap_qmore = PTHREAD_COND_INITIALIZER, g_trap_qroom = PTHREAD_COND_INITIALIZER;
static void* trap_thread(void* arg) {
    struct uffd_msg msg[16];
    u64 page = (u64)sysconf(_SC_PAGESIZE);
    (void)arg;
    SNX_THREAD_NAME("memory traps");
    for (;;) {
        struct pollfd pf;
        ssize_t n;
        int i;
        pf.fd = g_uffd;
        pf.events = POLLIN;
        pf.revents = 0;
        if (poll(&pf, 1, -1) <= 0) continue;
        n = read(g_uffd, msg, sizeof msg);
        if (n <= 0) continue;
        for (i = 0; i < (int)(n / (ssize_t)sizeof *msg); i++) {
            if (msg[i].event != UFFD_EVENT_PAGEFAULT) continue;
            u32 tid = msg[i].arg.pagefault.feat.ptid;
            void (*told)(u32) = atomic_load_explicit(&g_trap_told, memory_order_acquire);
            if (told) told(tid);
            pthread_mutex_lock(&g_trap_qlk);
            while (g_trap_qhead - g_trap_qtail == TRAP_QUEUE) pthread_cond_wait(&g_trap_qroom, &g_trap_qlk);
            g_trap_queue[g_trap_qhead % TRAP_QUEUE].p = (u8*)(uintptr_t)(msg[i].arg.pagefault.address & ~(page - 1));
            g_trap_queue[g_trap_qhead % TRAP_QUEUE].write = (msg[i].arg.pagefault.flags & UFFD_PAGEFAULT_FLAG_WRITE) != 0;
            g_trap_queue[g_trap_qhead % TRAP_QUEUE].tid = tid;
            g_trap_qhead++;
            pthread_cond_signal(&g_trap_qmore);
            pthread_mutex_unlock(&g_trap_qlk);
        }
    }
    return NULL;
}
static void* trap_land_thread(void* arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&g_trap_qlk);
        while (g_trap_qhead == g_trap_qtail) pthread_cond_wait(&g_trap_qmore, &g_trap_qlk);
        u8* p = g_trap_queue[g_trap_qtail % TRAP_QUEUE].p;
        int write = g_trap_queue[g_trap_qtail % TRAP_QUEUE].write;
        u32 tid = g_trap_queue[g_trap_qtail % TRAP_QUEUE].tid;
        g_trap_qtail++;
        pthread_cond_signal(&g_trap_qroom);
        pthread_mutex_unlock(&g_trap_qlk);
        g_trap_fault(p, write, tid);
    }
    return NULL;
}
#endif
/* the pages of [p, p + size) a trap by protection holds, readable and writable again, and the threads waiting on
   them woken */
static void trap_open(u8* p, u64 size) {
    u64 i, lo, hi, run = 0, n = 0, k;
    if (wp_pages(p, size, &lo, &hi)) return;
    for (i = lo; i <= hi; i++) {
        if (i < hi &&
            (atomic_load_explicit(&atomic_load_explicit(&g_wp, memory_order_relaxed)[i], memory_order_relaxed) &
             WP_TRAP)) {
            if (wp_lock(i) & WP_TRAP) {
                if (!n) run = i;
                n++;
                continue;
            }
            wp_unlock(i, (u8)(atomic_load_explicit(&atomic_load_explicit(&g_wp, memory_order_relaxed)[i],
                                                   memory_order_relaxed) &
                              ~WP_LOCK));
        }
        if (!n) continue;
        if (mprotect(g_wp_base + (run << g_wp_shift), (size_t)(n << g_wp_shift), PROT_READ | PROT_WRITE | g_vm_exec)) {
            if (errno != ENOMEM) fatal("Could not let trapped guest memory go (error %d)", errno);
            wp_shed(); /* mappings to spare, from the write tracking's */
            if (mprotect(g_wp_base + (run << g_wp_shift), (size_t)(n << g_wp_shift), PROT_READ | PROT_WRITE | g_vm_exec))
                fatal("Could not let trapped guest memory go (error %d)", errno);
        }
        atomic_fetch_sub_explicit(&g_wp_held, n, memory_order_relaxed);
        /* before the pages go: a fault that raced this finds them writable, and the count moved (wp_fault) */
        atomic_fetch_add_explicit(&g_wp_opened, 1, memory_order_seq_cst);
        /* written: what landed came through the mirror */
        for (k = run; k < run + n; k++)
            wp_unlock(k, (u8)((atomic_load_explicit(&atomic_load_explicit(&g_wp, memory_order_relaxed)[k],
                                                    memory_order_relaxed) &
                               WP_ARMED) |
                              WP_MAPPED));
        n = 0;
    }
    trap_wake();
}
static void trap_wake(void) {
    atomic_fetch_add_explicit(&g_trap_gen, 1, memory_order_seq_cst);
    trap_futex_wake(&g_trap_gen);
}
static int trap_signal_init(void (*fault)(u8* p, int write, u32 tid)) {
    pthread_t t;
    pthread_attr_t a;
    u32 k;
    if (!atomic_load_explicit(&g_wp, memory_order_acquire) || g_alias < 0 || !fault) return -1;
    for (k = 0; k < TRAP_RING; k++) atomic_store_explicit(&g_trap_ring[k].seq, k, memory_order_relaxed);
    g_trap_cb = fault;
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&t, &a, trap_signal_thread, NULL)) {
        pthread_attr_destroy(&a);
        return -1;
    }
    pthread_attr_destroy(&a);
    atomic_store_explicit(&g_trap_signal, 1, memory_order_release);
    return 0;
}
int plat_trap_init(void (*fault)(u8* p, int write, u32 tid)) {
    if (traps_by_signal() || !g_uffd_minor_on()) return trap_signal_init(fault);
#if SNX_UFFD_MINOR
    pthread_t t;
    pthread_attr_t a;
    if (!g_uffd_minor || g_alias < 0 || !fault) return -1;
    g_trap_fault = fault;
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&t, &a, trap_land_thread, NULL) || pthread_create(&t, &a, trap_thread, NULL)) {
        pthread_attr_destroy(&a);
        return -1; /* a landing thread without its reader waits for nothing */
    }
    pthread_attr_destroy(&a);
    return 0;
#else
    return -1;
#endif
}
/* traps by protection: the pages inaccessible, under their states' locks */
static int trap_signal_arm(u8* p, u64 size) {
    u64 i, lo, hi, added = 0;
    int r;
#if SNX_UFFD
    if (atomic_load_explicit(&g_pagemap, memory_order_acquire) >= 0) { /* out of the written-page scans, as below */
        struct uffdio_range unreg = {(u64)(uintptr_t)p, size};
        if (ioctl(g_uffd, UFFDIO_UNREGISTER, &unreg) && errno != ENOENT) return -1;
    }
#endif
    if (wp_pages(p, size, &lo, &hi)) return -1;
    for (i = lo; i < hi; i++)
        if (!(wp_lock(i) & (WP_PROT | WP_TRAP))) added++;
    r = mprotect(p, (size_t)size, PROT_NONE) ? -1 : 0;
    if (r && errno == ENOMEM) { /* mappings to spare, from the write tracking's: its pages here stay locked */
        for (i = lo; i < hi; i++)
            wp_unlock(i, (u8)(atomic_load_explicit(&atomic_load_explicit(&g_wp, memory_order_relaxed)[i],
                                                   memory_order_relaxed) &
                              ~WP_LOCK));
        wp_shed();
        added = 0;
        for (i = lo; i < hi; i++)
            if (!(wp_lock(i) & (WP_PROT | WP_TRAP))) added++;
        r = mprotect(p, (size_t)size, PROT_NONE) ? -1 : 0;
    }
    /* counted against the budget, which the tracking then has less of: they can't be refused */
    if (!r) atomic_fetch_add_explicit(&g_wp_held, added, memory_order_relaxed);
    for (i = lo; i < hi; i++) {
        u8 s = (u8)(atomic_load_explicit(&atomic_load_explicit(&g_wp, memory_order_relaxed)[i], memory_order_relaxed) &
                    ~WP_LOCK);
        wp_unlock(i, r ? (u8)(s & ~WP_CLEAN) : (u8)((s & ~(WP_PROT | WP_CLEAN)) | WP_ARMED | WP_TRAP));
    }
    return r;
}
/* [p, p + size), which a trap lets go, watched for writes again and read as written: what landed came through the
   mirror. A trap by protection opens the pages only after, since a write made between the opening and the watch would
   be in no scan's sight, and a scan then would stand for its write epoch without it (gpu/vk: vk_written_since scans
   memory once an epoch). They stay mapped meanwhile, so what a scan in between protects stays protected once open
   (userfaultfd's let-go maps them first: plat_trap_continue) */
static void trap_watched(u8* p, u64 size) {
    wp_armed(p, size, 0);
    if (atomic_load_explicit(&g_pagemap, memory_order_acquire) >= 0) ww_remapped(p, size);
}
#if SNX_UFFD_MINOR
/* the write watch's registrations on [p, p + size) let go, found by PAGEMAP_SCAN (a range in asynchronous
   write-protect mode is PAGE_IS_WPALLOWED). The pages in minor mode keep theirs. 0, or -1 with errno */
static int trap_unregister_wp(int pm, u8* p, u64 size) {
    struct page_region regions[64];
    u64 start = (u64)(uintptr_t)p, end = start + size;
    while (start < end) {
        struct pm_scan_arg arg = {.size = sizeof arg,
                                  .start = start,
                                  .end = end,
                                  .vec = (u64)(uintptr_t)regions,
                                  .vec_len = sizeof regions / sizeof *regions,
                                  .category_mask = PAGE_IS_WPALLOWED,
                                  .return_mask = PAGE_IS_WPALLOWED};
        const int n = ioctl(pm, PAGEMAP_SCAN, &arg);
        if (n < 0) return -1;
        for (int i = 0; i < n; i++) {
            struct uffdio_range r = {regions[i].start, regions[i].end - regions[i].start};
            if (ioctl(g_uffd, UFFDIO_UNREGISTER, &r) && errno != ENOENT) return -1;
        }
        /* a full vector may have stopped the walk early: on from where it stopped */
        if ((u64)n < arg.vec_len || !arg.walk_end || arg.walk_end >= end) break;
        start = arg.walk_end;
    }
    return 0;
}
/* [p, p + size) in minor mode, in place of the write watch's registration. The kernel won't add minor mode where a WP
   registration is (EBUSY), so that one goes first, and only that one: a page in minor mode already may have a thread
   asleep in a fault on it, and Linux 7.3 wakes that thread when the page is unregistered. Before the register, the
   page is in no mode, and the thread maps it with the bytes it has, the CPU's, with no fault for the new owner to land
   on. A register of a range in minor mode already changes nothing and wakes nothing */
static int trap_register_minor(u8* p, u64 size) {
    struct uffdio_register reg = {.range = {(u64)(uintptr_t)p, size}, .mode = UFFDIO_REGISTER_MODE_MINOR};
    if (!ioctl(g_uffd, UFFDIO_REGISTER, &reg)) return 0;
    if (errno != EBUSY) return -1;
    const int pm = atomic_load_explicit(&g_pagemap, memory_order_acquire);
    if (pm < 0 || trap_unregister_wp(pm, p, size)) { /* the watch is off: the whole range, as a last resort */
        struct uffdio_range unreg = {(u64)(uintptr_t)p, size};
        if (ioctl(g_uffd, UFFDIO_UNREGISTER, &unreg) && errno != ENOENT) return -1;
    }
    reg = (struct uffdio_register){.range = {(u64)(uintptr_t)p, size}, .mode = UFFDIO_REGISTER_MODE_MINOR};
    return ioctl(g_uffd, UFFDIO_REGISTER, &reg) ? -1 : 0;
}
#endif
int plat_trap_arm(u8* p, u64 size) {
    SNX_ZONE_T(z_arm, "plat trap arm",
               atomic_load_explicit(&g_trap_signal, memory_order_acquire) ? "signal" : "uffd minor");
    if (atomic_load_explicit(&g_trap_signal, memory_order_acquire)) return trap_signal_arm(p, size);
#if SNX_UFFD_MINOR
    wp_armed(p, size, 1); /* left out of scans from now: what the trap lands reads as written when it lets go */
    if (trap_register_minor(p, size)) return -1;
    /* the pages leave the page tables and stay in the pool: the next access is a minor fault */
    if (madvise(p, (size_t)size, MADV_DONTNEED)) return -1;
    /* A page armed again may have a thread asleep in a fault on it, whose fault a landing took already and left to the
       let_go that now finds this owner there and keeps the page trapped. Its registration in minor mode stayed, so
       nothing woke that thread, and it would sleep for good: woken, it faults again and lands this owner */
    struct uffdio_range wake = {(u64)(uintptr_t)p, size};
    return ioctl(g_uffd, UFFDIO_WAKE, &wake) ? -1 : 0;
#else
    (void)p;
    (void)size;
    return -1;
#endif
}
int plat_trap_continue(u8* p, u64 size) {
    if (atomic_load_explicit(&g_trap_signal, memory_order_acquire)) {
        SNX_ZONE_T(z_cont_sig, "plat trap continue", "signal");
        trap_watched(p, size);
        trap_open(p, size);
        return 0;
    }
#if SNX_UFFD_MINOR
    u64 page = (u64)sysconf(_SC_PAGESIZE), at = (u64)(uintptr_t)p, end = at + size;
    int one = 0; /* page by page: a range over two runs of pool pages is two mappings, which one call can't span */
    int watch = atomic_load_explicit(&g_pagemap, memory_order_acquire) >= 0;
    wp_armed(p, size, 0); /* the tracking by protection's scans see the pages from now (PAGEMAP_SCAN's: below) */
    if (watch) {
        int none = 0; /* no scan runs until the write watch has the pages (g_ww_letgo) */
        while (!atomic_compare_exchange_strong_explicit(&g_ww_letgo, &none, 1, memory_order_seq_cst,
                                                        memory_order_seq_cst)) {
            none = 0;
            sched_yield();
        }
        while (atomic_load_explicit(&g_ww_scans, memory_order_seq_cst)) sched_yield(); /* waits stay out of the zone */
    }
    SNX_ZONE_T(z_cont_uffd, "plat trap continue", "uffd minor");
    while (at < end) {
        struct uffdio_continue c;
        struct uffdio_range w;
        memset(&c, 0, sizeof c);
        c.range.start = at;
        c.range.len = one ? page : end - at;
        if (!ioctl(g_uffd, UFFDIO_CONTINUE, &c)) {
            at += c.range.len;
            one = 0;
            continue;
        }
        if (c.mapped > 0) { /* the kernel stopped partway (EAGAIN): the rest is asked for again */
            at += (u64)c.mapped;
            continue;
        }
        if (errno == EAGAIN) continue;
        if (!one) {
            one = 1;
            continue;
        }
        /* a page mapped already (EEXIST), registered no more (ENOENT), or not in the pool (a hole, which faults in as
           zero by itself): past it, waking whoever waits on it to fault again. A waiter left there sleeps for good */
        w.start = at;
        w.len = page;
        ioctl(g_uffd, UFFDIO_WAKE, &w);
        at += page;
        one = 0;
    }
    if (watch) {
        ww_remapped(p, size); /* the write watch's registration in place of the trap's */
        atomic_store_explicit(&g_ww_letgo, 0, memory_order_seq_cst);
    }
    return 0;
#else
    (void)p;
    (void)size;
    return -1;
#endif
}
void plat_trap_disarm(u8* p, u64 size) {
    trap_watched(p, size);
    if (atomic_load_explicit(&g_trap_signal, memory_order_acquire)) {
        trap_open(p, size); /* a page not let go yet reads the pool's contents */
        return;
    }
#if SNX_UFFD_MINOR
    struct uffdio_range r;
    if (atomic_load_explicit(&g_pagemap, memory_order_acquire) >= 0)
        return; /* the write watch's registration took its place */
    r.start = (u64)(uintptr_t)p;
    r.len = size;
    ioctl(g_uffd, UFFDIO_UNREGISTER, &r);
#else
    (void)p;
    (void)size;
#endif
}

/* the landing writes through the pool's mirror here: no trap lands in place, nor is a landed page read in place */
int plat_trap_fill(u8* p, const void* src, u64 size) {
    (void)p;
    (void)src;
    (void)size;
    return -1;
}
int plat_vm_read(const void* p, void* dst, u64 size) {
    (void)p;
    (void)dst;
    (void)size;
    return -1;
}

/* ---- a range frozen while it is copied: a write to it waits in the signal handler (fault_signal) for the thaw */
static int frozen_wait(void* a, int access);

/* A SIGSEGV or SIGBUS no access raised but sent (kill, tgkill, sigqueue), told by its code's name: si_code <= 0 is
   Linux's alone, and on Darwin x86_64 a real fault may carry 0. A debugger has one sent when it detaches passing a
   fault it held: the kernel then delivers it as SI_USER from the tracer, si_addr holding the sender's pid and uid
   instead of the fault's address. The access behind it, if any, faults again as the thread goes on. Darwin can't
   tell: its sendsig fills every SIGSEGV's and SIGBUS's code and address from the thread's last fault, sent or not
   (SEGV_ACCERR and BUS_ADRALN on arm64), so there one sent is reported as a crash. Its debuggers take faults as Mach exceptions
   and leave none behind */
static int sent_signal(const siginfo_t* si) {
    return si->si_code == SI_USER || si->si_code == SI_QUEUE
#ifdef SI_TKILL
           || si->si_code == SI_TKILL
#endif
        ;
}
/* the note of one ignored, on stderr: write(2) only, which a handler may call */
static void note_sent(int sig, const siginfo_t* si) {
    static const char head[] = "scarletnx: ignored a ", tail[] = " sent by process ";
    const char* name = sig == SIGBUS ? "SIGBUS" : "SIGSEGV";
    char msg[96], digits[24];
    size_t n, k = 0;
    unsigned long v = (unsigned long)(si->si_pid > 0 ? si->si_pid : 0);
    memcpy(msg, head, sizeof head - 1);
    n = sizeof head - 1;
    memcpy(msg + n, name, strlen(name));
    n += strlen(name);
    memcpy(msg + n, tail, sizeof tail - 1);
    n += sizeof tail - 1;
    do {
        digits[k++] = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    while (k) msg[n++] = digits[--k];
    msg[n++] = '\n';
    if (write(STDERR_FILENO, msg, n) < 0) return;
}
/* SIGSEGV or SIGBUS of a write that may be the freeze's: a protection fault (Darwin reports one as SIGBUS) */
static int access_fault(int sig, const siginfo_t* si) { return sig == SIGBUS || si->si_code == SEGV_ACCERR; }

#if defined(__PROSPERO__)
#include <stddef.h>
/* the console puts 48 bytes between uc_sigmask and uc_mcontext that the payload SDK's FreeBSD header lacks: with it,
   context_write's error code and context_pc's rip would be read 48 bytes off */
static_assert(offsetof(ucontext_t, uc_mcontext.mc_rip) == 0xe0,
              "the PS5's ucontext layout: build with the payload SDK's PS5 fork, whose sys/_ucontext.h has it");
#endif
/* whether the fault the context holds was a write: 0 where the system doesn't tell */
static int context_write(void* ctx) {
    ucontext_t* uc = (ucontext_t*)ctx;
#if defined(__linux__) && defined(__x86_64__)
    return (uc->uc_mcontext.gregs[REG_ERR] & 2) != 0; /* the page fault's error code: W/R */
#elif defined(__FreeBSD__) && defined(__x86_64__)
    return (uc->uc_mcontext.mc_err & 2) != 0; /* the same error code, as FreeBSD's trap frame keeps it */
#elif defined(__linux__) && defined(__aarch64__)
    /* the ESR record among the signal frame's extra records: WnR, of a data abort */
    const struct _aarch64_ctx* h = (const struct _aarch64_ctx*)(const void*)uc->uc_mcontext.__reserved;
    while (h->magic && h->size) {
        if (h->magic == ESR_MAGIC) return (((const struct esr_context*)(const void*)h)->esr >> 6 & 1) != 0;
        h = (const struct _aarch64_ctx*)(const void*)((const u8*)h + h->size);
    }
    return 0;
#else
    (void)uc;
    return 0;
#endif
}
/* a process without the crash handler (a test): faults that are neither the write tracking's nor the freeze's end it
   as they would have */
static void fault_signal(int sig, siginfo_t* si, void* ctx) {
    int saved = errno; /* the interrupted code's, which frozen_wait's futex and wp_fault's mprotect change */
    if (sent_signal(si)) {
        note_sent(sig, si);
        errno = saved;
        return;
    }
    if (wp_fault(si->si_addr, context_write(ctx), ctx) || frozen_wait(si->si_addr, access_fault(sig, si))) {
        errno = saved;
        return;
    }
    /* past the tracking and the freeze, a SIGBUS on a committed page of the file slots is the disk's (files_io) */
    if (sig == SIGBUS && files_io(si->si_addr)) {
        static const char m[] = FILES_IO "\n";
        ssize_t w = write(STDERR_FILENO, m, sizeof m - 1);
        (void)w;
    }
    signal(sig, SIG_DFL);
}
static _Atomic int g_fault_handler; /* plat_install_crash_handler's, or fault_signal, catches SIGSEGV and SIGBUS */
static void fault_handler_install(void) {
    struct sigaction sa;
    if (atomic_load_explicit(&g_fault_handler, memory_order_acquire)) return;
    memset(&sa, 0, sizeof sa);
    sigemptyset(&sa.sa_mask);
    sa.sa_sigaction = fault_signal;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    atomic_store_explicit(&g_fault_handler, 1, memory_order_release);
}
void plat_freeze(u8* p, u64 size) {
    fault_handler_install();
    t_plat_posix.freezing = 1;
    t_plat_posix.frz_kept = 0;
    atomic_store_explicit(&g_frz_lo, p, memory_order_release);
    atomic_store_explicit(&g_frz_hi, p + size, memory_order_release);
    atomic_store_explicit(&g_frozen, 1, memory_order_seq_cst);
    /* under the write tracking's locks: a fault it is opening a page for finishes before the freeze protects it. The
       states stay, for a move that keeps them (plat_vm_share): a page the tracking held read only still is, and a
       write to one waits for the thaw (wp_fault) */
    wp_hold(p, size, 0);
    mprotect(p, (size_t)size, PROT_READ | g_vm_exec);
    wp_let_same(p, size, 0);
}
void plat_thaw(void) {
    u8* lo = atomic_load_explicit(&g_frz_lo, memory_order_relaxed);
    u64 size = (u64)(atomic_load_explicit(&g_frz_hi, memory_order_relaxed) - lo);
    u64 a = 0, b = 0;
    /* readable and writable whatever is mapped there now (the copy's pages, or the old ones when it failed), and
       written for the write tracking. But in a range moved with its states kept (plat_vm_share): there the pages the
       tracking holds read only and unwritten stay so */
    wp_hold(lo, size, WP_MAPPED);
    const int quiet_stay =
        t_plat_posix.frz_kept && !wp_pages(lo, size, &a, &b) && lo >= g_wp_base && (b - a) << g_wp_shift == size;
    t_plat_posix.frz_kept = 0;
    if (!quiet_stay)
        mprotect(lo, (size_t)size, PROT_READ | PROT_WRITE | g_vm_exec);
    else
        for (u64 i = a, run = a; i <= b; i++) {
            if (i < b && !wp_quiet(atomic_load_explicit(&atomic_load_explicit(&g_wp, memory_order_relaxed)[i],
                                                        memory_order_relaxed)))
                continue;
            if (i > run)
                mprotect(g_wp_base + (run << g_wp_shift), (size_t)((i - run) << g_wp_shift),
                         PROT_READ | PROT_WRITE | g_vm_exec);
            run = i + 1;
        }
    atomic_store_explicit(&g_frozen, 0, memory_order_seq_cst);
    t_plat_posix.freezing = 0;
    wp_let_but(lo, size, WP_MAPPED, 1, quiet_stay);
    trap_futex_wake((_Atomic u32*)&g_frozen);
}
/* 1 when the fault at a is a write to the frozen range, which may go on now (after waiting for the thaw). The range
   is kept after the thaw, so a write that faulted just before it is let go once more. So is a protection fault
   (access) outside the range: mem.c freezes its runs one after another, and a run can be thawed and the next frozen
   before the handler of a write that faulted on the first one reads the range (a debugger holding the fault widens
   that). A write that faults again at the same address is not the freeze's */
static int frozen_wait(void* a, int access) {
    u8* lo = atomic_load_explicit(&g_frz_lo, memory_order_acquire);
    if (!lo) return 0;
    if ((u8*)a < lo || (u8*)a >= atomic_load_explicit(&g_frz_hi, memory_order_acquire)) {
        if (!access || atomic_load_explicit(&t_plat_posix.frz_retried, memory_order_relaxed) == a) return 0;
        atomic_store_explicit(&t_plat_posix.frz_retried, a, memory_order_relaxed);
        return 1;
    }
    if (!atomic_load_explicit(&g_frozen, memory_order_seq_cst)) {
        if (atomic_load_explicit(&t_plat_posix.frz_retried, memory_order_relaxed) == a)
            return 0; /* faulted again after the thaw: not the freeze's */
        atomic_store_explicit(&t_plat_posix.frz_retried, a, memory_order_relaxed);
        return 1;
    }
    atomic_store_explicit(&t_plat_posix.frz_retried, NULL, memory_order_relaxed);
    while (atomic_load_explicit(&g_frozen, memory_order_seq_cst)) { trap_futex_wait((_Atomic u32*)&g_frozen, 1); }
    return 1;
}

/* ================================================================ environment */

/* ================================================================ the crash handler */
static _Atomic int g_crash_reporting; /* a thread is reporting a crash */
static char g_main_alt_stack[PLAT_ALT_STACK_SIZE];

static void* context_pc(void* ctx) {
    ucontext_t* uc = (ucontext_t*)ctx;
#if defined(__linux__) && defined(__x86_64__)
    return (void*)(uintptr_t)uc->uc_mcontext.gregs[REG_RIP];
#elif defined(__linux__) && defined(__aarch64__)
    return (void*)(uintptr_t)uc->uc_mcontext.pc;
#elif defined(__linux__) && defined(__powerpc64__)
    return (void*)(uintptr_t)uc->uc_mcontext.gp_regs[32]; /* PT_NIP (asm/ptrace.h), glibc's and musl's alike */
#elif defined(__linux__) && defined(__mips64)
    return (void*)(uintptr_t)uc->uc_mcontext.pc; /* glibc's n64 mcontext_t, the kernel's sigcontext.sc_pc */
#elif defined(__linux__) && defined(__s390x__)
    return (void*)(uintptr_t)uc->uc_mcontext.psw.addr; /* the PSW's instruction address (glibc's __psw_t) */
#elif defined(__FreeBSD__) && defined(__x86_64__)
    return (void*)(uintptr_t)uc->uc_mcontext.mc_rip;
#elif defined(__FreeBSD__) && defined(__aarch64__)
    return (void*)(uintptr_t)uc->uc_mcontext.mc_gpregs.gp_elr;
#elif defined(__APPLE__) && defined(__aarch64__)
    return (void*)(uintptr_t)__darwin_arm_thread_state64_get_pc(uc->uc_mcontext->__ss);
#elif defined(__APPLE__) && defined(__x86_64__)
    return (void*)(uintptr_t)uc->uc_mcontext->__ss.__rip;
#else
    (void)uc;
    return NULL;
#endif
}
/* the code, stack and return addresses of the access the context holds, for a trap's report: 0 for one this host's
   context doesn't give here (the report says so) */
static void context_frame(void* ctx, TrapWaitCtx* w) {
    w->pc = (uintptr_t)context_pc(ctx);
    w->sp = w->lr = 0;
#if defined(__linux__) && defined(__x86_64__)
    w->sp = (uintptr_t)((ucontext_t*)ctx)->uc_mcontext.gregs[REG_RSP];
#elif defined(__linux__) && defined(__aarch64__)
    w->sp = (uintptr_t)((ucontext_t*)ctx)->uc_mcontext.sp;
    w->lr = (uintptr_t)((ucontext_t*)ctx)->uc_mcontext.regs[30]; /* a leaf (memcpy) leaves its caller only here */
#endif
}

static void crash_signal(int sig, siginfo_t* si, void* ctx) {
    int idle = 0, saved = errno; /* the interrupted code's, which frozen_wait's futex changes */
    void* fault;
    /* sent, not raised (sent_signal): a debugger's leftover of plat_freeze's fault, the runtime's one SIGSEGV trap
       (its guest-memory traps are userfaultfd's, which raise none) */
    if ((sig == SIGSEGV || sig == SIGBUS) && sent_signal(si)) {
        note_sent(sig, si);
        errno = saved;
        return;
    }
    /* a write the tracking protected the page against (wp_fault), or a write to memory frozen while it moves
       (plat_freeze), which goes on once the move is done */
    if ((sig == SIGSEGV || sig == SIGBUS) &&
        (wp_fault(si->si_addr, context_write(ctx), ctx) || frozen_wait(si->si_addr, access_fault(sig, si)))) {
        errno = saved;
        return;
    }
    /* a fault inside the report itself */
    if (t_plat_posix.crashed) _exit(1);
    t_plat_posix.crashed = 1;
    /* one report at a time: it ends the process, so a second crashing thread just waits for that */
    if (!atomic_compare_exchange_strong_explicit(&g_crash_reporting, &idle, 1, memory_order_seq_cst,
                                                 memory_order_seq_cst))
        for (;;) pause();
    log_crash_mode();
    /* past the tracking and the freeze, a SIGBUS on a committed page of the file slots is the disk's (files_io) */
    if (sig == SIGBUS && files_io(si->si_addr)) logf_(0, "*** " FILES_IO " ***\n");
    /* for SIGILL and SIGFPE si_addr is the instruction, not an address it touched */
    fault = sig == SIGSEGV || sig == SIGBUS ? si->si_addr : NULL;
    nce_crash_context(ctx, fault); /* the guest's registers, when the native code of the game crashed */
    crash_report(context_pc(ctx), fault, sig);
    _exit(1);
}

/* abort() (a driver's assert, a failed allocation in a library): say so, then let it go on to end the process */
static void abort_signal(int sig) {
    log_crash_mode();
    logf_(0, "*** Shutdown: abort() (signal %d), probably the video driver or out of memory ***\n", sig);
}

void plat_install_crash_handler(void) {
    static const int sigs[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE};
    struct sigaction sa;
    stack_t ss;
    size_t i;
    memset(&ss, 0, sizeof ss);
    ss.ss_sp = g_main_alt_stack;
    ss.ss_size = sizeof g_main_alt_stack;
    sigaltstack(&ss, NULL);
    memset(&sa, 0, sizeof sa);
    sigemptyset(&sa.sa_mask);
    sa.sa_sigaction = crash_signal;
    /* NODEFER: a fault during the report re-enters the handler, which ends the process, instead of hanging. RESTART:
       a sent signal it ignores (sent_signal) may land in a system call, which goes on instead of failing with EINTR;
       a fault interrupts none */
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER | SA_RESTART;
    for (i = 0; i < sizeof sigs / sizeof *sigs; i++) sigaction(sigs[i], &sa, NULL);
    atomic_store_explicit(&g_fault_handler, 1, memory_order_release);
    memset(&sa, 0, sizeof sa);
    sigemptyset(&sa.sa_mask);
    sa.sa_handler = abort_signal;
    sa.sa_flags = SA_RESETHAND | SA_ONSTACK;
    sigaction(SIGABRT, &sa, NULL);
}
/* the fault signals' handler sees a fault in the game's code already: nothing to note, nothing to put back */
void plat_crash_code_module(const void* inside) { (void)inside; }
void plat_crash_handler_check(void) {}

void plat_prof_start(void) {}

/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* The crash report: what failed, where (the game's recompiled code or the runtime itself), on which thread and with
   which registers, then the end of the run. The crash handler calls it with the log in crash mode */
#if !defined(_WIN32) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE /* dladdr, before any header */
#endif
#include "nx/runtime/main.h"
#include "nx/hle/hle.h"
#include "nx/hle/kernel/kernel.h"
#include "nx/memory/mem.h"
#include "nx/runtime/arm.h"
#include "nx/runtime/loader.h"
#include "nx/runtime/platform/log.h"
#include "nx/runtime/platform/plat.h"
#include "common/platform/thread.h"  /* plat_thread_note_get */
#include "common/utilities/common.h" /* snx_thread_name_get */
#include <stdatomic.h>
#if !defined(_WIN32)
#include <dlfcn.h>
#include <signal.h>
#include <string.h>
#if !defined(__ANDROID__)
#include <execinfo.h>
#endif
#endif

#if defined(__ELF__)
/* the start of the runtime's own image, for addr2line: the linker defines it for an executable and a library alike */
[[gnu::weak, gnu::visibility("hidden")]] extern const char __ehdr_start[];
#endif

#define NEAR_FUNCTION ((u64)1 << 20)   /* a host pc this far past a recompiled function's start is still in it */
#define RUNTIME_WINDOW ((u64)256 << 20) /* the runtime's image is smaller than this */

#if defined(_WIN32)
/* the module p lies in: its base, and its file's name without the folders into name (a game log's crash lines carry no
   path); 0 when p is in none */
static u64 module_at(const void* p, char* name, size_t size) {
    HMODULE m = NULL;
    wchar_t path[MAX_PATH];
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCWSTR)p, &m) ||
        !m)
        return 0;
    DWORD n = GetModuleFileNameW(m, path, MAX_PATH);
    const wchar_t* file = path;
    for (DWORD i = 0; i < n && i < MAX_PATH; i++)
        if (path[i] == L'\\' || path[i] == L'/') file = path + i + 1;
    if (!n || !WideCharToMultiByte(CP_UTF8, 0, file, -1, name, (int)size, NULL, NULL)) snprintf(name, size, "?");
    return (u64)(size_t)m;
}
#endif

static const char* crash_kind(void* fault, int sig) {
#if defined(_WIN32)
    (void)fault; /* the exception's code says it */
    switch ((unsigned long)sig) {
        case 0xC0000005ul: /* EXCEPTION_ACCESS_VIOLATION */
        case 0xC0000006ul: return "invalid memory access"; /* EXCEPTION_IN_PAGE_ERROR */
        case 0xC000001Dul: return "illegal instruction";
        case 0xC0000096ul: return "privileged instruction";
        case 0xC000008Eul: /* the float exceptions, then integer division by zero and overflow */
        case 0xC0000090ul:
        case 0xC0000091ul:
        case 0xC0000094ul:
        case 0xC0000095ul: return "arithmetic error";
        default: return "exception";
    }
#else
    if (fault || sig == SIGSEGV || sig == SIGBUS) return "invalid memory access";
    return sig == SIGILL ? "illegal instruction" : sig == SIGFPE ? "arithmetic error" : "crash";
#endif
}

/* the recompiled function whose host code starts closest below pc: 1 with its guest address and pc's offset in it */
static int game_function_at(u64 pc, u64* guest, u64* offset) {
    u64 best = 0;
    u32 i;
    if (!g_mod || !g_mod->entry_fn) return 0;
    for (i = 0; i < g_mod->nentries; i++) {
        u64 fn = (u64)(size_t)atomic_load_explicit(&g_mod->entry_fn[i], memory_order_relaxed);
        if (fn <= pc && fn > best) {
            best = fn;
            *guest = g_mod->entry_addr[i];
        }
    }
    if (!best || pc - best >= NEAR_FUNCTION) return 0;
    *offset = pc - best;
    return 1;
}

/* where host_pc is: the game's code, or the runtime's own with its offset for addr2line */
static void report_place(void* host_pc) {
    u64 pc = (u64)(size_t)host_pc, guest = 0, offset = 0;
    u32 block;
    if (game_function_at(pc, &guest, &offset)) {
        WARN("  inside the recompiled code of game function %llx (+%llx on the host)\n", (unsigned long long)guest,
             (unsigned long long)offset);
        return;
    }
    block = arm_block_at(host_pc, &offset);
    if (block) {
        WARN("  inside the recompiled %s block %x (+%llx on the host)\n", block & 1 ? "Thumb" : "A32", block & ~1u,
             (unsigned long long)offset);
        return;
    }
#if defined(_WIN32)
    {
        u64 base = (u64)(size_t)GetModuleHandleW(NULL);
        if (pc >= base && pc - base < RUNTIME_WINDOW) {
            WARN("  in the runtime itself (exe offset +%llx), on %s\n", (unsigned long long)(pc - base),
                 kthread_cur() ? "a game thread" : "one of the runtime's threads");
            return;
        }
    }
    /* a library's, as dladdr says it elsewhere: which DLL, at an offset a debugger takes, and the host frames */
    {
        char name[MAX_PATH];
        u64 base = module_at(host_pc, name, sizeof name);
        if (base) {
            void* bt[24];
            WARN("  in %s +%llx (?), on %s\n", name, (unsigned long long)(pc - base),
                 kthread_cur() ? "a game thread" : "one of the runtime's threads");
            const USHORT n = RtlCaptureStackBackTrace(0, 24, bt, NULL);
            logf_(0, "  host frames:");
            for (USHORT i = 0; i < n; i++) {
                const u64 b = module_at(bt[i], name, sizeof name);
                if (b)
                    logf_(0, " %s+%llx", name, (unsigned long long)((u64)(size_t)bt[i] - b));
                else
                    logf_(0, " %p", bt[i]);
            }
            logf_(0, "\n");
            return;
        }
    }
#elif defined(__ELF__)
    if (__ehdr_start) {
        u64 base = (u64)(size_t)__ehdr_start;
        if (pc >= base && pc - base < RUNTIME_WINDOW) {
            WARN("  in the runtime itself (exe offset +%llx)\n", (unsigned long long)(pc - base));
            return;
        }
    }
#endif
#if !defined(_WIN32)
    /* a library's: which one, at an offset addr2line takes, and the host frames that led there */
    {
        Dl_info di;
        int found = dladdr(host_pc, &di) && di.dli_fbase;
        if (found) {
            const char* name =
                di.dli_fname && strrchr(di.dli_fname, '/') ? strrchr(di.dli_fname, '/') + 1 : di.dli_fname;
            WARN("  in %s +%llx (%s), on %s\n", name ? name : "?",
                 (unsigned long long)((const u8*)host_pc - (const u8*)di.dli_fbase), di.dli_sname ? di.dli_sname : "?",
                 kthread_cur() ? "a game thread" : "one of the runtime's threads");
        }
#if !defined(__ANDROID__) && !defined(__FreeBSD__) /* Android's libc has dladdr but not backtrace */
        {
            void* bt[24];
            int n = backtrace(bt, 24);
            logf_(0, "  host frames:");
            for (int i = 0; i < n; i++)
                if (dladdr(bt[i], &di) && di.dli_fbase)
                    logf_(0, " %s+%llx",
                          di.dli_fname && strrchr(di.dli_fname, '/') ? strrchr(di.dli_fname, '/') + 1 : "?",
                          (unsigned long long)((const u8*)bt[i] - (const u8*)di.dli_fbase));
                else
                    logf_(0, " %p", bt[i]);
            logf_(0, "\n");
        }
#endif
        if (found) return;
    }
#endif
    WARN("  outside the game's code and the runtime (a library's)\n");
}

void crash_report(void* host_pc, void* fault, int sig) {
    const char* kind = crash_kind(fault, sig);
    u8* f = (u8*)fault;
    KThread* t = kthread_cur();
    char memory[256], hint[512];
    int in_guest = g_mem && f >= g_mem && (u64)(f - g_mem) < AS_SIZE;
    u64 guest = in_guest ? (u64)(f - g_mem) : 0;
#if defined(_WIN32)
    WARN("\n*** Crash (exception 0x%08lx) at host pc=%p", (unsigned long)sig, host_pc);
#else
    WARN("\n*** Crash (signal %d) at host pc=%p", sig, host_pc);
#endif
    if (fault && in_guest)
        WARN(", access to %p (game address %llx) ***\n", fault, (unsigned long long)guest);
    else if (fault)
        WARN(", access to %p ***\n", fault);
    else
        WARN(" ***\n");
    WARN("  %s\n", kind);
    /* the header gives a fault in the reservation its game address; past its end is a layout smaller than the
       console's, and under NCE, where g_mem is 0, the guest's addresses are the host's and only this places them */
    if (fault && !in_guest && mem_reserved()) {
        char place[256];
        mem_place(fault, place, sizeof place);
        WARN("  %s\n", place);
    }
    report_place(host_pc);
    /* the low pages are never mapped: a small value that a game takes for a pointer (a null from an allocation that
       failed, or a field of a table it read wrong) lands there once the field's offset is added */
    if (fault && in_guest && guest < ((u64)16 << 20) && mem_short_hint(hint, sizeof hint))
        WARN("  a small value plus a field's offset: a pointer a game read wrong, or one it failed to get, does this. %s\n",
             hint);
    fs_save_report(); /* a save a newer version wrote, which a game often crashes on */
    if (t) {
        WARN("  thread %llu (%s)\n", (unsigned long long)t->id, t->name);
        if (fault && in_guest) kernel_dump_libc_fault(&t->cpu, guest); /* a copy the runtime ran for the game */
        kernel_dump_regs(&t->cpu);
    } else {
        /* a driver's own thread has no note, and its name says whose it is */
        char name[64];
        const char* note = plat_thread_note_get();
        snx_thread_name_get(name, sizeof name);
        if (name[0])
            WARN("  on one of the runtime's threads, not the game's: \"%s\"\n", name);
        else
            WARN("  on one of the runtime's threads, not the game's, which the system gives no name\n");
        if (note[0])
            WARN("  it was %s\n", note);
        else
            WARN("  it noted nothing it was doing (the runtime notes the driver's compiles of the game's pipelines)\n");
    }
    if (mem_reserved()) {
        char foreign[512];
        mem_report(memory, sizeof memory);
        WARN("  memory: %s\n", memory);
        /* under NCE another owner's mapping over guest memory makes a crash of its own */
        if (mem_foreign(foreign, sizeof foreign) > 0)
            WARN("  the guest's addresses hold what is not the game's: %s\n", foreign);
    }
    fatal_as(SNX_ERROR_CRASH, "The game crashed (%s). See the .log for details.", kind);
}

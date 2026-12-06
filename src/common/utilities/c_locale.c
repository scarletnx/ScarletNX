/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* c_locale.h: strtod and vsnprintf under a C locale of their own (uselocale on the calling thread, Windows' _l
   functions), made at the first call */
#ifdef __linux__
#define _POSIX_C_SOURCE 200809L
#endif
#include "common/utilities/c_locale.h"
#include <errno.h>
#include <locale.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__APPLE__) || defined(__FreeBSD__)
#include <xlocale.h>
#endif

#ifdef _WIN32
typedef _locale_t CLocale;
#else
typedef locale_t CLocale;
#endif
/* the one made first; a thread that made another at the same time frees its own */
static struct {
    _Atomic(CLocale) c;
} g_c_locale;

static CLocale c_locale(void) {
    CLocale had = atomic_load_explicit(&g_c_locale.c, memory_order_acquire);
    if (had) return had;
#ifdef _WIN32
    CLocale made = _create_locale(LC_ALL, "C");
#else
    CLocale made = newlocale(LC_ALL_MASK, "C", (locale_t)0);
#endif
    if (!made) {
        fprintf(stderr, "scarletnx: no C locale to read and write numbers in (%s)\n", strerror(errno));
        exit(1);
    }
    if (atomic_compare_exchange_strong_explicit(&g_c_locale.c, &had, made, memory_order_acq_rel, memory_order_acquire))
        return made;
#ifdef _WIN32
    _free_locale(made);
#else
    freelocale(made);
#endif
    return had;
}

double snx_strtod(const char* s, char** end) {
#ifdef _WIN32
    return _strtod_l(s, end, c_locale());
#else
    locale_t was = uselocale(c_locale());
    double d = strtod(s, end);
    uselocale(was);
    return d;
#endif
}

int snx_snprintf_c(char* out, size_t size, const char* fmt, ...) {
    va_list args;
    int n;
    va_start(args, fmt);
#ifdef _WIN32
    /* UCRT's vsnprintf, C99's count and end, in the locale given */
    n = __stdio_common_vsprintf(_CRT_INTERNAL_LOCAL_PRINTF_OPTIONS | _CRT_INTERNAL_PRINTF_STANDARD_SNPRINTF_BEHAVIOR,
                                out, size, fmt, c_locale(), args);
#else
    locale_t was = uselocale(c_locale());
    n = vsnprintf(out, size, fmt, args);
    uselocale(was);
#endif
    va_end(args);
    return n;
}

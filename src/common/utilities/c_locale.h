/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* Numbers in the C locale, whatever the process's: a library a program loads can set the user's (GTK's
   setlocale(LC_ALL, "") in a windowed run), where strtod reads "0.5" as 0 and %g writes "0,5". For the numbers that
   are read back or handed on (settings, layouts, a file another program reads), not the text a person reads */
#ifndef SNX_C_LOCALE_H
#define SNX_C_LOCALE_H
#include <stddef.h>

double snx_strtod(const char* s, char** end);
/* snprintf's count and end */
[[gnu::format(printf, 3, 4)]] int snx_snprintf_c(char* out, size_t size, const char* fmt, ...);
#endif

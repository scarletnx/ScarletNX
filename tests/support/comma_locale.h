/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* The process in a locale whose decimal point is a comma, as a library that calls setlocale(LC_ALL, "") (GTK in a
   windowed run) leaves a user's: what a number read or written in the C locale has to hold under */
#ifndef SNX_TEST_COMMA_LOCALE_H
#define SNX_TEST_COMMA_LOCALE_H
#include <locale.h>
#include <stdio.h>
#include <string.h>

/* the first of these installed with a decimal comma, now the process's: its name; NULL, the C locale back, for none */
static inline const char* test_comma_locale(void) {
    static const char* const names[] = {"de_DE.UTF-8", "pt_BR.UTF-8", "fr_FR.UTF-8", "es_ES.UTF-8", "it_IT.UTF-8",
                                        "ru_RU.UTF-8", "nl_NL.UTF-8", "de_DE.utf8",  "pt_BR.utf8",  "de_DE",
                                        "de-DE",       "pt-BR",       "fr-FR"};
    for (size_t i = 0; i < sizeof names / sizeof *names; i++)
        if (setlocale(LC_ALL, names[i]) && !strcmp(localeconv()->decimal_point, ",")) return names[i];
    setlocale(LC_ALL, "C");
    return NULL;
}
/* what a test says where none is installed: its cases under a decimal comma did not run */
static inline void test_comma_locale_skip(const char* test) {
    printf("SKIP %s's numbers under a decimal comma: no de_DE, pt_BR, fr_FR, es_ES, it_IT, ru_RU or nl_NL locale is "
           "installed\n",
           test);
}
#endif

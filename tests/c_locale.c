/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* c_locale.h under a process locale whose decimal point is a comma: snx_strtod reads "0.25" whole, where the host's
   strtod stops at the point and gives 0, and snx_snprintf_c writes a point; snx_parse_seconds reads "2.5" seconds.
   The process's locale is as it was after them */
#include "common/utilities/c_locale.h"
#include "common/utilities/common.h"
#include "support/comma_locale.h"
#include <stdlib.h>

static int failures;
static void check(int ok, const char* what) {
    if (!ok) {
        fprintf(stderr, "FAIL: %s\n", what);
        failures++;
    }
}

int main(void) {
    const char* name = test_comma_locale();
    if (!name) {
        test_comma_locale_skip("c_locale");
        return 0;
    }
    char* end;
    if (strtod("0.25", &end) != 0.0 || *end != '.') /* a C library whose strtod reads a point in every locale */
        printf("c_locale: the host's strtod reads 0.25 whole under %s too\n", name);
    const char* q = "0.25 rest";
    check(snx_strtod(q, &end) == 0.25 && end == q + 4, "snx_strtod reads 0.25 and ends after it");
    check(snx_strtod("1.5e2", NULL) == 150.0, "snx_strtod reads an exponent");
    char out[32];
    check(snx_snprintf_c(out, sizeof out, "%.3f %g %d", 0.5, 0.25, 7) == 12 && !strcmp(out, "0.500 0.25 7"),
          "snx_snprintf_c writes a point");
    check(snx_snprintf_c(out, 4, "%g", 12.5) == 4 && !strcmp(out, "12."), "snx_snprintf_c cuts as snprintf does");
    double seconds = 0;
    check(snx_parse_seconds("2.5", &seconds) && seconds == 2.5, "snx_parse_seconds reads 2.5 seconds");
    check(!strcmp(localeconv()->decimal_point, ","), "the process's locale is as it was");
    setlocale(LC_ALL, "C");
    if (!failures) printf("c_locale: ok under %s\n", name);
    return failures != 0;
}

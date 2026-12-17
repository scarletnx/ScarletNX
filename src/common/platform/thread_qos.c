/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* Thread Quality of Service / scheduling classes (thread.h). A file of its own, so tests that stub thread.c or
   thread_spawn.c still link plat_thread_set_qos without duplicate symbols. */
#include "common/platform/thread.h"
#include <errno.h>
#if defined(__APPLE__)
#include <pthread/qos.h>
#endif

int plat_thread_set_qos(int qos) {
#if defined(__APPLE__)
    static const qos_class_t classes[] = {
        [PLAT_QOS_BACKGROUND] = QOS_CLASS_BACKGROUND,
        [PLAT_QOS_UTILITY] = QOS_CLASS_UTILITY,
        [PLAT_QOS_DEFAULT] = QOS_CLASS_DEFAULT,
        [PLAT_QOS_USER_INITIATED] = QOS_CLASS_USER_INITIATED,
        [PLAT_QOS_USER_INTERACTIVE] = QOS_CLASS_USER_INTERACTIVE,
    };
    const qos_class_t c = (unsigned)qos < sizeof classes / sizeof classes[0] ? classes[qos] : QOS_CLASS_DEFAULT;
    const int r = pthread_set_qos_class_self_np(c, 0);
    if (r) errno = r;
    return r ? -1 : 0;
#elif defined(_WIN32)
    static const int prios[] = {
        [PLAT_QOS_BACKGROUND] = THREAD_PRIORITY_IDLE,
        [PLAT_QOS_UTILITY] = THREAD_PRIORITY_LOWEST,
        [PLAT_QOS_DEFAULT] = THREAD_PRIORITY_NORMAL,
        [PLAT_QOS_USER_INITIATED] = THREAD_PRIORITY_ABOVE_NORMAL,
        [PLAT_QOS_USER_INTERACTIVE] = THREAD_PRIORITY_HIGHEST,
    };
    const int p = (unsigned)qos < sizeof prios / sizeof prios[0] ? prios[qos] : THREAD_PRIORITY_NORMAL;
    return SetThreadPriority(GetCurrentThread(), p) ? 0 : -1;
#else
    (void)qos;
    return 0;
#endif
}

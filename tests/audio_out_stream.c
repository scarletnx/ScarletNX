/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* An output stream of the Ounce's SDK (src/nx/nn/audio_stream.c) on a host output whose device plays a thousandth
   slower than the clock, under a game that keeps the stream's ring full: the frames leave the ring in guest time as
   before, and what the host still holds when the clock's turn gives it more, how far the sound trails the game, stays
   near the renderers' target (src/nx/hle/services/audio_host.c), with the log's line about it every 10 s */
#include "nx/hle/services/services_int.h"
#include "nx/runtime/ini.h"
#include <stdarg.h>

#include "nx/nn/audio_stream.c"
#include "nx/hle/services/audio_host.c"

u8* g_mem;
Settings g_settings;
/* the host output: from its start its device takes 10 ms of stereo every 10.01 ms, playing silence for what it does
   not find */
struct PAudio {
    u64 next, silent;
    u32 held; /* bytes */
    int started;
};
/* the guest's time, the checks, the log's last line that is no warning and how many there were, and the output */
static struct {
    u64 now;
    unsigned checks, lines;
    char last_line[512];
    CPU cpu;
    PAudio host;
} g_test;

static void test_fail(const char* expression, int line) {
    fprintf(stderr, "audio_out_stream.c:%d: check failed: %s\n", line, expression);
    exit(1);
}
#define CHECK(expr)                                                                                                    \
    do {                                                                                                               \
        g_test.checks++;                                                                                               \
        if (!(expr)) test_fail(#expr, __LINE__);                                                                       \
    } while (0)

/* single-threaded: the timing is what is checked */
void pm_init(PMutex* m) { (void)m; }
void pm_lock(PMutex* m) { (void)m; }
void pm_unlock(PMutex* m) { (void)m; }
u64 guest_ns(void) { return g_test.now; }
void logf_(int level, const char* format, ...) {
    va_list ap;
    if (!level) return;
    va_start(ap, format);
    vsnprintf(g_test.last_line, sizeof g_test.last_line, format, ap);
    va_end(ap);
    g_test.lines++;
}
void kobj_unref(KObj* o) {
    if (o) o->refs--;
}
void kevent_signal(KEvent* e) { e->signaled = 1; }
KEvent* hook_attach_event(CPU* c, u64 event, const char* name) {
    (void)c, (void)event, (void)name;
    return NULL;
}
/* the microphone and its noise reduction, which an output stream never opens */
PMic* plat_mic_open(u32 rate, const char* device) {
    (void)rate, (void)device;
    test_fail("an output stream opened a microphone", __LINE__);
    return NULL;
}
void plat_mic_close(PMic* m) { CHECK(m == NULL); }
u32 plat_mic_available(PMic* m) {
    (void)m;
    return 0;
}
u32 plat_mic_read(PMic* m, i16* samples, u32 frames) {
    (void)m, (void)samples, (void)frames;
    return 0;
}
SnxDenoise* snx_denoise_new(u32 rate, u32 block, int method) {
    (void)rate, (void)block, (void)method;
    return NULL;
}
int snx_denoise_method(const SnxDenoise* d) {
    (void)d;
    return 0;
}
void snx_denoise_run(SnxDenoise* d, i16* block) { (void)d, (void)block; }
void snx_denoise_free(SnxDenoise* d) { (void)d; }

static void device_run(PAudio* a) {
    while (a->started && a->next <= g_test.now) {
        u32 n = a->held < 1920 ? a->held : 1920;
        a->held -= n;
        a->silent += 1920 - n;
        a->next += 10010000;
    }
}
PAudio* plat_audio_open(u32 rate, u32 channels) {
    CHECK(rate == 48000 && channels == 2);
    return &g_test.host;
}
void plat_audio_close(PAudio* a) { CHECK(a == &g_test.host); }
int plat_audio_queue(PAudio* a, const void* samples, u32 bytes) {
    (void)samples;
    CHECK(bytes % 4 == 0);
    device_run(a);
    a->held += bytes;
    return 1;
}
void plat_audio_start(PAudio* a, int started) {
    a->started = started;
    a->next = g_test.now + 10010000;
}
void plat_audio_clear(PAudio* a) { a->held = 0; }
u32 plat_audio_queued(PAudio* a) {
    device_run(a);
    return a->held;
}

#define STREAM 0x1000u /* the game's output stream */
#define FORMAT 0x1100u
#define DATA   0x2000u /* the game's samples, 100 ms of stereo s16 */

/* the clock's turns, 5 ms apart, for seconds, each followed by the game's write of what the ring has room for: the
   least and the most ms the host held after one, and the ms of silence its device played */
typedef struct {
    u32 least, most;
    u64 silent;
} Held;
static Held held_until(u64 seconds) {
    Held h = {~0u, 0, g_test.host.silent};
    for (u64 turn = 0; turn < seconds * 200; turn++) {
        g_test.now += 5000000;
        outstream_tick(g_test.now);
        while (audio_write_stream(&g_test.cpu, STREAM, DATA, 4800) > 0) {}
        u32 ms = plat_audio_queued(&g_test.host) / 192;
        if (ms < h.least) h.least = ms;
        if (ms > h.most) h.most = ms;
    }
    h.silent = (g_test.host.silent - h.silent) / 192;
    return h;
}

int main(void) {
    g_mem = calloc(1, 0x10000);
    CHECK(g_mem != NULL);
    g_test.cpu.mem = g_mem;
    snx_st_le32(GP(FORMAT), 2); /* 16-bit, stereo, 48 kHz */
    snx_st_le32(GP(FORMAT + 4), 2);
    snx_st_le32(GP(FORMAT + 8), 48000);
    CHECK(audio_open_stream(&g_test.cpu, STREAM, 0, 0, 0, FORMAT, 4800, 0) == 0);
    CHECK(audio_write_stream(&g_test.cpu, STREAM, DATA, 4800) == 4800);
    CHECK(audio_start_stream(&g_test.cpu, STREAM) == 0);
    unsigned lines = g_test.lines;
    /* a millisecond more each second until the host holds more than the target of 20 ms for 10 s, then held there by
       playing each turn's frames 0.1% shorter, and the 5 ms a turn gives; never silent. Where it would hold 100 ms
       more at 100 s, and 600 at 600 */
    Held h = held_until(100);
    CHECK(h.least == 5 && h.most == 37 && !h.silent);
    for (u32 w = 1; w < 6; w++) {
        h = held_until(100);
        CHECK(h.least == 27 && h.most == 37 && !h.silent);
    }
    /* and the log said it every 10 s: 0.1% of 10 s played away, the 10 ms the device fell behind */
    CHECK(g_test.lines == lines + 60);
    const char* line =
        "audio: output stream 1000: the host held 22 to 32 ms of sound over the last 10 s, 27 ms on average; "
        "0 turns of the clock found it empty, 0 found more than 200 ms and were dropped, and 480 were "
        "played shorter, 10.0 ms of sound in all, to bring it back to 20 ms\n";
    if (strcmp(g_test.last_line, line)) fprintf(stderr, "got:  %s", g_test.last_line);
    CHECK(!strcmp(g_test.last_line, line));
    audio_close_stream(&g_test.cpu, STREAM);
    printf("audio_out_stream: %u checks passed\n", g_test.checks);
    free(g_mem);
    return 0;
}

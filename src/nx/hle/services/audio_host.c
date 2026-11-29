/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* The sound a host output holds, kept near a target: what audren.c's renderers and nn/audio.c's audio outs share.
   Each time sound comes for an output that plays (a renderer's frame, an out's buffer), its caller says how much
   the host still holds past what the console would still be playing then, and gets back whether to give the host the
   sound whole, shorter, or not at all (AudioHostQueue, services_int.h) */
#include "nx/hle/services/services_int.h"
#include "common/utilities/bits.h"
#include <stdio.h>

/* sound is dropped, not given to the host, while it holds more than this many ms: past what playing it shorter takes
   back */
#define SNX_AUDIO_HOST_MAX_MS       200
/* the log says what an output's host queue was once in this many seconds of its sound */
#define SNX_AUDIO_HOST_LINE_S       10
/* the sound the host is left holding when sound comes, once it held more through a whole window with nothing coming
   finding it empty for the calm time: four renderer frames, what a late turn of the clock's thread may take without
   silence */
#define SNX_AUDIO_HOST_TARGET_MS    20
#define SNX_AUDIO_HOST_WINDOW_S     1
#define SNX_AUDIO_HOST_CALM_S       10
/* the sound is brought to the target by playing it shorter, never by dropping any: at most this many millionths of its
   samples left out (0.5%, a pitch change under a tenth of a semitone), the most once the window held
   SNX_AUDIO_HOST_SPAN_MS over the target, and at once while the host holds more than SNX_AUDIO_HOST_FAST_MS */
#define SNX_AUDIO_HOST_RATE_MAX_PPM 5000
#define SNX_AUDIO_HOST_SPAN_MS      20
#define SNX_AUDIO_HOST_FAST_MS      100

/* whether samples at rate are seconds of sound, or more */
static int lasts(u32 samples, u32 rate, u32 seconds) { return (u64)samples >= (u64)seconds * rate; }

/* samples at rate as whole milliseconds of sound, the nearest */
static u32 held_ms(u64 samples, u32 rate) { return (u32)((samples * 1000 + rate / 2) / rate); }

/* The samples the host holds when sound comes are how far the sound trails the clock, which a stall of whatever makes
   the sound leaves higher (the host ran out, then got the stall's sound at once) for good, as does a device that
   plays slower than the clock: so once nothing that came found the host empty for SNX_AUDIO_HOST_CALM_S, the sound over
   SNX_AUDIO_HOST_TARGET_MS that the host held through the whole last SNX_AUDIO_HOST_WINDOW_S is played away by
   shortening what comes, by up to SNX_AUDIO_HOST_RATE_MAX_PPM, so a host that keeps stalling keeps the sound its stalls
   need and one that stopped comes back to the target with no click. Only sums between two lines */
int snx_audio_host_frame(AudioHostQueue* q, u32 rate, u32 n, u32 queued, const AudioHostWords* words, char* line,
                         size_t size) {
    u32 ms = rate / 1000, cut = 0;
    u32 span = ms * SNX_AUDIO_HOST_SPAN_MS, target = ms * SNX_AUDIO_HOST_TARGET_MS;
    int drop = queued > ms * SNX_AUDIO_HOST_MAX_MS;
    line[0] = 0;
    if (!q->window || queued < q->floor) q->floor = queued;
    if (!queued) {
        q->calm = 0;
        q->over = 0; /* found empty: what it held is what the stalls need */
    } else if (!lasts(q->calm, rate, SNX_AUDIO_HOST_CALM_S))
        q->calm += n;
    q->window += n;
    if (lasts(q->window, rate, SNX_AUDIO_HOST_WINDOW_S)) {
        q->over = lasts(q->calm, rate, SNX_AUDIO_HOST_CALM_S) && q->floor > target ? q->floor - target : 0;
        q->window = 0;
    }
    if (!drop) {
        u32 over = queued > ms * SNX_AUDIO_HOST_FAST_MS ? span : q->over;
        u32 ppm = over >= span ? SNX_AUDIO_HOST_RATE_MAX_PPM : (u32)((u64)SNX_AUDIO_HOST_RATE_MAX_PPM * over / span);
        u64 owed = q->owed + (u64)n * ppm * 65536 / 1000000;
        q->owed = (u32)(owed & 0xffff);
        cut = owed >> 16 > n / 2 ? n / 2 : (u32)(owed >> 16); /* what is played shorter keeps half of it */
        if (n < 4) cut = 0;                                   /* and two samples at least */
    }
    if (!q->frames || queued < q->least) q->least = queued;
    if (queued > q->most) q->most = queued;
    q->sum += queued;
    q->empty += !queued;
    q->dropped += (u32)drop;
    q->shortened += cut > 0;
    q->cut += cut;
    q->frames++;
    q->samples += n;
    if (lasts(q->samples, rate, SNX_AUDIO_HOST_LINE_S)) {
        u32 tenths = (u32)(((u64)q->cut * 10000 + rate / 2) / rate);
        snprintf(line, size,
                 "the host held %u to %u ms of sound%s over the last %d s, %u ms on average; %u %s %s, %u found more "
                 "than %d ms and were dropped, and %u were played shorter, %u.%u ms of sound in all, to bring it back "
                 "to %d ms\n",
                 held_ms(q->least, rate), held_ms(q->most, rate), words->past, SNX_AUDIO_HOST_LINE_S,
                 held_ms(q->sum / q->frames, rate), q->empty, words->unit, words->none, q->dropped,
                 SNX_AUDIO_HOST_MAX_MS, q->shortened, tenths / 10, tenths % 10, SNX_AUDIO_HOST_TARGET_MS);
        *q =
            (AudioHostQueue){.window = q->window, .floor = q->floor, .calm = q->calm, .over = q->over, .owed = q->owed};
    }
    return drop ? -1 : (int)cut;
}

/* Of n frames at in, channels of little-endian s16 each, played as m (1 < m < n), the frames from to from + count,
   into out: each at its place on in's time, between the two frames around it, the first and the last kept, so the
   sound still meets the next where it did. Out may be in itself from frame 0: frame j is read from frames j and on,
   and written once they are read */
void snx_audio_host_shorten(const u8* in, u32 n, u32 channels, u32 m, u32 from, u32 count, u8* out) {
    for (u32 j = 0; j < count; j++) {
        u64 at = (u64)(from + j) * (n - 1);
        u32 k = (u32)(at / (m - 1)), f = (u32)((at % (m - 1) << 16) / (m - 1));
        for (u32 c = 0; c < channels; c++) {
            const u8* p = in + ((size_t)k * channels + c) * 2;
            i64 a = snx_sext32(snx_ld_le16(p), 16),
                b = k + 1 < n ? snx_sext32(snx_ld_le16(p + (size_t)channels * 2), 16) : a;
            snx_st_le16(out + ((size_t)j * channels + c) * 2, (u16)(i16)(a + (b - a) * (i64)f / 65536));
        }
    }
}

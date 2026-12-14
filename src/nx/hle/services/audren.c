/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors
   Ported from Eden (src/audio_core/renderer/system_manager.cpp, renderer/system.cpp, errors in
   src/core/hle/service/audio/errors.h):
   SPDX-FileCopyrightText: Copyright 2025-2026 Eden Emulator Project
   SPDX-FileCopyrightText: Copyright 2019-2022 yuzu Emulator Project (GPL-2.0-or-later) */
/* the audio renderers' side that audren_dsp.c doesn't do: each open renderer's state and host output, an update
   handed to the state under its lock, and the clock's frame of every started renderer (audio.c's audio_clock) queued
   to the host. The update's parsing, the output buffer's layout and the frame itself are audren_dsp.c's */
#include "nx/hle/services/services_int.h"
#include "nx/runtime/platform/plat.h"
#include "nx/runtime/platform/tracy.h"
#include "nx/hle/services/audren_dsp.h"
#include "nx/hle/services/services.h"
#include "nx/hle/hle.h"
#include <stdatomic.h>

/* The context SNX_LOCK_MARK needs is the one g_pm_tracy_snx makes through pm_tracy_make (tracy.c). thread.c keeps it
   in the PMutex, behind its PmNamed wrapper whose first word is that profiler context; read it as pm_named does. Null
   until the lock is announced (or a client starts), so a mark is a no-op then. */
[[maybe_unused]] static SnxTracyLock* audren_lock_context(void) {
    void* named = atomic_load_explicit(&g_host.audren.lk.tracy, memory_order_acquire);
    return named ? *(SnxTracyLock**)named : NULL;
}

/* the open renderers (ARRen, services_int.h), each named by its slot in g_hle.audren.rens plus 1, with its play state
   and the parameters it reads back (nn/audio_renderer.c sets them). g_host.audren.lk guards the renderers and every
   renderer's state (an update and a frame never run at once) */

/* a renderer's frame is the console's sound at once: all its host holds is past it */
static const AudioHostWords audren_words = {"frames", "", "found it empty"};

ARRen* audren_at(u32 id) {
    ARRen* r = id && id <= SNX_AUDREN_MAX ? &g_hle.audren.rens[id - 1] : NULL;
    return r && r->used ? r : NULL;
}

void audren_close(u32 id) {
    ARRen* r = audren_at(id);
    PAudio* out;
    if (!r) return;
    pm_lock(&g_host.audren.lk);
    out = r->out;
    audren_state_free(r->s); /* under the lock: its compressors go back to their pool */
    POOL_PUT(r);
    pm_unlock(&g_host.audren.lk);
    plat_audio_close(out);
}

u32 audren_open(const u8* params, int manual) {
    static _Atomic int announced;
    ARState* s = audren_state_new(params);
    ARRen* r;
    u32 id;
    if (!atomic_load_explicit(&announced, memory_order_relaxed) &&
        atomic_exchange_explicit(&announced, 1, memory_order_acq_rel) == 0)
        pm_lock_announce(&g_host.audren.lk, "audren"); /* the renderers' table, the game's threads and the audio's */
    if (!s) return 0;
    pm_lock(&g_host.audren.lk);
    r = POOL_TRY(g_hle.audren.rens, g_hle.audren.ren_next);
    if (r) {
        r->used = 1;
        atomic_store_explicit(&r->state, SNX_AUDREN_STOPPED, memory_order_relaxed);
        r->sample_rate = snx_ld_le32(params);
        r->sample_count = snx_ld_le32(params + 4);
        r->mix_buffer_count = snx_ld_le32(params + 8);
        atomic_store_explicit(&r->limit, 100, memory_order_relaxed);
        atomic_store_explicit(&r->voice_drop, 1.0f, memory_order_relaxed);
        r->manual = (u32)manual;
        r->rendering_device = params[0x22];
        r->s = s;
        g_host.audren.queued[POOL_INDEX(g_hle.audren.rens, r)] = (AudioHostQueue){0};
    } else
        audren_state_free(s);
    id = r ? POOL_INDEX(g_hle.audren.rens, r) + 1 : 0;
    pm_unlock(&g_host.audren.lk);
    return id;
}

void audren_volume(float gain) {
    u32 i;
    pm_lock(&g_host.audren.lk);
    g_hle.audren.gain = gain;
    for (i = 0; i < SNX_AUDREN_MAX; i++)
        if (g_hle.audren.rens[i].out) plat_audio_volume(g_hle.audren.rens[i].out, gain);
    pm_unlock(&g_host.audren.lk);
}

/* RequestUpdate: the input read into the state and the output written by audren_state_update, whose failures are
   the renderer's results (InvalidUpdateInfo 41, InsufficientBuffer 4) */
int audren_update(u32 id, u64 in, u64 in_size, u64 out, u64 out_size) {
    ARRen* r = audren_at(id);
    int rc;
    u32 rev;
    R_UNLESS(r, SNX_RC_AUDIO_INVALID_HANDLE);
    R_UNLESS(in && out && in_size >= 0x40, SNX_RC_AUDIO_INVALID_UPDATE_INFO); /* not even an update's header */
    pm_lock(&g_host.audren.lk);
    SNX_LOCK_MARK(audren_lock_context()); /* held here, the audio thread's tick waits */
    rc = audren_state_update(r->s, GP(in), in_size, GP(out), out_size);
    pm_unlock(&g_host.audren.lk);
    if (rc == -41) R_THROW(SNX_RC_AUDIO_INVALID_UPDATE_INFO);
    if (rc == -4) R_THROW(SNX_RC_AUDIO_INSUFFICIENT_BUFFER);
    R_UNLESS(rc >= 0, SNX_RC_AUDIO_OPERATION_FAILED);
    rev = snx_ld_le32(GP(in));
    LOG_LIMIT(1, "audren: the first update, revision REV%d\n", audren_revision(rev));
    R_SUCCEED();
}

void audren_tick(void) {
    i16* stereo = g_hle.audren.stereo;
    u32 i;
    pm_lock(&g_host.audren.lk);
    SNX_LOCK_MARK(audren_lock_context()); /* held here, the game's update and volume calls wait */
    for (i = 0; i < SNX_AUDREN_MAX; i++) {
        ARRen* r = &g_hle.audren.rens[i];
        u32 bytes;
        if (!r->used) continue; /* a free slot */
        if (atomic_load_explicit(&r->state, memory_order_acquire) != SNX_AUDREN_STARTED) continue;
        if (!audren_frame(r->s, stereo)) continue;
        if (!r->out && !r->out_failed) { /* the device sink's first frame: stereo at the renderer's rate */
#if defined(SNX_TRACY)
            u64 t_open = plat_ns(); /* only read for the plot, so unused without a client */
#endif
            r->out = plat_audio_open(r->s->rate, 2);
            r->out_failed = !r->out;
#if defined(SNX_TRACY)
            SNX_PLOT("audio sink open us", (double)((plat_ns() - t_open) / 1000));
#endif
            /* a rare decision: the first frame opens the sink, with the result as the reason */
            SNX_ZONE_T(z_sink_open, "audio sink open", "%s", r->out ? "ok" : "host device failed");
            if (r->out) plat_audio_volume(r->out, g_hle.audren.gain); /* the device's volume, set before it opened */
        }
        if (!r->out) {
            SNX_ZONE_T(z_no_sink, "audio no sink", "renderer %u: sink cannot open", i + 1);
            continue;
        }
        bytes = r->s->frame * 4;
        u32 queued = plat_audio_queued(r->out);
        /* stereo s16: the bytes the device still holds, in milliseconds of audio */
        [[maybe_unused]] double ms = (double)queued / ((double)r->s->rate * 4.0) * 1000.0;
        SNX_PLOT("audio queued ms", ms);
        /* nothing left on the device while the renderer is playing: the sound stopped for as long as the host took
           to give it the next frame, which a stalled run's audio shows as a click */
        int underrun = r->out_started && !queued;
        SNX_PLOT("audio underruns", underrun ? 1.0 : 0.0);
        if (underrun) { /* a rare decision: the device had nothing to play at this tick, so queued is always 0 */
            SNX_ZONE_T(z_underrun, "audio sink underrun", "renderer %u: the device was empty", i + 1);
        }
        char line[SNX_AUDIO_HOST_LINE] = "";
        int cut = r->out_started ? snx_audio_host_frame(&g_host.audren.queued[i], r->s->rate, r->s->frame, queued / 4,
                                                        &audren_words, line, sizeof line)
                                 : 0;
        if (line[0]) LOG("audren %u: %s", i + 1, line);
        if (cut < 0) {
            /* too much held: the frame is dropped to keep latency bounded, so the sink would need a bigger queue */
            SNX_ZONE_T(z_sink_full, "audio sink full", "renderer %u: %.1f ms queued", i + 1, ms);
            continue;
        }
        if (cut) {
            SNX_ZONE_T(z_sink_shorten, "audio sink shorten", "renderer %u: %d frames cut", i + 1, cut);
        }
        i16* play = stereo;
        u32 n = r->s->frame;
        snx_le16_array(stereo, (size_t)n * 2); /* the host plays little-endian samples, as audout's are */
        if (cut) {
            play = g_host.audren.shorter;
            snx_audio_host_shorten((const u8*)stereo, n, 2, n - (u32)cut, 0, n - (u32)cut, (u8*)play);
            n -= (u32)cut;
            bytes = n * 4;
        }
        plat_audio_queue(r->out, play, bytes);
        if (!r->out_started) {
            r->out_started = 1;
            plat_audio_start(r->out, 1);
        }
    }
    pm_unlock(&g_host.audren.lk);
}

/* ============================================================ save states */
void audren_state_drop(void) {
    u32 i;
    pm_lock(&g_host.audren.lk);
    for (i = 0; i < SNX_AUDREN_MAX; i++) {
        ARRen* r = &g_hle.audren.rens[i];
        if (!r->used) continue;
        audren_state_free(r->s);
        plat_audio_close(r->out);
        r->s = NULL;
        r->out = NULL;
    }
    pm_unlock(&g_host.audren.lk);
}

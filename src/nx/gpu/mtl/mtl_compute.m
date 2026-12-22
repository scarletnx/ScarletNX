/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* Native Metal compute renderer (Phase 2): caches MTLComputePipelineState, binds constant buffers via the shared
   staging ring, and dispatches threadgroups through MTLComputeCommandEncoder. */
#import "nx/gpu/mtl/mtl_internal.h"
#include "nx/memory/mem.h"
#include <stdlib.h>
#include <string.h>
#include "nx/runtime/platform/log.h"
#include "nx/runtime/platform/plat.h"

#define MTL_CSO_BUCKETS 128u

typedef struct MtlCsoEntry {
    u64 key;
    id<MTLComputePipelineState> pso;
    int failed;
    struct MtlCsoEntry* next;
} MtlCsoEntry;

static MtlCsoEntry* g_cso_buckets[MTL_CSO_BUCKETS];
static pthread_mutex_t g_cso_lock = PTHREAD_MUTEX_INITIALIZER;

int mtl_compute_init(void) {
    pthread_mutex_lock(&g_cso_lock);
    memset(g_cso_buckets, 0, sizeof g_cso_buckets);
    pthread_mutex_unlock(&g_cso_lock);
    return 1;
}

void mtl_compute_shutdown(void) {
    pthread_mutex_lock(&g_cso_lock);
    for (u32 i = 0; i < MTL_CSO_BUCKETS; i++) {
        MtlCsoEntry* e = g_cso_buckets[i];
        while (e) {
            MtlCsoEntry* n = e->next;
            e->pso = nil;
            free(e);
            e = n;
        }
        g_cso_buckets[i] = NULL;
    }
    pthread_mutex_unlock(&g_cso_lock);
}

static id<MTLComputePipelineState> get_cso(MtlShader* cs) {
    u64 key = cs->key;
    u32 bucket = (u32)(key & (MTL_CSO_BUCKETS - 1));
    pthread_mutex_lock(&g_cso_lock);
    for (MtlCsoEntry* e = g_cso_buckets[bucket]; e; e = e->next) {
        if (e->key == key) {
            id<MTLComputePipelineState> p = e->failed ? nil : e->pso;
            pthread_mutex_unlock(&g_cso_lock);
            return p;
        }
    }
    pthread_mutex_unlock(&g_cso_lock);

    @autoreleasepool {
        NSError* err = nil;
        const u64 t0 = plat_ns();
        id<MTLComputePipelineState> pso = [g_mtl.device newComputePipelineStateWithFunction:cs->fn error:&err];
        mtl_slow(MTL_SLOW_PIPELINE, t0);
        if (!pso) {
            WARN_LIMIT(16, "mtl: compute PSO create failed: %s\n",
                       err ? err.localizedDescription.UTF8String : "unknown");
        } else {
            LOG("mtl: compute PSO OK key=%llx ntex=%d nimg=%d\n",
                (unsigned long long)key, cs->si.ntex, cs->si.nimg);
        }
        MtlCsoEntry* entry = (MtlCsoEntry*)calloc(1, sizeof *entry);
        if (entry) {
            entry->key = key;
            entry->pso = pso;
            entry->failed = (pso == nil);
            pthread_mutex_lock(&g_cso_lock);
            entry->next = g_cso_buckets[bucket];
            g_cso_buckets[bucket] = entry;
            pthread_mutex_unlock(&g_cso_lock);
        }
        return pso;
    }
}

static u32 cs_read_cbuf_word(const DispatchState* d, u32 bank, u32 byte_off) {
    if (!d || bank >= DX_CBUFS) return 0;
    if (d->cb_inline[bank] != DS_CB_MEMORY) {
        DsCbBlock ib = dx_cb_inline(d, bank);
        if (ib.bytes && byte_off + 4u <= ib.size) return ds_inline_word(ib, byte_off);
        return 0;
    }
    if (d->cb_addr[bank]) {
        u32 w = 0;
        if (gmem_read(d->cb_addr[bank] + byte_off, &w, 4) == 0) return w;
    }
    return 0;
}

void mtl_compute_dispatch(const DispatchState* d) {
    if (!d || !d->code) return;
    if (!d->indirect && (!d->grid[0] || !d->grid[1] || !d->grid[2])) return;
    if (!d->block[0] || !d->block[1] || !d->block[2]) return;

    MtlShader* cs = mtl_shader_get_compute_ds(d->code, d->code_bytes, d);
    if (!cs) return;
    id<MTLComputePipelineState> pso = get_cso(cs);
    if (!pso) return;

    /* End any open render pass before switching to compute encoder */
    pthread_mutex_lock(&g_mtl.lock);
    mtl_render_end();
    if (cs && d->tex_pool)
        for (u32 ti = 0; ti < cs->binds.ntex_active; ti++) {
            const ShTex* st = &cs->si.tex[cs->binds.tex_slots[ti]];
            mtl_tex_crop(d->tex_pool, d->tex_max, cs_read_cbuf_word(d, st->bindless ? st->bl_cbuf : d->tex_bank, st->cbuf_off * 4u));
        }
    for (int i = 0; i < cs->si.nimg && i < 8 && d->tex_pool; i++)
        (void)mtl_tex_image(d->tex_pool, d->tex_max, cs_read_cbuf_word(d, cs->si.img[i].bindless ? cs->si.img[i].bl_cbuf : d->tex_bank, cs->si.img[i].cbuf_off * 4u));
    atomic_fetch_add_explicit(&g_mtl.stat_dispatches, 1, memory_order_relaxed);

    @autoreleasepool {
        id<MTLCommandBuffer> cb = mtl_cmd_get();
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        if (!enc) {
            pthread_mutex_unlock(&g_mtl.lock);
            return;
        }
        enc.label = @"snx_mtl_cs";
        [enc setComputePipelineState:pso];

        const u32 slot = g_mtl.frame_idx % MTL_FRAMES_IN_FLIGHT;
        for (u32 i = 0; i < DX_CBUFS; i++) {
            u32 mb = cs->binds.cb_bind[i];
            if (mb == UINT32_MAX || !(d->cb_on & (1u << i))) continue;
            u32 size = d->cb_size[i] ? d->cb_size[i] : 65536u;
            if (size > 65536u) size = 65536u;
            size_t off = 0;
            id<MTLBuffer> buf = nil;
            if (d->cb_inline[i] != DS_CB_MEMORY) {
                DsCbBlock ib = dx_cb_inline(d, i);
                if (ib.bytes && ib.size) {
                    u32 copy_sz = ib.size < size ? ib.size : size;
                    buf = mtl_mem_stage(slot, ib.bytes, copy_sz, 256, &off);
                }
            } else if (d->cb_addr[i]) {
                buf = mtl_mem_stage_guest(slot, d->cb_addr[i], size, 256, &off);
            }
            if (buf) [enc setBuffer:buf offset:off atIndex:mb];
        }

        /* Bind compute textures and samplers */
        if (cs->binds.ntex_active > 0) {
            id<MTLTexture> fallback = mtl_tex_fallback();
            for (u32 ti = 0; ti < cs->binds.ntex_active; ti++) {
                id<MTLSamplerState> smp = mtl_tex_default_sampler();
                u32 i = cs->binds.tex_slots[ti];
                u32 mt = cs->binds.tex_bind[i];
                u32 ms = cs->binds.smp_bind[i];
                id<MTLTexture> tex = fallback;
                if (mt != UINT32_MAX && d->tex_pool && i < SH_MAXTEX) {
                    const ShTex* st = &cs->si.tex[i];
                    u32 bank = st->bindless ? st->bl_cbuf : d->tex_bank;
                    u32 h = cs_read_cbuf_word(d, bank, st->cbuf_off * 4u);
                    if (h) {
                        tex = mtl_tex_texels(d->tex_pool, d->tex_max, h, (int)(cs->si.tex_int_mask >> i & 1));
                        if (!tex) tex = mtl_tex_for_handle(d->tex_pool, d->tex_max, h);
                        smp = mtl_sampler_for_tsc(d->smp_pool, d->smp_max, (h >> 20) & 0xFFFu, st->shadow != 0);
                    }
                    if (tex == fallback) {
                        if (st->type == 2) tex = mtl_tex_fallback_3d();
                        else if (st->type == 3) tex = mtl_tex_fallback_cube();
                    }
                }
                if (mt < 64) [enc setTexture:tex atIndex:mt];
                if (ms < 16 && smp) [enc setSamplerState:smp atIndex:ms];
            }
        }

        for (int i = 0; i < cs->si.nimg && i < 8; i++) {
            const u32 mi = cs->binds.img_bind[i];
            if (mi == UINT32_MAX || !d->tex_pool) continue;
            const u32 bank = cs->si.img[i].bindless ? cs->si.img[i].bl_cbuf : d->tex_bank;
            id<MTLTexture> tex = mtl_tex_image(d->tex_pool, d->tex_max, cs_read_cbuf_word(d, bank, cs->si.img[i].cbuf_off * 4u));
            if (tex) [enc setTexture:tex atIndex:mi];
        }

        /* Bind compute storage buffers (SSBOs) from constant buffer descriptors using persistent GPU buffers */
        for (int i = 0; i < cs->si.ngbuf && i < 16; i++) {
            u32 mb = cs->binds.ssbo_bind[i];
            if (mb == UINT32_MAX) continue;
            u32 raw = cs->si.gbuf_cbuf_off[i];
            if (raw & 0xC0000000u) {
                LOG_LIMIT(8, "mtl: cs ssbo-table-skip raw=%08x\n", raw);
                continue;
            }
            u32 bank = (raw >> 16) & 0x1Fu;
            u32 coff = raw & 0xFFFFu;
            u32 lo = cs_read_cbuf_word(d, bank, coff);
            u32 hi = cs_read_cbuf_word(d, bank, coff + 4u);
            u64 addr = ((u64)hi << 32) | lo;
            if (!addr) continue;
            u32 sz = cs_read_cbuf_word(d, bank, coff + 8u);
            if (!sz) sz = 65536u;
            else if (sz > 16777216u) sz = 16777216u;
            size_t boff = 0;
            id<MTLBuffer> sbuf = nil;
            if ((cs->si.gbuf_wmask >> i) & 1u) {
                sbuf = mtl_mem_gpu_buf(addr, sz, 1, &boff);
            } else {
                sbuf = mtl_mem_snapshot(slot, addr, sz, 16, &boff);
                if (!sbuf) sbuf = mtl_mem_gpu_buf(addr, sz, 0, &boff);
                if (!sbuf) sbuf = mtl_mem_stage_guest(slot, addr, sz, 16, &boff);
            }
            if (sbuf) [enc setBuffer:sbuf offset:boff atIndex:mb];
        }
        if (cs->binds.smap_bind != UINT32_MAX && cs->binds.smap_bind < 31) {
            static id<MTLBuffer> g_cs_smap_dummy = nil;
            if (!g_cs_smap_dummy && g_mtl.device) {
                g_cs_smap_dummy = [g_mtl.device newBufferWithLength:16u * 1024u * 1024u
                                                            options:MTLResourceStorageModePrivate];
            }
            if (g_cs_smap_dummy) [enc setBuffer:g_cs_smap_dummy offset:0 atIndex:cs->binds.smap_bind];
        }

        if (d->shared) {
            size_t sm = (d->shared + 15u) & ~15u;
            if (sm <= 32768u) [enc setThreadgroupMemoryLength:sm atIndex:0];
        }

        const MTLSize block = MTLSizeMake(d->block[0], d->block[1], d->block[2]);
        if (d->indirect) {
            size_t at = 0;
            id<MTLBuffer> grid = mtl_mem_snapshot(slot, d->indirect, 12, 16, &at);
            if (!grid) grid = mtl_mem_guest_buf(d->indirect, 12, 0, &at);
            if (!grid) grid = mtl_mem_stage_guest(slot, d->indirect, 12, 16, &at);
            if (grid) [enc dispatchThreadgroupsWithIndirectBuffer:grid indirectBufferOffset:at threadsPerThreadgroup:block];
        } else
            [enc dispatchThreadgroups:MTLSizeMake(d->grid[0], d->grid[1], d->grid[2]) threadsPerThreadgroup:block];
        [enc endEncoding];
    }
    pthread_mutex_unlock(&g_mtl.lock);
}

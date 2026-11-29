/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* The pool map that SM86 programs read (the setting pool_map, ShCaps.pool_map, shader.h's SH_MAP_* layout). A record
   for each TIC index of the draws' texture pool holds, for each view class, the view a draw bound for it and that
   view's slot in the texture table; a record for each TSC index holds the plain and the depth compare sampler and
   their slots. A draw binds a slot's view and sampler as before (render.c stage_set_), and where the record holds the
   same view and sampler, the slot takes them from the map and needs no texture word (vk_pool_gpu_take). Else the draw
   takes its texture word and the record learns the new ones (vk_pool_gpu_learn), for the draws after it: the record
   is never trusted over what the draw binds, so it needs no event but the handles of views that go (a new view can
   take a destroyed one's handle, and its slot another view): vk_pool_gpu_view_gone, from vk_image_view_destroy and
   from the table's own reclaim.

   The GPU reads the map from an arena of each frame slot, host memory with a device address, which a new frame takes
   from its first word again: the GPU work of the frame that last used the slot is done by then (cmd.c). A draw
   (vk_pool_gpu_draw) writes the pages that changed since the last draw, a new directory of each pool and a new
   header, and names that header: pages, directories and headers are never written again while a frame may read
   them. A draw that gets no room takes its texture words, and every program still reads a map: the permanent empty
   map then, which names the empty pages for every index. All under vk_lock, on the GPU thread */
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include "common/platform/thread.h"
#include "common/utilities/bits.h"
#include "common/utilities/endian.h"
#include "nx/gpu/shader/shader.h"
#include "nx/gpu/vk/devmem.h"
#include "nx/gpu/vk/ledger.h"
#include "nx/gpu/vk/pending_pages.h"
#include "nx/gpu/vk/pool_map.h"
#include "nx/hle/services/nvdrv.h"
#include "nx/memory/mem.h"
#include "nx/runtime/platform/log.h"

#define TIC_PAGES   (1u << (20 - SH_MAP_PAGE_SHIFT))
#define TSC_PAGES   (1u << (12 - SH_MAP_PAGE_SHIFT))
#define PAGE        (1u << SH_MAP_PAGE_SHIFT)
#define ARENA_BYTES (8u << 20)
#define VIEWS_GONE  1024

typedef struct {
    VkImageView view[SH_MAP_CLASSES];
    u16 slot[SH_MAP_CLASSES];
    u8 any;
    /* pool_map_skip: the classes the record vouches for until an event clears them, what cleared them last
       (POOL_SKIP_EV_*, 0 never set), whether it is in the list of valid records and whether its header is in the
       index */
    u8 valid, cleared, listed, header_indexed;
    u8 num[SH_MAP_CLASSES]; /* the number kind (render.c: 0 float, 1 unsigned, 2 signed) each valid class was read as */
    u16 tsc
        [SH_MAP_CLASSES]; /* and the TSC index it was read with: a view is made from both headers (vk_tex_bind_view) */
    /* the texture of the slots that set the bits, and its state then */
    const Surf* t;
    VkImage img;
    u32 wgen, takes, lod_floor, clock;
    u64 gva, size, indexed_gva, indexed_size;
    /* guest memory behind the texels and the header, each one run of it, or NULL (the texels are asked by GPU address then, and the header claims nothing).
       They hold while the record is valid: a change of the GPU's page tables clears every record */
    const u8* host;
    const u8* hhost;
    u32 asked;   /* the g_sk.seq its CPU writes were last asked in, 0 none since it was made valid */
    u8 head[32]; /* its header's bytes when it was made valid */
} GpuTic;
typedef struct {
    VkSampler smp[2];
    u16 slot[2];
    u8 valid, cleared, listed, header_indexed; /* as GpuTic's, a bit for the plain and the compare sampler */
    u32 clock;
    const u8* hhost; /* as GpuTic's */
    u32 asked;
    u8 head[32];
} GpuTsc;
static struct {
    /* the records of the pools of the draws */
    u64 tex_pool, smp_pool;
    GpuTic* tic[TIC_PAGES];
    GpuTsc* tsc[TSC_PAGES];
    /* the arenas, and the frame's use of its slot's */
    VkBuffer buf[VK_FRAMES];
    DevMem mem[VK_FRAMES];
    u8* mapped[VK_FRAMES];
    u64 address[VK_FRAMES];
    int made; /* 1 made, -1 could not be */
    u64 frame;
    u32 slot, used, words; /* the arena's words */
    u64 full_frame;        /* the frame whose arena ran out, +1 */
    u32 tic_at[TIC_PAGES], tsc_at[TSC_PAGES]; /* where each page is in this frame's arena, 0 for not written */
    u8 tic_dirty[TIC_PAGES], tsc_dirty[TSC_PAGES];
    u32 zero_tic, zero_tsc; /* the empty pages in this frame's arena, 0 for not written */
    u32 tic_pages, tsc_pages, header;
    int stale;
    u64 gen; /* moves with each change of a record, a page's dirty mark or the frame's map (vk_pool_gpu_gen) */
    /* the permanent empty map */
    VkBuffer empty_buf;
    DevMem empty_mem;
    u64 empty_address;
    int null_written;
    /* views that went, for the next lookup to forget (vk_pool_gpu_view_gone) */
    PMutex lk;
    VkImageView gone[VIEWS_GONE];
    u32 ngone;
    int gone_over;
    _Atomic u32 gone_any;
    VkPoolGpuCounts n;
} g_pg = {.lk = PMUTEX_INIT};

static int arena_make(u32 k, u64 bytes, VkBuffer* buf, DevMem* mem, u8** mapped, u64* address) {
    const VkBufferCreateInfo info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                     .size = bytes,
                                     .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                              VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                                     .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    const DevMemWant want = {.at = DM_HOST,
                             .mapped = 1,
                             .need = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT};
    DevMemInfo details;
    (void)k;
    if (!VK_OK(vk_devmem_buffer(&info, &want, buf, mem, &details)) || !details.ptr) return 0;
    vk_mem_track(*mem, VK_OWN_DESCRIPTORS);
    *mapped = details.ptr;
    *address = vk_buffer_address(*buf);
    return *address != 0;
}
/* The empty map: a header at word 0, a TIC directory of every page and a TSC directory of every page, each entry the
   empty page of its pool */
static int empty_make(void) {
    const u32 tic_dir = 4, tsc_dir = tic_dir + TIC_PAGES, zero_tic = tsc_dir + TSC_PAGES,
              zero_tsc = zero_tic + PAGE * SH_MAP_TIC_WORDS, words = zero_tsc + PAGE * SH_MAP_TSC_WORDS;
    u8* p;
    if (!arena_make(0, (u64)words * 4, &g_pg.empty_buf, &g_pg.empty_mem, &p, &g_pg.empty_address)) return 0;
    memset(p, 0, (size_t)words * 4);
    snx_st_le32(p + 4 * SH_MAP_TIC_DIR, tic_dir);
    snx_st_le32(p + 4 * SH_MAP_TSC_DIR, tsc_dir);
    for (u32 i = 0; i < TIC_PAGES; i++) snx_st_le32(p + 4 * (tic_dir + i), zero_tic);
    for (u32 i = 0; i < TSC_PAGES; i++) snx_st_le32(p + 4 * (tsc_dir + i), zero_tsc);
    return 1;
}
static int made(void) {
    if (g_pg.made) return g_pg.made > 0;
    g_pg.made = -1;
    g_pg.words = ARENA_BYTES / 4;
    for (u32 k = 0; k < VK_FRAMES; k++)
        if (!arena_make(k, ARENA_BYTES, &g_pg.buf[k], &g_pg.mem[k], &g_pg.mapped[k], &g_pg.address[k])) {
            LOG("vulkan: no host memory with a device address for the pool map: textures take their words\n");
            return 0;
        }
    if (!empty_make()) return 0;
    g_pg.n.gpu_bytes = (u64)VK_FRAMES * ARENA_BYTES;
    g_pg.made = 1;
    return 1;
}
u64 vk_pool_gpu_empty(u32* header) {
    *header = 0;
    return made() ? g_pg.empty_address : 0;
}
/* n words into this frame's arena: their word index, 0 when there is no room */
static u32 put(const u32* words, u32 n) {
    if (g_pg.used + n > g_pg.words) return 0;
    u8* p = g_pg.mapped[g_pg.slot] + (size_t)g_pg.used * 4;
    for (u32 i = 0; i < n; i++) snx_st_le32(p + 4 * i, words[i]);
    const u32 at = g_pg.used;
    g_pg.used += n;
    g_pg.n.words_written += n;
    return at;
}
static void skip_reset(void);
static void records_free(void) {
    for (u32 p = 0; p < TIC_PAGES; p++) free(g_pg.tic[p]), g_pg.tic[p] = NULL;
    for (u32 p = 0; p < TSC_PAGES; p++) free(g_pg.tsc[p]), g_pg.tsc[p] = NULL;
    skip_reset();
    memset(g_pg.tic_dirty, 1, sizeof g_pg.tic_dirty);
    memset(g_pg.tsc_dirty, 1, sizeof g_pg.tsc_dirty);
    g_pg.stale = 1, g_pg.gen++;
}
/* the views that went: each record that holds one forgets it */
static void take_gone(void) {
    if (!atomic_load_explicit(&g_pg.gone_any, memory_order_acquire)) return;
    static VkImageView gone[VIEWS_GONE];
    pm_lock(&g_pg.lk);
    const u32 n = g_pg.ngone;
    const int over = g_pg.gone_over;
    memcpy(gone, g_pg.gone, n * sizeof *gone);
    g_pg.ngone = 0;
    g_pg.gone_over = 0;
    atomic_store_explicit(&g_pg.gone_any, 0, memory_order_release);
    pm_unlock(&g_pg.lk);
    for (u32 p = 0; p < TIC_PAGES; p++) {
        GpuTic* page = g_pg.tic[p];
        if (!page) continue;
        for (u32 i = 0; i < PAGE; i++) {
            if (!page[i].any) continue;
            for (u32 c = 0; c < SH_MAP_CLASSES; c++) {
                if (!page[i].view[c]) continue;
                int hit = over;
                for (u32 k = 0; k < n && !hit; k++) hit = gone[k] == page[i].view[c];
                if (!hit) continue;
                page[i].view[c] = VK_NULL_HANDLE;
                page[i].slot[c] = 0;
                if (page[i].valid >> c & 1) page[i].cleared = POOL_SKIP_EV_VIEW;
                page[i].valid &= (u8) ~(1u << c);
                g_pg.tic_dirty[p] = 1;
                g_pg.stale = 1, g_pg.gen++;
                g_pg.n.forgotten++;
            }
        }
    }
}
void vk_pool_gpu_view_gone(VkImageView v) {
    if (!g_spirv_translate.pool_map || !v) return;
    pm_lock(&g_pg.lk);
    if (g_pg.ngone < VIEWS_GONE)
        g_pg.gone[g_pg.ngone++] = v;
    else
        g_pg.gone_over = 1;
    atomic_store_explicit(&g_pg.gone_any, 1, memory_order_release);
    pm_unlock(&g_pg.lk);
}
/* the null texture and the default sampler at slot 0 of the table, once */
static int null_slots(void) {
    if (g_pg.null_written) return 1;
    const u32 tsc[8] = {0};
    g_pg.null_written = vk_table_null(vk_null_view(VK_IMAGE_VIEW_TYPE_2D, 0, 0), vk_sampler(tsc, 0, 0));
    return g_pg.null_written;
}
/* ---- pool_map_skip: the shadow of a valid record's skip (docs/dev/draw-cost.md, 7b on the pool map) ----
   A record that a slot took through the map, or learned, is valid for that class, with its texture's state then. Events
   clear it: a GPU-side write, a surface made or freed, or a result pending over its texture's memory or its header (by
   GPU address, from any thread, queued for the next draw to take in), a CPU write to them (each valid record's ranges
   asked of the write tracking at each new write epoch, as the texture's own quiet check asks), a change of the GPU's
   page tables (all of them), and its view destroyed. Each mapped slot still runs as before: a valid record only claims
   that the slot would come out the same, and the slot's own outcome judges the claim. An index of 64 KiB buckets of
   GPU addresses finds the records over an event's range. Its nodes are never taken out one by one: a node of a record
   that moved elsewhere finds no overlap and clears nothing. All but the queue under vk_lock, on the renderer thread */
#define SKIP_EVENTS  4096
#define SKIP_WIDE    (64ull << 20) /* an event, or a texture, wider than this: every record, or no record */
#define SKIP_BUCKET  16
#define SKIP_TSC     (1u << 31)
#define SKIP_NODES   (1u << 21) /* the index made again from the valid records past this many nodes */
#define SKIP_VA_BITS 40         /* the buckets of a GPU address below 1 << 40 have a bit each in the bitmap */
#define SKIP_RECENT  64         /* the ranges queued since the last take, to queue each once */
typedef struct {
    u64 gva, n;
    u32 why;
    u32 valids; /* recent's: g_sk.valids when it was queued */
} SkipEvent;
typedef struct {
    u32 entry, next; /* a TIC index, or a TSC index | SKIP_TSC; the next node + 1, 0 for none */
} SkipNode;
static struct {
    PMutex lk;
    SkipEvent ev[SKIP_EVENTS];
    u32 nev;
    int over;
    _Atomic u32 any;
    int watching;
    /* the index: buckets by open addressing (key: bucket + 1, 0 empty), each with the first of its nodes + 1 */
    u64* key;
    u32* head;
    u32 cap, used;
    SkipNode* node;
    u32 nnode, node_cap;
    /* the valid records, and a few that were (taken out at the next write epoch) */
    u32* list;
    u32 nlist, list_cap;
    u32 epoch;
    int epoch_known;
    u32 seq; /* the write epochs seen, from 1 */
    u64 gmmu;
    /* a bit for each bucket below 1 << SKIP_VA_BITS that has nodes: an event over buckets with none returns at a test
       of a word for each 64 of them, where a target drawn again sends its whole range at each draw */
    u64* bits;
    /* the ranges queued since the last take, by a hash of the range (any thread, under lk) */
    SkipEvent recent[SKIP_RECENT];
    /* records that went from no bit valid to some: an event taken in clears every record over its range, so the same
       event again clears nothing until one of these. The index is made again past twice the nodes it had then */
    _Atomic u32 valids;
    u32 live_nodes;
    PoolSkipCounts n;
} g_sk = {.lk = PMUTEX_INIT};
static int skip_on(void) { return g_settings.pool_map_skip && g_spirv_translate.pool_map; }
static GpuTic* tic_rec(u32 tic) {
    GpuTic* p = g_pg.tic[(tic & 0xFFFFFu) >> SH_MAP_PAGE_SHIFT];
    return p ? &p[tic & (PAGE - 1)] : NULL;
}
static GpuTsc* tsc_rec(u32 tsc) {
    GpuTsc* p = g_pg.tsc[(tsc & 0xFFFu) >> SH_MAP_PAGE_SHIFT];
    return p ? &p[tsc & (PAGE - 1)] : NULL;
}
static void skip_reset(void) {
    free(g_sk.key), free(g_sk.head), free(g_sk.node);
    g_sk.key = NULL, g_sk.head = NULL, g_sk.node = NULL;
    g_sk.cap = g_sk.used = g_sk.nnode = g_sk.node_cap = 0;
    g_sk.nlist = 0; /* the records went with their pages */
    if (g_sk.bits) memset(g_sk.bits, 0, ((size_t)1 << (SKIP_VA_BITS - SKIP_BUCKET)) / 8);
}
static u32 bucket_hash(u64 b) { return (u32)((b * 0x9E3779B97F4A7C15ull) >> 32); }
/* the bucket's place, made where make is set: -1 for none */
static i64 bucket_at(u64 b, int make) {
    if (make && (u64)(g_sk.used + 1) * 2 > g_sk.cap) {
        const u32 cap = g_sk.cap ? g_sk.cap * 2 : 4096;
        u64* key = calloc(cap, sizeof *key);
        u32* head = calloc(cap, sizeof *head);
        if (!key || !head) {
            free(key), free(head);
            return -1;
        }
        for (u32 i = 0; i < g_sk.cap; i++) {
            if (!g_sk.key[i]) continue;
            u32 j = bucket_hash(g_sk.key[i] - 1) & (cap - 1);
            while (key[j]) j = (j + 1) & (cap - 1);
            key[j] = g_sk.key[i];
            head[j] = g_sk.head[i];
        }
        free(g_sk.key), free(g_sk.head);
        g_sk.key = key, g_sk.head = head, g_sk.cap = cap;
    }
    if (!g_sk.cap) return -1;
    for (u32 j = bucket_hash(b) & (g_sk.cap - 1);; j = (j + 1) & (g_sk.cap - 1)) {
        if (g_sk.key[j] == b + 1) return j;
        if (!g_sk.key[j]) {
            if (!make) return -1;
            g_sk.key[j] = b + 1;
            g_sk.used++;
            return j;
        }
    }
}
/* the bits of the buckets over [gva, gva + n): a record over them was made valid */
static void bits_set(u64 gva, u64 n) {
    for (u64 b = gva >> SKIP_BUCKET; b <= (gva + n - 1) >> SKIP_BUCKET && b < (1ull << (SKIP_VA_BITS - SKIP_BUCKET));
         b++)
        g_sk.bits[b >> 6] |= 1ull << (b & 63);
}
/* entry in the index over [gva, gva + n): 0 where memory ran out */
static int index_add(u64 gva, u64 n, u32 entry) {
    for (u64 b = gva >> SKIP_BUCKET; b <= (gva + n - 1) >> SKIP_BUCKET; b++) {
        if (g_sk.nnode == g_sk.node_cap) {
            const u32 cap = g_sk.node_cap ? g_sk.node_cap * 2 : 8192;
            SkipNode* node = realloc(g_sk.node, (size_t)cap * sizeof *node);
            if (!node) return 0;
            g_sk.node = node, g_sk.node_cap = cap;
        }
        const i64 at = bucket_at(b, 1);
        if (at < 0) return 0;
        g_sk.node[g_sk.nnode] = (SkipNode){entry, g_sk.head[at]};
        g_sk.head[at] = ++g_sk.nnode;
        if (b < (1ull << (SKIP_VA_BITS - SKIP_BUCKET))) g_sk.bits[b >> 6] |= 1ull << (b & 63);
    }
    return 1;
}
static void clear_tic(GpuTic* r, u32 why) {
    if (!r->valid) return;
    r->valid = 0;
    r->cleared = (u8)why;
    g_sk.n.cleared[why]++;
}
static void clear_tsc(GpuTsc* s, u32 why) {
    if (!s->valid) return;
    s->valid = 0;
    s->cleared = (u8)why;
    g_sk.n.cleared[why]++;
}
static void clear_all(u32 why) {
    for (u32 i = 0; i < g_sk.nlist; i++) {
        const u32 e = g_sk.list[i];
        if (e & SKIP_TSC) {
            GpuTsc* s = tsc_rec(e & ~SKIP_TSC);
            if (s) clear_tsc(s, why);
        } else {
            GpuTic* r = tic_rec(e);
            if (r) clear_tic(r, why);
        }
    }
}
static int overlaps(u64 a, u64 n, u64 b, u64 m) { return a < b + m && b < a + n; }
static void apply(u64 gva, u64 n, u32 why) {
    g_sk.n.events++;
    if (!n) return;
    if (n > SKIP_WIDE) {
        clear_all(why);
        return;
    }
    const u64 end = (gva + n - 1) >> SKIP_BUCKET, mapped = 1ull << (SKIP_VA_BITS - SKIP_BUCKET);
    for (u64 b = gva >> SKIP_BUCKET; b <= end; b++) {
        if (b < mapped) { /* the next bucket with nodes, a word at a time */
            u64 w = g_sk.bits[b >> 6] & (~0ull << (b & 63));
            while (!w && (b | 63) < end && (b | 63) + 1 < mapped) {
                b = (b | 63) + 1;
                w = g_sk.bits[b >> 6];
            }
            if (!w) {
                b |= 63;
                continue;
            }
            b = (b & ~63ull) + (u64)snx_ctz64(w);
            if (b > end) break;
        }
        const i64 at = bucket_at(b, 0);
        if (at < 0) continue;
        int live = 0; /* a valid record left in the bucket */
        for (u32 k = g_sk.head[at]; k; k = g_sk.node[k - 1].next) {
            const u32 e = g_sk.node[k - 1].entry;
            if (e & SKIP_TSC) {
                GpuTsc* s = tsc_rec(e & ~SKIP_TSC);
                if (s && s->valid && overlaps(gva, n, g_pg.smp_pool + (u64)(e & ~SKIP_TSC) * 32, 32)) clear_tsc(s, why);
                live |= s && s->valid;
            } else {
                GpuTic* r = tic_rec(e);
                if (r && r->valid &&
                    (overlaps(gva, n, r->gva, r->size) || overlaps(gva, n, g_pg.tex_pool + (u64)e * 32, 32)))
                    clear_tic(r, why);
                live |= r && r->valid;
            }
        }
        /* none valid: the next events pass the bucket at its bit, until a record over it is made valid (bits_set) */
        if (!live && b < mapped) g_sk.bits[b >> 6] &= ~(1ull << (b & 63));
    }
}
void vk_pool_gpu_event(u64 gva, u64 n, u32 why) {
    if (!skip_on()) return;
    const u32 h = (u32)(((gva ^ n * 0x9E3779B97F4A7C15ull) * 0x9E3779B97F4A7C15ull) >> 58);
    pm_lock(&g_sk.lk);
    SkipEvent* r = &g_sk.recent[h];
    const u32 valids = atomic_load_explicit(&g_sk.valids, memory_order_acquire);
    /* queued already, with no record made valid since: taken in again, it would clear nothing */
    if (r->n == n && r->gva == gva && r->why == why && r->valids == valids) {
        pm_unlock(&g_sk.lk);
        return;
    }
    *r = (SkipEvent){gva, n, why, valids};
    if (g_sk.nev < SKIP_EVENTS)
        g_sk.ev[g_sk.nev++] = (SkipEvent){gva, n, why};
    else
        g_sk.over = 1;
    atomic_store_explicit(&g_sk.any, 1, memory_order_release);
    pm_unlock(&g_sk.lk);
}
void vk_pool_gpu_swapped(const Surf* t) {
    if (!skip_on() || !t || (t->gva >> 63) || !g_sk.bits) return;
    apply(t->gva, t->size ? t->size : 1, POOL_SKIP_EV_SWAP);
}
static void pending_event(u64 gva, u64 n) { vk_pool_gpu_event(gva, n, POOL_SKIP_EV_PENDING); }
/* whether the CPU wrote [gva, gva + size) since the write tracking's clock since, or the tracking can't tell */
static int cpu_written(u64 gva, u64 size, u32 since) {
    for (u64 o = 0; o < size;) {
        u64 cpu = 0;
        const u64 n = gmmu_run(gva + o, size - o, &cpu);
        if (!n) {
            o += 0x1000 - ((gva + o) & 0xFFF);
            continue;
        }
        const u8* host = gmem_host(gva + o, n);
        if (!host || vk_written_since(host, n, since) != 0) return 1;
        o += n;
    }
    return 0;
}
/* guest memory behind [gva, gva + size) if it is one run of it, else NULL */
static const u8* host_run(u64 gva, u64 size) {
    u64 cpu = 0;
    return gmmu_run(gva, size, &cpu) == size ? GP(cpu) : NULL;
}
/* cpu_written over a range of guest memory: the quick answer where its leaves are taken in for this epoch (by the
   scanner, or an earlier question), else the full one */
static int host_written(const u8* host, u64 size, u32 since) {
    int w = vk_written_quick(host, size, since);
    if (w < 0) {
        g_sk.n.ask_full++;
        w = vk_written_since(host, size, since);
    }
    return w != 0;
}
/* whether a header's 32 bytes are other than the record's: its bytes, not its page, as the game writes the headers of
   its next frames beside the ones a frame reads, and a page's write marks all 128 of them */
static int header_moved(const u8* host, const u8 head[32]) { return !host || memcmp(host, head, 32) != 0; }
/* whether a valid record's memory is as the CPU left it at its clock. Asked at the record's first claim in each write
   epoch, not in a walk at the epoch's start: there the scanner had not taken the leaves in yet, and each first question
   about a leaf scanned it on this thread (about 7 us a leaf on the race). The CPU's writes found clear the record */
static int tic_fresh(GpuTic* r, u32 tic) {
    if (r->asked == g_sk.seq) return 1;
    const u64 w0 = plat_ns();
    const u32 now = vk_ww_now(); /* before a byte is asked */
    g_sk.n.asked++;
    const int w = header_moved(r->hhost, r->head) ||
                  (r->host ? host_written(r->host, r->size, r->clock) : cpu_written(r->gva, r->size, r->clock));
    if (w)
        clear_tic(r, POOL_SKIP_EV_CPU);
    else
        r->clock = now, r->asked = g_sk.seq;
    g_sk.n.ask_ns += plat_ns() - w0;
    return !w;
}
static int tsc_fresh(GpuTsc* s, u32 tsc) {
    if (s->asked == g_sk.seq) return 1;
    const u64 w0 = plat_ns();
    const u32 now = vk_ww_now();
    g_sk.n.asked++;
    const int w = header_moved(s->hhost, s->head);
    if (w)
        clear_tsc(s, POOL_SKIP_EV_CPU);
    else
        s->clock = now, s->asked = g_sk.seq;
    g_sk.n.ask_ns += plat_ns() - w0;
    return !w;
}
/* the events queued since the last draw, the page tables, and a new write epoch */
static void skip_take_events(void) {
    if (!skip_on()) return;
    const u64 t0 = plat_ns();
    if (!g_sk.bits && !(g_sk.bits = calloc(((size_t)1 << (SKIP_VA_BITS - SKIP_BUCKET)) / 64, sizeof *g_sk.bits)))
        fatal("vulkan: no memory for pool_map_skip's bitmap");
    if (!g_sk.watching) {
        gpu_set_gva_watch(vk_tex_events_gva);
        pend_set_watch(pending_event);
        g_sk.watching = 1;
    }
    const u64 gm = gmmu_changes();
    if (gm != g_sk.gmmu) {
        g_sk.gmmu = gm;
        clear_all(POOL_SKIP_EV_ALL);
    }
    if (atomic_load_explicit(&g_sk.any, memory_order_acquire)) {
        static SkipEvent ev[SKIP_EVENTS];
        pm_lock(&g_sk.lk);
        const u32 n = g_sk.nev;
        const int over = g_sk.over;
        memcpy(ev, g_sk.ev, n * sizeof *ev);
        g_sk.nev = 0;
        g_sk.over = 0;
        atomic_store_explicit(&g_sk.any, 0, memory_order_release);
        pm_unlock(&g_sk.lk);
        if (over) clear_all(POOL_SKIP_EV_ALL);
        for (u32 i = 0; i < n; i++) apply(ev[i].gva, ev[i].n, ev[i].why);
    }
    const u32 epoch = vk_ww_epoch();
    if (!g_sk.epoch_known || epoch != g_sk.epoch) {
        g_sk.epoch = epoch;
        g_sk.epoch_known = 1;
        g_sk.seq++; /* each record's CPU writes are asked again, at its first claim (tic_fresh) */
        g_sk.n.epochs++;
        /* the records that went invalid out of the list, so that it holds the valid ones for clear_all and the index
           (index_again) */
        for (u32 i = 0; i < g_sk.nlist;) {
            const u32 e = g_sk.list[i];
            GpuTic* r = e & SKIP_TSC ? NULL : tic_rec(e);
            GpuTsc* s = e & SKIP_TSC ? tsc_rec(e & ~SKIP_TSC) : NULL;
            if (r ? r->valid : s ? s->valid : 0) {
                i++;
                continue;
            }
            if (r) r->listed = 0;
            if (s) s->listed = 0;
            g_sk.list[i] = g_sk.list[--g_sk.nlist];
        }
    }
    g_sk.n.take_ns += plat_ns() - t0;
}
static int list_add(u32 e) {
    if (g_sk.nlist == g_sk.list_cap) {
        const u32 cap = g_sk.list_cap ? g_sk.list_cap * 2 : 4096;
        u32* list = realloc(g_sk.list, (size_t)cap * sizeof *list);
        if (!list) return 0;
        g_sk.list = list, g_sk.list_cap = cap;
    }
    g_sk.list[g_sk.nlist++] = e;
    return 1;
}
/* the index made again from the valid records, where nodes of moved records piled up */
static void index_again(void) {
    free(g_sk.key), free(g_sk.head);
    g_sk.key = NULL, g_sk.head = NULL;
    g_sk.cap = g_sk.used = g_sk.nnode = 0;
    memset(g_sk.bits, 0, ((size_t)1 << (SKIP_VA_BITS - SKIP_BUCKET)) / 8);
    for (u32 i = 0; i < g_sk.nlist; i++) {
        const u32 e = g_sk.list[i];
        if (e & SKIP_TSC) {
            GpuTsc* s = tsc_rec(e & ~SKIP_TSC);
            if (!s) continue;
            s->header_indexed = index_add(g_pg.smp_pool + (u64)(e & ~SKIP_TSC) * 32, 32, e);
            if (!s->header_indexed) clear_tsc(s, POOL_SKIP_EV_ALL);
        } else {
            GpuTic* r = tic_rec(e);
            if (!r) continue;
            r->header_indexed = index_add(g_pg.tex_pool + (u64)e * 32, 32, e);
            const int ok = r->header_indexed && index_add(r->gva, r->size, e);
            r->indexed_gva = ok ? r->gva : 0, r->indexed_size = ok ? r->size : 0;
            if (!ok) clear_tic(r, POOL_SKIP_EV_ALL);
        }
    }
    /* the records not in the list are not valid: their next note indexes them anew */
    for (u32 p = 0; p < TIC_PAGES; p++)
        if (g_pg.tic[p])
            for (u32 i = 0; i < PAGE; i++)
                if (!g_pg.tic[p][i].listed) g_pg.tic[p][i].header_indexed = 0, g_pg.tic[p][i].indexed_size = 0;
    for (u32 p = 0; p < TSC_PAGES; p++)
        if (g_pg.tsc[p])
            for (u32 i = 0; i < PAGE; i++)
                if (!g_pg.tsc[p][i].listed) g_pg.tsc[p][i].header_indexed = 0;
    g_sk.live_nodes = g_sk.nnode;
}
/* the record of handle vouches for class cls and sampler shadow from now, with t as it is */
static void skip_note(u32 handle, u32 cls, int num, int shadow, const Surf* t) {
    if (!skip_on() || !t || (t->gva >> 63) || !t->size || t->size > SKIP_WIDE) return;
    const u32 tic = handle & 0xFFFFFu, tsc = (handle >> 20) & 0xFFFu;
    GpuTic* r = tic_rec(tic);
    GpuTsc* s = tsc_rec(tsc);
    if (!r || !s) return;
    if (g_sk.nnode > SKIP_NODES || g_sk.nnode > 2 * g_sk.live_nodes + 65536) index_again();
    if (!r->header_indexed) r->header_indexed = (u8)index_add(g_pg.tex_pool + (u64)tic * 32, 32, tic);
    if (r->indexed_gva != t->gva || r->indexed_size != t->size) {
        const int ok = index_add(t->gva, t->size, tic);
        r->indexed_gva = ok ? t->gva : 0, r->indexed_size = ok ? t->size : 0;
    }
    if (!s->header_indexed) s->header_indexed = (u8)index_add(g_pg.smp_pool + (u64)tsc * 32, 32, tsc | SKIP_TSC);
    if (!r->header_indexed || !s->header_indexed || r->indexed_gva != t->gva || r->indexed_size != t->size) return;
    const u32 now = vk_ww_now();
    if (r->t != t || r->img != t->img || r->wgen != t->wgen || r->takes != t->takes || r->lod_floor != t->lod_floor)
        r->valid = 0; /* another texture or another state: the classes vouched for before go */
    r->t = t, r->img = t->img, r->wgen = t->wgen, r->takes = t->takes, r->lod_floor = t->lod_floor;
    r->gva = t->gva, r->size = t->size;
    /* its texels matched memory at its tracking clock (tex_check): the asks start there */
    if (!r->valid) {
        r->clock = t->wseen ? t->wseen : now;
        r->host = host_run(t->gva, t->size);
        r->hhost = host_run(g_pg.tex_pool + (u64)tic * 32, 32);
        r->asked = 0;
        if (r->hhost) memcpy(r->head, r->hhost, 32);
        bits_set(t->gva, t->size);
        bits_set(g_pg.tex_pool + (u64)tic * 32, 32);
        atomic_fetch_add_explicit(&g_sk.valids, 1, memory_order_release);
    }
    if (r->valid >> cls & 1 && (r->num[cls] != num || r->tsc[cls] != tsc))
        r->valid &= (u8) ~(1u << cls); /* read as another kind, or with another sampler's header */
    r->num[cls] = (u8)num;
    r->tsc[cls] = (u16)tsc;
    r->valid |= (u8)(1u << cls);
    if (!r->listed) r->listed = (u8)list_add(tic);
    if (!s->valid) {
        s->clock = now;
        s->hhost = host_run(g_pg.smp_pool + (u64)tsc * 32, 32);
        s->asked = 0;
        if (s->hhost) memcpy(s->head, s->hhost, 32);
        bits_set(g_pg.smp_pool + (u64)tsc * 32, 32);
        atomic_fetch_add_explicit(&g_sk.valids, 1, memory_order_release);
    }
    s->valid |= (u8)(1u << shadow);
    if (!s->listed) s->listed = (u8)list_add(tsc | SKIP_TSC);
    if (!r->listed) r->valid = 0;
    if (!s->listed) s->valid = 0;
}
void vk_pool_gpu_judge(u32 handle, u32 cls, int num, int shadow, VkImageView view, VkSampler smp, int took,
                       const Surf* t) {
    if (!skip_on()) return;
    const u32 tic = handle & 0xFFFFFu, tsc = (handle >> 20) & 0xFFFu;
    GpuTic* r = tic_rec(tic);
    GpuTsc* s = tsc_rec(tsc);
    /* a record of another number kind or sampler header, or on a page that this draw changed (not in the draw's map),
       claims nothing */
    const int claim = r && s && (r->valid >> cls & 1) && (s->valid >> shadow & 1) && r->slot[cls] && s->slot[shadow] &&
                      r->num[cls] == num && r->tsc[cls] == tsc && !g_pg.tic_dirty[tic >> SH_MAP_PAGE_SHIFT] &&
                      !g_pg.tsc_dirty[tsc >> SH_MAP_PAGE_SHIFT] && tic_fresh(r, tic) && tsc_fresh(s, tsc);
    if (!claim) {
        g_sk.n.unclaimed[!r || !(r->valid >> cls & 1) ? (r ? r->cleared : 0) : s ? s->cleared : 0]++;
    } else {
        const int wrong = !took       ? POOL_SKIP_WRONG_UNTAKEN
                          : t != r->t ? POOL_SKIP_WRONG_TEXTURE
                          : t->img != r->img || t->wgen != r->wgen || t->lod_floor != r->lod_floor
                              ? POOL_SKIP_WRONG_LOADED
                          : t->takes != r->takes ? POOL_SKIP_WRONG_TAKEN
                                                 : -1;
        if (wrong < 0)
            g_sk.n.right++;
        else
            g_sk.n.wrong[wrong]++;
        if (wrong >= 0) {
            const char* untaken = atomic_load_explicit(&g_pg.gone_any, memory_order_acquire)
                                      ? "views destroyed not taken in"
                                  : r->view[cls] != view  ? "another view"
                                  : s->smp[shadow] != smp ? "another sampler"
                                                          : "the map refused it";
            WARN_LIMIT(
                16,
                "vulkan: pool_map_skip: the record of handle %08x (class %u) claimed its slot, and the slot came "
                "out %s%s (a %ux%u texture at %llx, read as kind %d; against the record: %s Surf, image %s, "
                "write generation %u to %u, lowest level %u to %u, takes %u to %u, the record's texture at "
                "%llx)\n",
                handle, cls,
                wrong == POOL_SKIP_WRONG_UNTAKEN   ? "untaken: "
                : wrong == POOL_SKIP_WRONG_TEXTURE ? "another texture"
                : wrong == POOL_SKIP_WRONG_LOADED  ? "loaded again"
                                                   : "with a drawn target taken",
                wrong == POOL_SKIP_WRONG_UNTAKEN ? untaken : "", t ? t->w : 0, t ? t->h : 0,
                (unsigned long long)(t ? t->gva : 0), num, t == r->t ? "the same" : "another",
                t && t->img == r->img ? "the same" : "another", r->wgen, t ? t->wgen : 0, r->lod_floor,
                t ? t->lod_floor : 0, r->takes, t ? t->takes : 0, (unsigned long long)r->gva);
        }
    }
    if (took) skip_note(handle, cls, num, shadow, t);
}
int vk_pool_gpu_draw(u64 tex_pool, u32 tex_max, u64 smp_pool, u32 smp_max, u64* address, u32* header) {
    if (!made() || !null_slots()) return 0;
    take_gone();
    if (tex_pool != g_pg.tex_pool || smp_pool != g_pg.smp_pool) {
        records_free();
        g_pg.tex_pool = tex_pool;
        g_pg.smp_pool = smp_pool;
        g_pg.n.switches++;
    }
    skip_take_events();
    const u64 frame = vk_frame_id();
    if (frame != g_pg.frame) {
        g_pg.frame = frame;
        g_pg.slot = vk_frame_slot() % VK_FRAMES;
        g_pg.used = 4; /* word 0 is no place: 0 stands for none */
        memset(g_pg.tic_at, 0, sizeof g_pg.tic_at);
        memset(g_pg.tsc_at, 0, sizeof g_pg.tsc_at);
        g_pg.zero_tic = g_pg.zero_tsc = 0;
        g_pg.stale = 1, g_pg.gen++;
    }
    if (g_pg.full_frame == frame + 1) return 0;
    const u32 tic_pages = ((tex_max > 0xFFFFF ? 0xFFFFF : tex_max) >> SH_MAP_PAGE_SHIFT) + 1,
              tsc_pages = ((smp_max > 0xFFF ? 0xFFF : smp_max) >> SH_MAP_PAGE_SHIFT) + 1;
    if (tic_pages != g_pg.tic_pages || tsc_pages != g_pg.tsc_pages) g_pg.stale = 1, g_pg.gen++;
    if (!g_pg.stale) {
        *address = g_pg.address[g_pg.slot];
        *header = g_pg.header;
        return 1;
    }
    static u32 words[PAGE * SH_MAP_TIC_WORDS];
    int ok = 1;
    for (u32 p = 0; p < tic_pages && ok; p++) {
        if (g_pg.tic_at[p] && !g_pg.tic_dirty[p]) continue;
        const GpuTic* page = g_pg.tic[p];
        if (!page) {
            if (!g_pg.zero_tic) {
                memset(words, 0, PAGE * SH_MAP_TIC_WORDS * 4);
                ok = (g_pg.zero_tic = put(words, PAGE * SH_MAP_TIC_WORDS)) != 0;
            }
            g_pg.tic_at[p] = g_pg.zero_tic;
        } else {
            memset(words, 0, PAGE * SH_MAP_TIC_WORDS * 4);
            for (u32 i = 0; i < PAGE; i++)
                for (u32 c = 0; c < SH_MAP_CLASSES; c++)
                    words[i * SH_MAP_TIC_WORDS + c / 2] |= (u32)page[i].slot[c] << (16 * (c & 1));
            ok = (g_pg.tic_at[p] = put(words, PAGE * SH_MAP_TIC_WORDS)) != 0;
            g_pg.n.pages_written++;
        }
        g_pg.tic_dirty[p] = 0;
    }
    for (u32 p = 0; p < tsc_pages && ok; p++) {
        if (g_pg.tsc_at[p] && !g_pg.tsc_dirty[p]) continue;
        const GpuTsc* page = g_pg.tsc[p];
        if (!page) {
            if (!g_pg.zero_tsc) {
                memset(words, 0, PAGE * SH_MAP_TSC_WORDS * 4);
                ok = (g_pg.zero_tsc = put(words, PAGE * SH_MAP_TSC_WORDS)) != 0;
            }
            g_pg.tsc_at[p] = g_pg.zero_tsc;
        } else {
            for (u32 i = 0; i < PAGE; i++) {
                words[i * SH_MAP_TSC_WORDS] = (u32)page[i].slot[0] | (u32)page[i].slot[1] << 16;
                words[i * SH_MAP_TSC_WORDS + 1] = 0;
            }
            ok = (g_pg.tsc_at[p] = put(words, PAGE * SH_MAP_TSC_WORDS)) != 0;
            g_pg.n.pages_written++;
        }
        g_pg.tsc_dirty[p] = 0;
    }
    u32 tic_dir = ok ? put(g_pg.tic_at, tic_pages) : 0, tsc_dir = tic_dir ? put(g_pg.tsc_at, tsc_pages) : 0;
    const u32 head[2] = {tic_dir, tsc_dir};
    const u32 h = tsc_dir ? put(head, 2) : 0;
    if (!h) { /* no room until the next frame: the pages not written stay dirty */
        g_pg.full_frame = frame + 1;
        g_pg.n.full++;
        memset(g_pg.tic_at, 0, sizeof g_pg.tic_at);
        memset(g_pg.tsc_at, 0, sizeof g_pg.tsc_at);
        g_pg.stale = 1, g_pg.gen++;
        return 0;
    }
    g_pg.tic_pages = tic_pages;
    g_pg.tsc_pages = tsc_pages;
    g_pg.header = h;
    g_pg.stale = 0;
    g_pg.n.versions++;
    g_pg.gen++;
    *address = g_pg.address[g_pg.slot];
    *header = h;
    return 1;
}
int vk_pool_gpu_take(u32 handle, u32 cls, int shadow, VkImageView view, VkSampler smp, u32* image_slot) {
    if (atomic_load_explicit(&g_pg.gone_any, memory_order_acquire)) return 0; /* the next draw takes them in */
    const u32 tic = handle & 0xFFFFFu, tsc = (handle >> 20) & 0xFFFu;
    const GpuTic* page = g_pg.tic[tic >> SH_MAP_PAGE_SHIFT];
    const GpuTsc* spage = g_pg.tsc[tsc >> SH_MAP_PAGE_SHIFT];
    /* the page as the draw's map holds it: one the draw changed is the next draw's */
    if (!page || !spage || g_pg.tic_dirty[tic >> SH_MAP_PAGE_SHIFT] || g_pg.tsc_dirty[tsc >> SH_MAP_PAGE_SHIFT])
        return 0;
    const GpuTic* r = &page[tic & (PAGE - 1)];
    const GpuTsc* s = &spage[tsc & (PAGE - 1)];
    if (r->view[cls] != view || !r->slot[cls] || s->smp[shadow] != smp || !s->slot[shadow]) return 0;
    *image_slot = r->slot[cls];
    return 1;
}
void vk_pool_gpu_learn(u32 handle, u32 cls, int num, int shadow, VkImageView view, VkSampler smp, u32 image_slot,
                       u32 sampler_slot, const Surf* t) {
    const u32 tic = handle & 0xFFFFFu, tsc = (handle >> 20) & 0xFFFu;
    if (!image_slot || image_slot > 0xFFFF || !sampler_slot || sampler_slot > 0xFFFF) return;
    GpuTic** tp = &g_pg.tic[tic >> SH_MAP_PAGE_SHIFT];
    GpuTsc** sp = &g_pg.tsc[tsc >> SH_MAP_PAGE_SHIFT];
    if (!*tp && !(*tp = calloc(PAGE, sizeof **tp))) return;
    if (!*sp && !(*sp = calloc(PAGE, sizeof **sp))) return;
    GpuTsc* s = &(*sp)[tsc & (PAGE - 1)];
    if (s->smp[shadow] && s->smp[shadow] != smp) { /* the index's other sampler stays: this slot takes its word */
        g_pg.n.conflicts++;
        return;
    }
    if (!s->smp[shadow]) {
        s->smp[shadow] = smp;
        s->slot[shadow] = (u16)sampler_slot;
        g_pg.tsc_dirty[tsc >> SH_MAP_PAGE_SHIFT] = 1;
    }
    GpuTic* r = &(*tp)[tic & (PAGE - 1)];
    r->view[cls] = view;
    r->slot[cls] = (u16)image_slot;
    r->any = 1;
    g_pg.tic_dirty[tic >> SH_MAP_PAGE_SHIFT] = 1;
    g_pg.stale = 1, g_pg.gen++;
    g_pg.n.learned++;
    skip_note(handle, cls, num, shadow, t);
}
u64 vk_pool_gpu_gen(void) {
    return atomic_load_explicit(&g_pg.gone_any, memory_order_acquire) ? 0 : g_pg.gen + 1;
}
void vk_pool_gpu_count(int why) {
    if (why >= 0 && why < VK_POOL_GPU_WHY_N) g_pg.n.why[why]++;
}
void vk_pool_gpu_counts(VkPoolGpuCounts* c) { *c = g_pg.n; }
void vk_pool_gpu_forget(void) {
    records_free();
    g_pg.tex_pool = g_pg.smp_pool = 0;
}
void vk_pool_gpu_log(u64 presents) {
    if (!g_spirv_translate.pool_map) return;
    static VkPoolGpuCounts was;
    const VkPoolGpuCounts* n = &g_pg.n;
    const double p = presents ? (double)presents : 1.0;
    LOG("vulkan: pool map, a present: %.1f slots through the map; their own words for %.1f a record the draw could not "
        "use, %.1f memory or indexed handles, %.1f a view of another surface or layout, %.1f handles past the pools, "
        "%.1f a colour depth compare, %.1f no map for the draw; %.1f records learned (%.1f samplers kept over another), "
        "%.1f forgotten; %.1f pages and %.1f KB written, %.1f versions, %.1f arenas full; %llu MB of map memory\n",
        (double)(n->why[VK_POOL_GPU_MAP] - was.why[VK_POOL_GPU_MAP]) / p,
        (double)(n->why[VK_POOL_GPU_MISS] - was.why[VK_POOL_GPU_MISS]) / p,
        (double)(n->why[VK_POOL_GPU_HANDLE] - was.why[VK_POOL_GPU_HANDLE]) / p,
        (double)(n->why[VK_POOL_GPU_VIEW] - was.why[VK_POOL_GPU_VIEW]) / p,
        (double)(n->why[VK_POOL_GPU_PAST] - was.why[VK_POOL_GPU_PAST]) / p,
        (double)(n->why[VK_POOL_GPU_COMPARE] - was.why[VK_POOL_GPU_COMPARE]) / p,
        (double)(n->why[VK_POOL_GPU_NONE] - was.why[VK_POOL_GPU_NONE]) / p, (double)(n->learned - was.learned) / p,
        (double)(n->conflicts - was.conflicts) / p, (double)(n->forgotten - was.forgotten) / p,
        (double)(n->pages_written - was.pages_written) / p, (double)(n->words_written - was.words_written) * 4 / 1024 / p,
        (double)(n->versions - was.versions) / p, (double)(n->full - was.full) / p,
        (unsigned long long)(n->gpu_bytes >> 20));
    was = *n;
    if (!skip_on()) return;
    static PoolSkipCounts sw;
    const PoolSkipCounts* k = &g_sk.n;
#define D(f) ((double)(k->f - sw.f) / p)
    LOG("vulkan: pool map skip (shadow), a present: %.1f claims right, wrong: %.1f another view or sampler, %.1f another "
        "texture, %.1f loaded again, %.1f a target taken; unclaimed: %.1f never valid, %.1f by a GPU-side write, %.1f a "
        "surface, %.1f a result pending, %.1f a CPU write, %.1f a view gone, %.1f an image swap, %.1f all; cleared %.1f "
        "GPU, %.1f surface, %.1f pending, %.1f CPU, %.1f swap, %.1f all; %.1f events, %.1f write epochs, %.1f records asked "
        "for the CPU's writes (%.1f full questions); %.3f ms taking events in, %.3f ms asking; %u records valid, %u "
        "index nodes\n",
        D(right), D(wrong[POOL_SKIP_WRONG_UNTAKEN]), D(wrong[POOL_SKIP_WRONG_TEXTURE]),
        D(wrong[POOL_SKIP_WRONG_LOADED]), D(wrong[POOL_SKIP_WRONG_TAKEN]), D(unclaimed[POOL_SKIP_EV_NONE]),
        D(unclaimed[POOL_SKIP_EV_GPU]), D(unclaimed[POOL_SKIP_EV_SURFACE]), D(unclaimed[POOL_SKIP_EV_PENDING]),
        D(unclaimed[POOL_SKIP_EV_CPU]), D(unclaimed[POOL_SKIP_EV_VIEW]), D(unclaimed[POOL_SKIP_EV_SWAP]),
        D(unclaimed[POOL_SKIP_EV_ALL]), D(cleared[POOL_SKIP_EV_GPU]), D(cleared[POOL_SKIP_EV_SURFACE]),
        D(cleared[POOL_SKIP_EV_PENDING]), D(cleared[POOL_SKIP_EV_CPU]), D(cleared[POOL_SKIP_EV_SWAP]),
        D(cleared[POOL_SKIP_EV_ALL]), D(events), D(epochs), D(asked), D(ask_full), D(take_ns) / 1e6, D(ask_ns) / 1e6,
        g_sk.nlist, g_sk.nnode);
#undef D
    sw = *k;
}

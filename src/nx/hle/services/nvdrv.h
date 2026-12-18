/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* What nvdrv shares with the GPU, host1x and vi: nvmap handles, the GPU's address space, and the syncpoints */
#ifndef SNX_NVDRV_H
#define SNX_NVDRV_H
#include "nx/runtime/state_fns.h"
#include "common/cpu/aarch64/cpu.h"
#include "nx/runtime/platform/plat.h" /* PMutex, PCond */

/* The syncpoint ids the table holds. An id at or past it would alias a smaller one: it reads 0, never counts as
   reached, and the ioctls refuse it. syncpt_alloc hands out fewer (NVIDIA's stream library has room for 128). Wider
   than both the 128 below and Eden's MaxSyncPoints (192), so an id a game names that syncpt_alloc didn't hand out
   still reads, increments and waits as itself */
#define SYNCPT_IDS 256
/* The ids syncpt_alloc hands out, [SYNCPT_FIRST, SYNCPT_N), 108 of them: GPU channels and host1x's NVDEC and VIC
   channels alike. SYNCPT_N is the 128 NVIDIA's stream library (NvRmStream) sizes its per-syncpoint tables at, since
   NvRmChannelNumSyncPoints in the game's library is a stub that fails: an id of 128 or more crashed the first VIC
   job in NvRmStreamBegin and wrote past the table into the game's heap (host1x once took ids from 200). The first 20
   are never handed out, as the allocator has always started there; nothing in its history says why. Eden's fixed ids
   (12 VIC, 26 and 27 the vblanks, 0x36 NVDEC, 0x37 NVJPG) aren't kept out: nothing here uses a fixed id */
#define SYNCPT_FIRST 20u
#define SYNCPT_N     128u

void nv_init(void);
/* an ioctl on fd that a restored thread makes again (svc_service_retry): the use of the fd the old one counted goes */
void nv_ioctl_abandon(u32 fd);

/* A live, allocated handle's address and size, read together under nvdrv's lock from any thread. 1, or 0 (both
   outputs 0) for a dead handle */
int nvmap_get(u32 h, u64* addr, u32* size);
u64 nvmap_addr_by_id(u32 id); /* 0 when no live handle has that id */
/* A handle the runtime makes for guest memory the game gave a front end (nvn's memory pools), as the game's NVN
   driver makes one for each pool: created and allocated at once, with one reference, its number its id. 0 when the
   memory isn't page aligned, is past 4 GiB or no number is left. drop gives its reference back, as FREE does */
u32 nvmap_handle_new(u64 addr, u64 size);
void nvmap_handle_drop(u32 h);

/* The guest address a GPU address maps to, 0 when its page isn't mapped */
u64 gmmu_translate(u64 gva);
/* The bytes from gva on, at most max, that stay contiguous in guest memory, with gva's guest address in *cpu. 0 when
   gva's page isn't mapped */
u64 gmmu_run(u64 gva, u64 max, u64* cpu);
/* the GPU MMU table's changes so far (maps and unmaps, counted at their start and their end) */
u64 gmmu_changes(void);
#ifndef __cplusplus
extern _Atomic u64 g_nv_gmmu_changes;
#define gmmu_changes_fast() atomic_load_explicit(&g_nv_gmmu_changes, memory_order_acquire)
#endif
/* Points the pages of [gva, gva + size) at guest memory from cpu on, the renderer told (its mapping bracket): what
   nvhost-as-gpu's MapBufferEx does, and a test without the ioctls */
void gmmu_map(u64 gva, u64 cpu, u64 size);
/* The same with the pages' PTE kind (MapBufferEx's and Remap's kind field): GMMU_KIND_PITCH for memory the GPU reads as
   it lies, any other for a block linear kind, whose GOBs a pitch access sees row by row (gmmu_kind's callers) */
#define GMMU_KIND_PITCH 0u
void gmmu_map_kind(u64 gva, u64 cpu, u64 size, u32 kind);
/* the PTE kind of gva's page, GMMU_KIND_PITCH where it isn't mapped */
u32 gmmu_kind(u64 gva);
/* GPU address space for a front end that maps guest memory itself (nvn's memory pools), from the allocator and
   page table nvhost-as-gpu uses: alloc reserves size bytes at the alignment (a power of two, 0 for the allocator's
   64 KiB) and returns their GPU address, 0 when the space is full; map points page-aligned [gva, gva + size) at guest
   memory from cpu on; unmap clears those pages; free clears them and gives the addresses back */
u64 gmmu_space_alloc(u64 size, u64 align);
/* [gva, gva + size) itself, page-aligned gva, the size taken in whole pages: gva when all of it is free,
   0 when any of it is taken. An Ounce program keeps its addresses below the end of its guest address space for this
   (the allocator's own start past it), so that a pool shows its storage at the storage's own address.
   give_back returns such a range to the allocator at once, without the unmap, which the caller queues */
u64 gmmu_space_alloc_at(u64 gva, u64 size);
void gmmu_space_give_back(u64 gva, u64 size);
void gmmu_space_map(u64 gva, u64 cpu, u64 size);
void gmmu_space_unmap(u64 gva, u64 size);
void gmmu_space_free(u64 gva, u64 size);
/* Changes of the page table that the GPU thread makes later, in order with the work queued after them, so that the
   caller's thread doesn't wait for the renderer's lock that each change takes. gmmu_later adds one and returns its
   sequence number: GMMU_LATER_MAP is gmmu_space_map(gva, cpu, size), GMMU_LATER_UNMAP gmmu_space_unmap(gva, size),
   GMMU_LATER_FREE gmmu_space_free(gva, size), each of the last two then nvmap_handle_drop(nvmap) (0: none). gmmu_later_post queues the GPU
   thread's call that makes the changes up to seq: one after a few gmmu_later calls makes them all. Until a map is
   made, gmmu_translate and gmmu_run on any other thread answer for its pages where the table has no entry, as the
   reads of the caller's thread that come after it expect. The GPU thread's own answers follow the table */
typedef enum { GMMU_LATER_MAP, GMMU_LATER_UNMAP, GMMU_LATER_FREE } GmmuLaterKind;
u32 gmmu_later(GmmuLaterKind kind, u64 gva, u64 cpu, u64 size, u32 nvmap);
void gmmu_later_post(u32 seq);
/* 1 once the GPU thread has made the change seq and every one queued before it (each gmmu_later_post'ed), the results
   pending over their ranges landed as with any change; 0 when timeout_ns ran out first (negative: no limit). The guest
   thread waits off its core. On the GPU thread, the changes are made at once */
int gmmu_later_wait(u32 seq, i64 timeout_ns);
/* Each GPU range that shows guest bytes of [cpu, cpu + size), clipped to them: fn(ctx, gva, n) for the n bytes at
   gva, each mapped page once. The same guest memory is mapped at several GPU addresses, so what is known of it by one
   address holds at the others, and this finds them all from the guest side. From any thread. fn runs under the
   index's lock: it takes no lock and doesn't call back into nvdrv. The index compares addresses only, as the page
   table holds them: guest memory freed under a mapping still counts here, where gmmu_translate reads it as unmapped */
void gmmu_aliases(u64 cpu, u64 size, void (*fn)(void* ctx, u64 gva, u64 n), void* ctx);
/* the log line of the index's builds since the last call, whose counts start over (the renderer's 600 presents) */
void gmmu_alias_log(void);
/* The other way: each run of the page table over [gva, gva + size), a range below 2^40, in GPU order and clipped to it:
   fn(ctx, gva, cpu, n) for n bytes at gva showing guest memory from cpu on, whole pages. Addresses only, and under the
   same lock, as gmmu_aliases */
void gmmu_pieces(u64 gva, u64 size, void (*fn)(void* ctx, u64 gva, u64 cpu, u64 n), void* ctx);

/* Every syncpoint user allocates its ids here, so they stay below the 128 the stream library sizes its tables at.
   Running out is fatal. A freed id can be handed out again */
u32 syncpt_alloc(void);
void syncpt_free(u32 id);
u32 syncpt_read(u32 id);
void syncpt_incr(u32 id);
void syncpt_add(u32 id, u32 n); /* n increments, one wakeup */
/* syncpt_add for a thread holding the renderer's lock (vk_lock), and only inside such a hold: the event slots waiting
   for the value are signaled by the same thread's syncpt_events, which its outermost vk_unlock calls as it lets the
   lock go (vk_release_events). Signaling takes the kernel's lock, and a thread holding that may wait in a trap on
   GPU-owned memory, which is answered under the renderer's lock (memory/own.c) */
void syncpt_add_quiet(u32 id, u32 n);
/* the event slots this thread's syncpt_add_quiet increments reached, signaled: with no renderer's lock held. Nothing
   when there were none since the last call */
void syncpt_events(void);
extern _Atomic u32 g_syncpt_events_due_any;
int syncpt_events_due(void); /* this thread has event slots for syncpt_events to signal */
static inline int syncpt_events_due_fast(void) {
    return atomic_load_explicit(&g_syncpt_events_due_any, memory_order_acquire) && syncpt_events_due();
}
/* A channel promises the next n increments it will make, in order. Returns the value they reach: the fence the ioctl
   hands back, and what nvhost-ctrl reads as the maximum */
u32 syncpt_promise(u32 id, u32 n);
/* 1 once id reaches thresh (across the 32-bit wrap), 0 when the time runs out. 0 looks once, negative waits for good */
int syncpt_wait(u32 id, u32 thresh, i64 timeout_ns);
/* the syncpoint waits that blocked, and those whose time ran out first (syncpt_wait), both since the start */
void syncpt_wait_stats(u64* waits, u64* timeouts);
/* gsv.c: the syncpoint supervisor's armed waits, signaled when a syncpoint moves (called from syncpt_add) */
void gsv_syncpt_changed(void);
/* the game signaled event: whether it was the syncpoint cache's request event, answered by now */
int gsv_syncpoint_request(u32 event);
/* gsv.c: the VI2 display session's vsync (called from vi_vsync_tick at 60 Hz) */
void gsv_vsync_tick(void);
/* the syncpoint shim's guest CPU page (GET_SYNC_RO_MAP), 0 until bound: the game reads syncpoint values there */
extern u64 g_sync_shim_cpu;
/* Runs fn(arg) on the GPU thread after the submissions that promised the fences (id[i], val[i]), i < n <= 4. A fence
   nothing queued has promised is waited for here instead, for at most 1 s, and its id[i] is set to ~0 */
void nv_gpu_call_after(u32 n, u32* id, const u32* val, void (*fn)(void*), void* arg);
/* ---- HLE state in g_hle (hle.h) */
#define NVMAP_HANDLES 8192 /* nvmap's handles, numbered 1..8191 */
#define NV_FDS        256  /* nvdrv's fds, numbered 1..255 */

/* The GPU's page table (gmmu_*), Eden's Tegra::MemoryManager geometry: a 40-bit GPU address space
   (address_space_bits, the characteristics' gpu_va_bit_count 0x28) in 4 KiB pages (page_bits), looked up in two
   levels. A second-level table holds 2^GMMU_L2_BITS page entries (16 MiB of GPU addresses), and the first level the
   2^16 tables the remaining bits name */
#define GMMU_ADDRESS_SPACE_BITS 40
#define GMMU_PAGE_BITS          12
#define GMMU_PAGE_SIZE          (1ull << GMMU_PAGE_BITS)
#define GMMU_PAGE_MASK          (GMMU_PAGE_SIZE - 1)
#define GMMU_L2_BITS            12
#define GMMU_L2_ENTRIES         (1u << GMMU_L2_BITS)
#define GMMU_L1_BITS            (GMMU_ADDRESS_SPACE_BITS - GMMU_PAGE_BITS - GMMU_L2_BITS)
#define NV_GMMU_L1              (1u << GMMU_L1_BITS) /* the first level's entries */
#define GMMU_PAGES              (1ull << (GMMU_ADDRESS_SPACE_BITS - GMMU_PAGE_BITS)) /* pages in the space */

/* ctrl fds with event slots in use at once. Each NvRm user (NVN, a movie player, the video decoder) opens one: games
   hold a handful, one game two */
#define NV_CTRL_TABLES 64
/* a ctrl fd's event slots (Eden's MaxNvEvents) */
#define NV_CTRL_EVENT_SLOTS 64u
/* a channel fd's QueryEvent events, by id: 1 SM exception, 2 SM pause, 3 error notifier (Ryujinx's numbering), 0
   unused */
#define NV_CHANNEL_EVENTS 4u

/* an nvmap handle (nvh, by handle number). CREATE and each FROM_ID take a reference, FREE gives one back; a GPU
   mapping pins it, as the console's nvmap does, and the last reference and pin ends it. allocated: ALLOC gave it guest
   memory at addr */
typedef struct {
    u64 addr;
    u32 size, align, heap, flags;
    u32 id;
    u32 refs, pins;
    int alive, allocated;
    u8 kind;
} NvMapH;
/* what MAP_BUFFER_EX mapped, for UNMAP_BUFFER: [gva, gva+size) maps cpu of nvmap handle h. base is the address
   UNMAP_BUFFER names; a modify (NVHOST_AS_MAP_REMAP) or FREE_SPACE splits a mapping into pieces that keep it. va is the
   VA the mapping took from the allocator (0 when the game placed it), given back when it is unmapped */
typedef struct {
    u64 gva, size, cpu;
    u64 base, va;
    u32 h;
} GMap;
typedef struct {
    u64 a, e;
} VaRange;
/* a run of the GPU page table: its pages [gpage, gpage + pages) show guest pages from cpage on */
typedef struct {
    u64 gpage, pages, cpage;
} GRun;
/* gmmu_aliases' index of the runs by guest page, built from them on its first query after a change. The guest pages
   where a run starts or ends cut guest memory into nbound - 1 intervals, interval i [bound[i], bound[i + 1]), and
   cover[first[i]] to cover[first[i + 1]] are the runs over all of it, so a query walks the intervals its range
   meets. seen[r] is the query that last reported run r, so a run over several intervals is reported once. One block
   from bound, cap bytes */
/* where run `run` starts (bit 0 of key set) or ends in guest memory, by guest page (key >> 1): ends sort first at a
   page */
typedef struct {
    u64 key;
    u32 run;
} GEdge;
typedef struct {
    u64* bound;
    u32* first; /* nbound + 1 entries */
    u32* cover;
    u32* seen;  /* one per run */
    size_t cap;
    u32 nbound, query;
    int stale; /* the runs changed since the index was built */
    /* the runs' 2 * ngruns edges, sorted by key, kept so at every change of the runs (nvdrv.c
       edge_insert, edge_remove), so the build is one pass. edges_ok: they match the runs (0 after a state's load,
       which sorts them again once) */
    GEdge* edge;
    u32 nedge, capedge;
    int edges_ok;
    u32 builds;   /* the index's builds since the last log (gmmu_alias_log) */
    u64 build_ns; /* and their time */
} GAlias;
/* a change of the page table queued for the GPU thread (gmmu_later), with its sequence number */
typedef struct {
    u64 gva, cpu, size;
    u32 seq, nvmap;
    int kind; /* a GmmuLaterKind */
} GLater;
/* an nvhost-ctrl event slot. ev is made on first use and nvdrv keeps a reference. An armed slot (its bit in
   HleNvdrv's armed_mask) is signaled once syncpoint id reaches thresh */
typedef struct {
    u32 ev; /* its kernel object id */
    u32 id, thresh;
} NvEvent;
/* a ctrl fd's event slots (ctrl_evt, a pool under nvev_lk) */
typedef struct {
    u32 fd; /* 1 + the fd whose slots these are, set while it's taken */
    NvEvent slot[NV_CTRL_EVENT_SLOTS];
} NvEventTable;
/* an fd (nvf, by number) */
typedef struct {
    int dev;       /* a DEV_* value, DEV_NONE while the entry is free */
    u32 syncpt;    /* DEV_GPU: the channel's syncpoint, 0 until its first use */
    u64 user_data; /* DEV_GPU: SET_USER_DATA's value, for GET_USER_DATA */
    /* QueryEvent's events of a channel (NV_CHANNEL_EVENTS), made on first query and never signaled: nothing here
       raises them */
    u32 ev[NV_CHANNEL_EVENTS];
    struct H1Ch* h1x; /* DEV_NVDEC, DEV_VIC: the fd's host1x channel (host1x_open) */
    /* the ioctls running on the fd. Close during one only marks it closed, and the last ioctl to leave releases it:
       the entry and its channel stay while an ioctl uses them, and Open doesn't hand the fd out again meanwhile */
    u32 users;
    int closed;
    int s2; /* DEV_CTRLGPU: Ounce characteristics; DEV_GPU: native channel completion semantics */
    u32 tsg_fd; /* DEV_GPU: 1 + the native timeslice-group fd, zero when unbound */
    u32 tsg_subcontext; /* DEV_GPU: native subcontext within that group */
} NvFile;
/* a (device, ioctl) pair logged already */
typedef struct {
    int dev;
    u32 cmd;
} NvSeen;
/* nv_init sets the two fields that don't start at 0 (nvh_next, big_page_bits) and the locks */
typedef struct {
    NvMapH nvh[NVMAP_HANDLES];
    u32 nvh_next; /* handles below this have been handed out */
    /* freed handles, the oldest first, handed out again once nvh_next has reached the table's end: movies create and
       free buffers for every clip, and a handle past the table would be written outside it */
    u32 nvh_free[NVMAP_HANDLES];
    u32 nvh_nfree;
    _Atomic u64* _Atomic gmmu[NV_GMMU_L1]; /* gmmu[i] -> GMMU_L2_ENTRIES page entries (nvdrv.c's GMMU_PTE_*) */
    GMap* gmaps;
    u32 ngmaps, capgmaps;
    /* the GPU page table again as runs, sorted by GPU page and disjoint, changed with it (gmmu_map, gmmu_unmap: every
       mapping, MAP_BUFFER_EX's, REMAP's and FREE_SPACE's, goes through them), and their index by guest page. Both
       under alias_lock, which is taken last: inside aslock and the renderer's mapping bracket */
    GRun* gruns;
    u32 ngruns, capgruns;
    GAlias alias;
    u32 big_page_bits; /* 64K (AS_BIG_PAGE_BITS_64K) until ALLOC_AS_EX asks otherwise */
    u64 as_range_start, as_range_end, as_range_split; /* ALLOC_AS_EX ranges reported by GET_VA_REGIONS */
    VaRange* vafree;
    u32 nvafree, capvafree;
    int va_ready; /* the free ranges hold the whole region at first (va_init) */
    _Atomic u32 syncpt[SYNCPT_IDS];
    u32 syncpt_max[SYNCPT_IDS];
    u8 syncpt_used[SYNCPT_N];
    u8 syncpt_gpu[SYNCPT_N]; /* a GPU channel's: submissions promise its increments (syncpt_max), the GPU thread makes
                                them (sync_lk) */
    /* each ctrl fd's event slots, a table of ctrl_evt taken on first use and given back with the fd, under
       nvev_lk: 1 + its index, 0 for none. As on the console, the slots are the fd's (Ryujinx's NvHostCtrlDeviceFile
       keeps them per open). A game's GPU fence waits (one fd) and its movie player (another) both use slot 0,
       and with one table between them a thread resetting its event took the other's wake, which then waited for
       good */
    u32 ctrl_ev[NV_FDS];
    NvEventTable ctrl_evt[NV_CTRL_TABLES];
    u32 ctrl_evt_next;
    /* the event slots armed now, a bit each under nvev_lk, and the tables that have one: syncpt_add skips the scan of
       every slot while none is, which is the common case for a game that waits on none of them */
    _Atomic u64 armed_mask[NV_CTRL_TABLES];
    /* RFC #142 rule 1's exception, a summary read without the lock: 1 ns a syncpt_add, the 64 words of armed_mask 8 */
    _Atomic u64 armed_tables;
    /* a game thread arms a slot while GPU and video threads run nv_events_check after their increments: syncpt_add's
       at once, syncpt_add_quiet's at the outermost vk_unlock, after vk_lock goes (syncpt_events). Arming clears the
       event first and does both in one hold: an increment between a separate arm and clear would signal and then
       lose its wakeup, leaving the game waiting for good. A mutex, not a spin: kevent_signal runs under it */
    NvFile nvf[NV_FDS];
    NvSeen seen[256];
    u32 nseen;
} HleNvdrv;
/* nvdrv's host side: locks and condition variables, which a save state never holds (hle.h's g_host) */
typedef struct {
    PMutex lock;
    PMutex aslock; /* held across ioctl_as: the mappings below and the VA allocator */
    PMutex alias_lock;
    PMutex later_lock; /* the queued changes below, taken last */
    /* the changes queued for the GPU thread (gmmu_later): a ring of caplater (a power of two) from later_head, nlater
       of them, the oldest first, under later_lock, and the last sequence number given. nlater is also read without
       it, as a summary. Host state, as the GPU thread's queue is: a save state holds the GPU thread, so none is
       queued then */
    GLater* later;
    u32 later_head;
    _Atomic u32 nlater;
    u32 caplater, later_seq;
    u32 later_done; /* the newest change the GPU thread made, under sync_lk: gmmu_later_wait's waiters use sync_cv */
    PCond sync_cv;
    PMutex sync_lk;
    PMutex submit_lk; /* a submission's promise and its place in the GPU queue, in the same order */
    PMutex nvev_lk;
    /* nv_first_use's (device, ioctl) pairs, under seen_lock */
    PMutex seen_lock;
    /* the waits that blocked (syncpt_wait), and those whose time ran out first, both atomic: the profiler's rates */
    _Atomic u64 syncpt_waits;
    char syncpt_pad[64];
    _Atomic u64 syncpt_timeouts;
} HostNvdrv;
/* nvdrv's thread state, t_hle.nvdrv (hle.h's) */
typedef struct {
    /* this thread's syncpt_add_quiet moved a syncpoint: its syncpt_events checks the event slots where syncpt_add would
       have, so the same thread takes the kernel's lock, after vk_lock goes */
    int events_due;
} TlsNvdrv;
extern const StateFnTable g_nvdrv_state_fns; /* the functions a save state may hold of nvdrv.c */

#endif

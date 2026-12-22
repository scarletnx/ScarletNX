/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* The guest's address space: one host reservation that guest addresses index, its regions, and the memory blocks
   with the states and permissions QueryMemory reports */
#ifndef SNX_MEM_H
#define SNX_MEM_H
#include "common/cpu/aarch64/cpu.h"
#include "common/utilities/endian.h"
#include <string.h>

/* The console's 64-bit layout lies below this (128 GiB): the code, alias, heap and stack regions and the kernel's
   pages. NCE's reservation at the guest's own addresses is no larger (mem_reserve_identity) */
#define AS_MAX 0x2000000000ull
/* The console's 64-bit address space (512 GiB), the most host address space the guest gets: its addresses end below
   it, within the 39 bits an IPC buffer descriptor carries, and tables indexed by guest address are sized for it */
#define AS_TOP 0x8000000000ull
/* A 64-bit application of the pre-2.0 address space type: the console gives these 64 GiB, and everything the game
   holds (an IPC buffer descriptor's address among them) has to fit in 36 bits */
#define AS36 (1ull << 36)
/* The host reservation, which a guest address of either width is an offset below: AS_TOP, or less where the system
   gives less address space (a 39-bit kernel, RLIMIT_AS, iOS without the paid extended-virtual-addressing entitlement),
   when mem_reserve picks a smaller layout to fit it. Under NCE on Android the end of the layout it moved up
   (mem_layout_move) */
extern u64 g_as_size;
#define AS_SIZE (g_as_size)

/* The regions of the address space. The 64-bit layout is g_layout's static value, so it holds before mem_layout32 */
typedef struct {
    u64 base, end; /* what the game may map in */
    u64 heap, heap_size;
    u64 alias, alias_size;
    u64 stack, stack_size;
    u64 kern, kern_end; /* the kernel's own pages (TLS) */
    u64 alias_virtual;  /* the alias region's size GetInfo reports when it is larger than the host backs: 0, alias_size */
} MemLayout;
#define AS_BASE    (g_layout.base)
#define AS_END     (g_layout.end)
#define HEAP_BASE  (g_layout.heap)
#define HEAP_SIZE  (g_layout.heap_size)
#define ALIAS_BASE (g_layout.alias)
#define ALIAS_SIZE (g_layout.alias_size)
#define STACK_BASE (g_layout.stack)
#define STACK_SIZE (g_layout.stack_size)
#define KERN_BASE  (g_layout.kern)
#define KERN_END   (g_layout.kern_end)
/* where a 32-bit process's first module goes */
#define AS32_CODE_BASE 0x200000ull

/* the host address of guest address a, and its inverse GA(p). In integers: under NCE g_mem is 0, and a pointer made by
   adding to a null one is undefined, which lets the compiler take any pointer GP makes for non-null exactly when g_mem
   is, and drop the checks of it (one game's every program bind went empty that way) */
#define MEM_SEG_SHIFT 28u
#define MEM_SEG_SIZE  (1ull << MEM_SEG_SHIFT)
#define MEM_SEG_MASK  (MEM_SEG_SIZE - 1)
#define MEM_SEG_COUNT 512u
#define MEM_REV_COUNT 64u
#ifdef __APPLE__
#include <TargetConditionals.h>
#endif
extern u8* g_mem;
#if defined(__APPLE__) && TARGET_OS_IOS
extern u8* g_mem_seg[MEM_SEG_COUNT];
extern u64 g_mem_rev[MEM_REV_COUNT];
extern int g_mem_seg_on;
static inline u8* mem_gp(u64 a) {
    return g_mem_seg_on ? (u8*)(uintptr_t)((uintptr_t)g_mem_seg[(a >> MEM_SEG_SHIFT) & (MEM_SEG_COUNT - 1)] + a)
                        : (u8*)(uintptr_t)((uintptr_t)g_mem + a);
}
static inline u64 mem_ga(const void* p) {
    u64 off = (u64)((const u8*)p - g_mem);
    return g_mem_seg_on ? (g_mem_rev[off >> MEM_SEG_SHIFT] | (off & MEM_SEG_MASK)) : off;
}
static inline u8* mem_cpu_base(void) { return (u8*)g_mem_seg; }
#else
static inline u8* mem_gp(u64 a) { return (u8*)(uintptr_t)((uintptr_t)g_mem + a); }
static inline u64 mem_ga(const void* p) { return (u64)((const u8*)p - g_mem); }
static inline u8* mem_cpu_base(void) { return g_mem; }
#endif
#define GP(a) mem_gp((u64)(a))
#define GA(p) mem_ga(p)

/* a run of pages with one state, permission and attribute (QueryMemory's MemoryInfo, less the address width) */
typedef struct {
    u64 addr, size;
    u32 state, perm, attr, ipc, dev; /* ipc and dev: IPC and device reference counts */
    u64 pool; /* the alias pool's offset of addr plus 1 when the pages are the pool's, 0 when the reservation's own */
} MemBlock;

/* ldr:ro's code view at base: size bytes of heap at source, then bss_size bytes at bss, the same pages as the sources
   with the alias pool (a copy without, written back by mem_unmap_code). The sources stay locked until then, and the
   view isn't charged again (it is heap memory) */
typedef struct {
    u64 base, source, size, bss, bss_size;
} MemCodeMap;

/* Memory states (MemoryState with its attribute bits, as QueryMemory returns them to the game) */
enum {
    MS_FREE = 0x00000000,
    MS_IO = 0x00182001,
    MS_STATIC = 0x00042002,
    MS_CODE = 0x04DC7E03,
    MS_CODEDATA = 0x07FEBD04,
    MS_NORMAL = 0x077EBD05,
    MS_SHARED = 0x04402006,
    MS_ALIASCODE = 0x04DD7E08,
    MS_ALIASCODEDATA = 0x07FFBD09,
    MS_IPC = 0x045C3C0A,
    MS_STACK = 0x045C3C0B,
    MS_TLS = 0x0400000C,
    MS_TRANSFERED = 0x055C3C0D,
    MS_SHAREDTRANSFERED = 0x045C380E,
    MS_SHAREDCODE = 0x0440380F,
    MS_INACCESSIBLE = 0x00000010,
    MS_KERNEL = 0x00000013,
    MS_GENCODE = 0x04402214,
    MS_CODEOUT = 0x04402015
};
/* MemoryPermission */
enum { PERM_NONE = 0, PERM_R = 1, PERM_W = 2, PERM_RW = 3, PERM_X = 4, PERM_RX = 5, PERM_DONTCARE = 0x10000000 };
/* MemoryAttribute: the bits svcSetMemoryAttribute names, and the set it may change (Uncached and PermissionLocked) */
enum {
    MA_LOCKED = 1, MA_IPC_LOCKED = 2, MA_DEVICE_SHARED = 4, MA_UNCACHED = 8,
    MA_PERMISSION_LOCKED = 0x10, MA_GPU_SHARABLE = 0x20, MA_GPU_SHARED = 0x40
};
#define MA_SET_MASK 0x18u
/* what the calls below return besides 0 */
enum { MEM_BADSTATE = -1, MEM_NOMEM = -2, MEM_LIMIT = -3 };

/* the console's layout below 4 GiB for a 32-bit process, by the NPDM's address space type: 0 with the alias region, 2
   without */
void mem_layout32(unsigned aspace);
/* the console's 64 GiB layout for a 64-bit process of the pre-2.0 address space type (the NPDM's 1), where every
   guest address has to fit in 36 bits */
void mem_layout36(void);
/* Extend a 39-bit process's heap region for the experimental larger application budget. Call after the runtime's
   address-space reservation and before the NPDM can select an older layout. */
void mem_layout_large_heap(void);
/* An Ounce program's larger alias region (EXPERIMENT), after mem_layout_large_heap */
void mem_layout_ounce_alias(void);
/* the layout of a game with a system resource size (VAMM), once the program's metadata says so: before mem_init */
void mem_layout_vamm(void);
/* The guest's address space reserved now, the largest tier the system gives from the console's 128 GiB down to 5 GiB,
   each refused one said: before the game's code takes a share of a small one. mem_init finds it kept, and sets its
   written-page tracking up once the settings are read (plat_vm_track) */
void mem_reserve(void);
/* whether mem_reserve reserved the guest's address space: g_mem, or the guest's own addresses (mem_identity) */
int mem_reserved(void);
/* 1 when the guest's addresses are the host's, for NCE: g_mem is 0 */
int mem_identity(void);
/* Where host address p lies against the guest's reservation, as a crash report says it: in it (with its game
   address), below its start, or past its end (with the start or the end and how far, and the layout's size beside the
   console's 512 GiB), or that none is reserved yet */
void mem_place(const void* p, char* out, size_t size);
/* Under NCE, what of the host's process lies in the guest's reservation and is not the guest's (plat_vm_foreign): their
   count, each one named in out. The runtime gives none of the reservation's pages back, and what it maps there from a
   file is its own (the alias pool, a GPU buffer guest memory moved into: mem_migrate), so anything else is another
   owner's, mapped over guest memory at an address of its own choosing. 0 when there is none; -1 without NCE's
   reservation (elsewhere the system placed it, where no other owner picks a fixed address), or where the system does
   not say (errno) */
int mem_foreign(char* out, size_t size);
/* 0 when the host tracks the writes to guest memory (plat_ww_scan), -1 when it can't: a scan, reported to cb, of the
   first page the tracking covers. Under NCE that is the code region's base at the guest's own addresses, as g_mem is
   0 there, below the tracked range */
int mem_ww_probe(void (*cb)(u8* p, u64 size));
/* NCE's reservation at the guest's own addresses (mem.c says why), the layout moved up by from or more: 1, or 0 with
   the reason logged. POSIX only */
int mem_reserve_identity(u64 from);
/* every region of the layout, and AS_SIZE, by more: the guest's addresses start that far up (NCE on Android) */
void mem_layout_move(u64 by);
/* how far mem_layout_move moved the layout, 0 when it stays at the console's addresses */
u64 mem_moved(void);
void mem_init(void);
/* the guest's pages in unlinked files of 1 GiB in dir (plat_vm_files), before the game commits any: 0, or -1 with
   errno (EBUSY once the game has memory, ENOTSUP under NCE) */
int mem_files_on(const char* dir);
/* whether the disk of dir has need bytes free for those files: 0, or -1; out says the free space and the need, or why
   the free space could not be read */
int mem_files_room(const char* dir, u64 need, char* out, size_t size);
int mem_map(u64 addr, u64 size, u32 state, u32 perm); /* 0, MEM_BADSTATE when it isn't free, MEM_NOMEM */
int mem_unmap(u64 addr, u64 size);
/* Physical memory in the alias region, and the heap, under the memory lock against one combined budget in bytes.
   0 or a MEM_ value. A heap change that fails leaves the heap as it was */
int mem_map_physical(u64 addr, u64 size, u64 budget);
int mem_unmap_physical(u64 addr, u64 size);
int mem_heap_set(u64 size, u64 budget);
/* maps m's view at a free base it fills in, MEM_LIMIT when no code space is left. With m->base given, the view goes
   there or nowhere: MEM_LIMIT when that range, or a guard page around it, is not free code space */
int mem_map_code(MemCodeMap* m);
/* [lo, hi) is kept for the views whose base their caller names (ldr:ro's NROs with code made for a fixed address):
   a view that names none is placed outside it. lo == hi: nothing kept */
void mem_code_slots(u64 lo, u64 hi);
int mem_unmap_code(const MemCodeMap* m);
void mem_query(u64 addr, MemBlock* out);
/* the bytes of [addr, addr + size) still mapped, up to the first free or inaccessible page: what a GPU mapping older
   than the guest's frees may read (gpu.c's copy_runs). All of them before mem_init, with no block list */
u64 mem_mapped_run(u64 addr, u64 size);
/* monotonic unmap/decommit generation of guest memory (mem_mapped_run cache validation) */
u64 mem_unmap_gen(void);
/* lock-free fast probe: returns cached mapped length >= min_size clamped to max_size without lock when available */
u64 mem_mapped_run_max(u64 addr, u64 min_size, u64 max_size);
/* [addr, addr + size) mapped through (size 0: nothing to check), as the console's kernel finds when it reads or writes
   at a game's pointer: its user access fails on a free page, and the SVC answers InvalidCurrentMemory or InvalidPointer
   where a host access would end the process. The permission isn't checked: mem_mapped_run's runs are cached per thread,
   which keeps it cheap for the synchronization SVCs */
int mem_user_mapped(u64 addr, u64 size);
/* the console's copy of a string at a game's pointer into dst, cap bytes at most, up to its NUL: its length with the
   NUL, 0 when cap bytes hold none, -1 when a page before its NUL is not mapped (InvalidPointer) */
int mem_user_string(char* dst, u64 addr, u64 cap);
/* fn(a, size) when the host pages under guest memory [a, a + size) are replaced or go, under mem.c's lock */
void mem_set_pages_replaced(void (*fn)(u64 a, u64 size));
/* Guest memory a GPU reads in place from a buffer of its own (gpu/vk/uma.c, where the driver can't import host memory,
   as on Android): [a, a + size), in whole host pages, moves to the pages of fd, a buffer that large, with its bytes,
   pages another buffer had included; mem_unmigrate moves the parts of [a, a + size) still in one back to the
   reservation's own pages with their bytes. Free pages in [a, a + size) stay as they are, inaccessible, and fd's pages
   at their offsets unused (mem_movable_holes): each run of data moves to fd at its offset from a. Unmapping or decommitting moved pages, or moving them into the pool, puts
   other pages there; the moves themselves don't call the hook above, as the caller holds the buffer. Pool pages it
   moves are given back to the pool. 0, MEM_BADSTATE (not all of it is what mem_movable_holes says), or MEM_NOMEM when the
   host can't share them. view is a mapping of fd's pages in the process (a memfd's), or NULL: own.c reads the CPU's
   bytes of a trapped page through it (mem_ext_read), which the buffer keeps mapped while a run of its pages is:
   a mem_unmigrate that answers MEM_NOMEM leaves some there. *moved (or NULL) is the bytes it moved all the same */
/* a part of a GPU buffer's pages for [a, a + size) (mem_region_parts): size bytes of the pool's memfd from pool - 1,
   pages another address maps too that stay where they are, or (pool 0) fd's own at their offset from a. A buffer
   made of them (a list udmabuf) has the guest's pages of [a, a + size) side by side, once mem_migrate with the same
   parts moved the rest */
typedef struct {
    u64 size, pool;
} MemRegionPart;
int mem_migrate(u64 a, u64 size, int fd, u8* view, const MemRegionPart* parts, u32 nparts);
int mem_unmigrate(u64 a, u64 size, u64* moved);
/* whether [a, a + size) is all the guest's data, in whole host pages, on the reservation's own pages or on pool pages
   that no other address maps (not a view's or its source's, not shared memory's, not those a service maps outside
   the reservation), and not the renderer's placed windows below: what mem_migrate moves */
int mem_movable(u64 a, u64 size);
/* what mem_migrate moves: as mem_movable, with free pages allowed between the data, *holes (or NULL) set when there
   are some. pool: pool pages that another address maps too are allowed, kept where they are (mem_region_parts). 0
   where there is nothing to have, or a block that is neither data nor free (code, I/O, TLS) */
int mem_movable_holes(u64 a, u64 size, int pool, int* holes);
/* the parts of [a, a + size) as mem_movable_holes with pool takes them, in order, up to max: 0, MEM_BADSTATE when it
   doesn't, MEM_NOMEM past max (with *n the count). The pool's parts are good while no change of the guest's mappings
   comes between: mem_migrate checks them again */
int mem_region_parts(u64 a, u64 size, MemRegionPart* parts, u32 max, u32* n);
/* The renderer's GPU memory under the heap and physical memory (gpu/vk/uma.c, VK_EXT_map_memory_placed), a window of
   MEM_PLACED bytes at a time, mapped at its guest address. Each call takes a range within one window, under mem.c's
   lock and the renderer's: commit makes it readable and writable and zero, 0, or -1 when the window isn't the
   renderer's (host pages then); decommit makes it inaccessible, 1, or 0 when it isn't the renderer's; held tells
   whether a page of [a, a + size), any windows, is the renderer's. Its pages are never moved into the alias pool nor
   into a GPU's buffer (mem_migrate), a window with pages in one is never the renderer's, and the GPU's results over
   them aren't trapped: a view of them (MapMemory's, code memory's) is view(dst, src, size), the same pages mapped at
   free dst again, 0, or -1 when it can't be (a copy then) */
#define MEM_PLACED (2ull << 20)
typedef struct {
    int (*commit)(u64 a, u64 size);
    int (*decommit)(u64 a, u64 size);
    int (*held)(u64 a, u64 size);
    int (*view)(u64 dst, u64 src, u64 size);
} MemPlaced;
void mem_set_placed(const MemPlaced* p);
int mem_set_state(u64 addr, u64 size, u32 state, u32 perm);
int mem_set_attr(u64 addr, u64 size, u32 mask, u32 attr);
/* Called with no memory lock held after a mapping change that can make compiled guest code stale: an unmap, a state
   or permission change, an alias written back. The runtime sets it (runtime/guest_jit.c's jit_code_invalidate); NULL
   until then */
void mem_set_code_invalidate(void (*fn)(u64 addr, u64 size));
u64 mem_find_free(u64 lo, u64 hi, u64 size, u64 align);
u64 kmem_alloc(u64 size, u32 state, u32 perm); /* in the kernel region */

/* Views: a second mapping of mapped memory (MapMemory, code memory's owner and slave). With the alias pool the view
   and its source are the same pages: mem_alias_begin moves the source into the pool, mem_alias_end back into the
   reservation's own memory once no view of it is left. Without the pool (Windows, or a host without memfd) begin and
   end do nothing, a view is a copy, and mem_alias_unmap copies it back into back (0: not at all). 0 or a MEM_ value */
int mem_alias_begin(u64 src, u64 size);
int mem_alias_map(u64 dst, u64 src, u64 size, u32 state, u32 perm);
int mem_alias_unmap(u64 dst, u64 size, u64 back);
void mem_alias_end(u64 src, u64 size);
/* whether a view shares its source's pages: the alias pool is on (a view is a copy without it) */
int mem_pool_active(void);
/* Pages with two addresses (a view and its source, shared memory mapped twice, on a host with the pool): fn(user, at,
   n) for each other guest range [at, at + n) that maps the pool pages behind [a, a + size), under the memory lock
   (fn takes no lock of mem.c's). Nothing for a range no other address maps, and no lock for one whose 4 MiB grains
   no such page is on. mem_alias_any: whether any page may have two addresses now, without the lock. mem_alias_clear:
   whether no page of [a, a + size) has another address now, without the lock (0 where one may) */
void mem_alias_peers(u64 a, u64 size, void (*fn)(void* user, u64 at, u64 n), void* user);
int mem_alias_any(void);
int mem_alias_clear(u64 a, u64 size);
/* Pool pages of their own (shared memory): size bytes mapped outside the reservation at the pointer returned, with
   their pool offset in off; NULL without a pool or when it is full */
u8* mem_pool_host(u64 size, u64* off);
void mem_pool_host_free(u8* p, u64 off, u64 size);
/* those pages at free guest pages, as mem_map maps; mem_unmap unmaps them */
int mem_map_pool(u64 addr, u64 off, u64 size, u32 state, u32 perm);
/* unmaps the range only when it is in state with the pages from off: 0, or MEM_BADSTATE with nothing changed */
int mem_unmap_pool(u64 addr, u64 off, u64 size, u32 state);
u64 mem_pool_used(void); /* bytes of the pool handed out */
/* [a, a + size), whole pages, made pool pages mapped there only, ready to be trapped (memory/own.c): the parts that
   aren't pool pages moved there, each part frozen meanwhile. 0 with the range's runs of pool pages in runs (*n of
   them, at most max), or -1 (unmapped or code memory, pages mapped elsewhere too, or more runs than max: then *n is
   above max, the count of the runs, which a call with room for them all gets). Without the
   pool (Windows, whose traps land in place) the range stays the reservation's own pages, which nothing else maps
   there: one run, whose pool offset is its address. The caller holds the renderer's lock */
typedef struct {
    u64 addr, size, pool; /* guest pages [addr, addr + size) are pool pages from pool on */
} MemPoolRun;
int mem_own_prepare(u64 a, u64 size, MemPoolRun* runs, u32 max, u32* n);
/* [a, a + size), whole pages, all a GPU's buffer's (mem_migrate) with a view of its pages, to be trapped where they are
   (own_watch_in_place): a dma-buf of them keeps them, and a move into the pool would leave it the old ones. 0 with
   the runs, each with its view's address as its "pool offset", or -1 */
int mem_ext_runs(u64 a, u64 size, MemPoolRun* runs, u32 max, u32* n);
/* the bytes of [a, a + size) through the view of the buffer whose pages are there (mem_migrate), under mem.c's lock,
   which the view outlives: 0, or -1 when a run of such pages with a view doesn't hold them all */
int mem_ext_read(u64 a, void* dst, u64 size);
/* 1 when [a, a + size) is all the pages of one GPU's buffer side by side, view (mem_migrate's) mapping a's byte: a
   region whose import is dead keeps those of its pages that nothing replaced (uma.c's imp_let_go) */
int mem_ext_is(u64 a, u64 size, const u8* view);
/* 1 when this thread holds mem.c's lock: the renderer's watch of owed bytes again (vk_rt_watch_owed) waits for a
   later vk_unlock, as mem_own_prepare would take the lock again */
int mem_lock_held(void);
/* the pool offset of guest address a: 0, or -1 when a isn't pool memory */
int mem_pool_offset(u64 a, u64* off);
/* the bytes from a, up to max, that are pool pages in order from *off (mem_pool_offset's): 0 when a's aren't */
u64 mem_pool_run(u64 a, u64 max, u64* off);
/* whether any page of [a, a + size) is pool memory, which can be written where the reservation's write tracking
   doesn't look: through the pool's file, or a service's mapping of it outside the reservation (mem_pool_host) */
int mem_pool_any(u64 a, u64 size);

/* ---- save states (runtime/state.c), with the game paused and nothing of the GPU's left in guest memory */
/* The pool's pages in use, in offset order: a run a service maps outside the reservation (a shared memory's pages,
   mem_pool_host) has host set, and the rest is cut at its ends, so each span is one or the other */
typedef struct {
    u64 off, size;
    int host;
} MemSpan;
/* the blocks (mem_query's) and the spans into out, max at most: how many there are */
u32 mem_blocks(MemBlock* out, u32 max);
u32 mem_spans(MemSpan* out, u32 max);
int mem_pool_read(u64 off, void* dst, u64 size); /* 0, or -1 */
/* A load's new address space, from a state's blocks and spans. mem_restore_begin takes the renderer's lock and the
   memory lock, lets go of what the GPU holds, and unmaps every block but the modules' code (MS_CODE, which a state
   keeps as the game loaded it) and every span but the services' host views (a load reconciles those with their
   shared memories itself, mem_pool_host and mem_pool_host_free, before it begins). Then mem_restore_alloc places
   each of the state's other spans anew (its offset, or ~0 when the pool is full), mem_restore_write fills them,
   mem_restore_blocks makes the block list the state's (its pool offsets already this run's, its MS_CODE blocks those
   mapped now) and maps and commits it, the caller writes the other blocks' bytes at GP, and mem_restore_end sets the
   heap's and physical memory's sizes, lets go of the locks and tells the JIT and the renderer every block changed.
   Every call but mem_restore_end returns 0, or -1 with nothing more to do but mem_restore_end */
int mem_restore_begin(void);
u64 mem_restore_alloc(u64 size);
int mem_restore_write(u64 off, const void* p, u64 size);
int mem_restore_blocks(const MemBlock* blk, u32 n);
void mem_restore_end(u64 heap_size, u64 phys_mapped);
/* before any of that, while the game runs: whether blk (n of them) is a block list mem_restore_blocks takes, one that
   covers the address space in order with the code mapped now. 0, or -1 */
int mem_restore_check(const MemBlock* blk, u32 n);

extern MemLayout g_layout;
extern u8* g_mem;
/* changed under the memory lock, read with __atomic loads without it */
extern _Atomic u64 g_heap_size, g_phys_mapped;
extern u64 g_heap_max; /* the heap's cap in bytes, 0 for none */
/* the alias pool's size in bytes, read by mem_init; a test lowers it after to fill the pool */
extern u64 g_pool_size;
/* charged once, before guest threads start */
extern u64 g_code_memory, g_main_stack_size;

/* Guest memory is byte-addressed and little-endian whatever the host's order (common/utilities/endian.h), so these
   go through memcpy and convert: a value read from or written to guest memory as a number goes through them or
   endian.h's snx_ld_le32 and kin, never a plain load or a cast pointer (docs/hosts/ppc64.md#big-endian-hosts) */
static inline u16 gr16(u64 a) { return snx_ld_le16(GP(a)); }
static inline u32 gr32(u64 a) { return snx_ld_le32(GP(a)); }
static inline u64 gr64(u64 a) { return snx_ld_le64(GP(a)); }
static inline void gw16(u64 a, u16 v) { snx_st_le16(GP(a), v); }
static inline void gw32(u64 a, u32 v) { snx_st_le32(GP(a), v); }
static inline void gw64(u64 a, u64 v) { snx_st_le64(GP(a), v); }
#endif

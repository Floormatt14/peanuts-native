// Horizon kernel system calls (triggered by the SDK runtime once the SDK is loaded). Only what the P1 boot chain needs is implemented: memory layout + heap + query + debug output + timing.
// Register convention: inputs w1.. / outputs w0=Result, x1=value (GetInfo / SetHeapSize), consistent with the public Horizon ABI.
#include "dm.h"
#include "seal_end.h"
#include <sys/mman.h>
#include "plat/plat_guestmap.h"
#include <errno.h>
#include <unistd.h>
#include <unistd.h>
#include <sched.h>
#include <time.h>
#include <stdatomic.h>
#include <sys/uio.h>
#if defined(__APPLE__)
#include <mach/mach.h>
#endif

// Reserve one whole block of guest address space, partitioned the Horizon way (address values are the real addresses returned by the host's mmap).
// It only takes address space, not memory.
// Size 5 GB: the game needs the first 1 GB (alias region, stacks) + one whole heap block (application memory pool of 3285 MiB, see APP_POOL below),
// about 4.2 GB in total; on iOS without the "extended virtual addressing" entitlement a single reservation can be at most 6 GB
// (read on a real device: 6 GB succeeds, 7 GB fails), so it cannot be made any wider --
// with an 8 GB reservation, builds from developer accounts that cannot sign that entitlement (free accounts) would exit at this step.
#define RESERVE DM_GAME_MEM_RESERVE   // SMBW: the heap needs only 1.47 GB, so the block stays at 5 GB (the total proven on a real device; a single 6 GB block can be reserved, but Metal etc. still need address space)
static uint8_t *g_as;              // ASLR region base = the whole block
static size_t g_reserve;           // its size: RESERVE, or more with a DM_ALIAS_SIZE alias region
static uint8_t *g_heap; static _Atomic size_t g_heap_cur; static size_t g_heap_cap;
// The address range lies entirely within the currently opened (readable and writable) part of the guest heap: such reads need no kernel trap to check, memcpy directly (used where guest memory is read every tick, such as diag.c tk_rd)
int dm_guest_heap_readable(uint64_t a, size_t n) { uint64_t b = (uint64_t)(uintptr_t)g_heap; size_t cur = g_heap_cur; return g_heap && a >= b && n <= cur && a - b <= cur - n; }
// The opened heap span for callers that address guest memory by region (hle_cheats.c region 1, like dmnt's heap extents): the
// reservation's base (guest address) and the length the game has actually opened with SetHeapSize right now, which grows and
// shrinks with it; both 0 until the game's first SetHeapSize. There is no lock: the caller uses the pair only to bounds-check and
// restarts the check on each access, so a concurrent resize can at worst give it an answer about the span a moment ago
void dm_guest_heap_range(uint64_t *base, size_t *open_len) {
    if (base) *base = (uint64_t)(uintptr_t)g_heap;
    if (open_len) *open_len = g_heap ? atomic_load(&g_heap_cur) : 0;
}
static uint8_t *g_alias; static size_t g_alias_cap;
static _Atomic uint64_t *g_alias_bits;   // alias region page bitmap (alias_pages)
static uint64_t *g_alias_exposed;   // one bit per host page ever opened; protected by g_map_lock
static uint8_t *g_stack; static size_t g_stack_cap;
// The address lies in the guest address block (every guest thread stack is here: the game's own heap or the stack region); the big-stack entry (hle_bigstack.c) uses it to decide whether to switch stacks
int dm_guest_as_contains(uintptr_t a) { uintptr_t b = (uintptr_t)g_as; return g_as && a >= b && a - b < g_reserve; }

// Guest RAM the graphics layer may back with GPU memory (dm/gfx/vk_android, placed Vulkan memory at the guest addresses): the regions whose pages are opened and given back here,
// each page range before it is opened, and the give-back (1 = done there). No-ops on the Apple builds
__attribute__((weak)) void dm_gfx_guest_region(void *base, size_t size, const char *name) { (void)base; (void)size; (void)name; }
__attribute__((weak)) void dm_gfx_guest_open(void *lo, size_t n) { (void)lo; (void)n; }
__attribute__((weak)) int dm_gfx_guest_release(uintptr_t lo, uintptr_t hi) { (void)lo; (void)hi; return 0; }
static void *alias_windows_thread(void *arg);
static void *regions_thread(void *arg);
static void mem_init_once(void) {
    size_t pg = (size_t)getpagesize();
    if (RESERVE < 0x10000000 || DM_GAME_MEM_ALIAS > RESERVE - 0x10000000 ||
        DM_GAME_MEM_STACK > RESERVE - 0x10000000 - DM_GAME_MEM_ALIAS ||
        ((RESERVE | DM_GAME_MEM_ALIAS | DM_GAME_MEM_STACK) & (pg - 1)))
        die("guest address-space profile has invalid native boundaries");
    // DM_ALIAS_SIZE=<bytes>: an alias region of that size instead of the profile's, the heap and stacks as they are; the block grows with it. A Switch-sized one (64 GB) holds what
    // a game reserves unchanged, for measuring its address regions on the Mac (the NSP script's heap check); an iPhone has no room for more than the profile's
    size_t alias = DM_GAME_MEM_ALIAS; const char *as = getenv("DM_ALIAS_SIZE");
    if (as && *as) { alias = (size_t)strtoull(as, NULL, 0); if (alias < 0x10000000 || (alias & (pg - 1))) die("DM_ALIAS_SIZE %s: at least 256 MB, in whole host pages", as); }
    g_reserve = RESERVE - DM_GAME_MEM_ALIAS + alias;
    // On Android at a fixed address on a 64 GiB boundary, at least 2 MiB-aligned, so the regions start where placed Vulkan memory can be mapped (plat_android.c, dm/gfx/vk_android)
    g_as = plat_mem_reserve(g_reserve);
    if (!g_as) die("reserve guest AS (%#llx bytes, errno %d)", (unsigned long long)g_reserve, errno);
    // Fixed partition (all inside the reserved block): alias 2.875 GB, stack 256 MB, heap the remaining 1.625 GB.
    // In newer SDKs the AddressRegionManager always takes 0x3fe00000 (~1 GB) at the start of the alias region as its node area (sdk 0x134728) before handing out regions; with a 512 MB alias region the very first AllocateAddressRegion fails (0x1803).
    // SMBW also defines a 1792000 KB (1.75 GB) VirtualAddressMemory in HeapDef (System/HeapSize): it is subtracted from the memory pool before the heap is opened (SetHeapSize asks for only 0x5be00000),
    //   and resource loading then MapPhysicalMemory's into the alias region after the node area on demand. With a 1.25 GB alias region only about 256 MB was left there, and 3 MB-class layout archives (WipeCourseIn / WipeWarp)
    //   got no address, were skipped, and crashed on a null pointer when used (main +0x373e04). So alias = node area + 1.75 GB + slack; the heap needs only 1.47 GB, and 2.625 GB is plenty.
    // The alias and stack sizes come from the game profile (mem_alias / mem_stack), the heap takes the rest; Mario: alias 0xB8000000, stack 0x10000000 → stack at +0xC8000000, heap at +0xD8000000
    g_alias = g_as + 0x10000000; g_alias_cap = alias;
    g_stack = g_alias + g_alias_cap; g_stack_cap = DM_GAME_MEM_STACK;
    g_heap  = g_stack + g_stack_cap; g_heap_cap  = g_reserve - (size_t)(g_heap - g_as);
    if (!(g_alias_bits = calloc((g_alias_cap >> 18) + 1, sizeof *g_alias_bits))) die("alias region page bitmap calloc");
    if (!(g_alias_exposed = calloc(g_alias_cap / pg / 64 + 1, sizeof *g_alias_exposed))) die("alias exposure bitmap calloc");
    LOG("guest AS %p +%#llx  heap %p alias %p stack %p", g_as, (unsigned long long)g_reserve, g_heap, g_alias, g_stack);
    dm_gfx_guest_region(g_heap, g_heap_cap, "heap"); dm_gfx_guest_region(g_alias, g_alias_cap, "alias");
    const char *aw = getenv("DM_ALIAS_WINDOWS");
    if (aw && atoi(aw) > 0) { pthread_t th; if (!pthread_create(&th, NULL, alias_windows_thread, (void *)(uintptr_t)atoi(aw))) pthread_detach(th); }
    const char *rf = getenv("DM_REGIONS");
    if (rf && *rf) { pthread_t th; if (!pthread_create(&th, NULL, regions_thread, (void *)rf)) pthread_detach(th); }
}
static void mem_init(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, mem_init_once);
}

// Application memory pool = the 3285 MB the Switch (4 GB model) gives applications. At startup (main+0x1b66160) the game sets the whole total reported by QueryMemoryInfo as the heap, retrying with 2 MB less on failure,
// and hands the whole block to its own StandardAllocator (main+0x32137a0) -- so heap size = pool − image footprint, it has only as much as the host reports.
// Previously 3 GB was reported here and SetHeapSize never failed: the heap was about 150 MB smaller than on the real device, at the run entry peak the main heap had only about 18 MB left, and under high local load a timing shift made a 128 KB request return null,
// which the guest writes to without a null check (CRASH main+0x1b36138, re-verified after merge with inv_tap).
#define APP_POOL DM_GAME_APP_POOL   // game profile app_pool (Mario 0xCD500000)
// The total GetInfo TotalMemorySize / TotalNonSystemMemorySize report: the pool, or a smaller value where the profile's low_ram_app_pool_mb applies (Android, its low-RAM
// keys, vka_lowram.h) or DM_APP_POOL_MB=<MiB> is set (a test value, any device). The SDK sizes its cache of freed pages from the total it reads at startup, so a smaller
// total keeps that cache small. Only the report changes: SetHeapSize and the map limit keep the pool, so no map is refused below it, and used memory is reported as is.
// A memory read whose used memory comes within 64 MiB of the reported total lifts it to the pool for the session (one line). hle_nvn.c's sparse-pool rule keeps app_pool
#if defined(__ANDROID__)   // the Vulkan replay's (vka_tex.c), when it is linked in
__attribute__((weak)) int vka_low_ram_app_pool_mb(void);
#define LOW_RAM_APP_POOL_MB() (&vka_low_ram_app_pool_mb ? vka_low_ram_app_pool_mb() : 0)
#else   // Mach-O has no undefined weak reference without -U at link time: the Mac host and the unit tests report the pool
#define LOW_RAM_APP_POOL_MB() 0
#endif
#ifndef DM_GAME_LOW_RAM_APP_POOL_MB   // a hand-written test profile
#define DM_GAME_LOW_RAM_APP_POOL_MB 0
#endif
#define REP_LIFT_MARGIN (UINT64_C(64) << 20)
static _Atomic uint64_t g_rep_total;   // 0 until the first read
static uint64_t reported_total(void) {
    uint64_t t = atomic_load(&g_rep_total);
    if (t) return t;
    const char *e = getenv("DM_APP_POOL_MB"); long long mb = e && *e ? atoll(e) : 0;
    int lr = mb > 0 ? 0 : LOW_RAM_APP_POOL_MB();
    uint64_t low = mb > 0 ? (uint64_t)mb << 20 : (uint64_t)lr << 20, exp = 0;
    t = low && low < APP_POOL ? low : APP_POOL;
    if (atomic_compare_exchange_strong(&g_rep_total, &exp, t) && (mb > 0 || DM_GAME_LOW_RAM_APP_POOL_MB))   // a profile without the key and no switch: no line
        LOG("[mem] reported total %.2f GB, application pool %.2f GB (%s)", t / 1073741824.0, APP_POOL / 1073741824.0,
            mb > 0 ? "DM_APP_POOL_MB" : lr > 0 ? "the profile's low_ram_app_pool_mb: the low-RAM keys apply" : "the low-RAM keys do not apply");
    return atomic_load(&g_rep_total);
}
static size_t image_bytes(void) { size_t n = 0; for (int i = 0; i < g_nmod; i++) if (!g_mod[i].nro) n += g_mod[i].size;   // an NRO lives in memory the game allocated (its image and bss buffers)
    return (n + 0x1fffff) & ~(size_t)0x1fffff; }
// Giant bss (modules with the patch area before the base, patch_nso.py FAR): the image bytes beyond the file part. Used memory was reported as "heap + 64 MB", where the 64 MB covers ordinary modules' code and data (Mario's two modules are about 74 MB together,
// and the heap it opens = pool − 64 MB − 1.75 GB virtual address memory − 1 MB = 0x5be00000, as on hardware); Metroid Dread's main has about 1.8 GB of bss, the engine's static heap, which the Switch counts as used;
// without it the game asks for pool − 64 MB = 3.15 GB of heap
// Like image_bytes, exclude NROs: their buffers already belong to the game's heap. Counting every offline-mapped NRO's bss made FFX/X-2's used memory exceed its pool before any LoadModule.
static size_t big_bss_bytes(void) { size_t n = 0; for (int i = 0; i < g_nmod; i++) if (!g_mod[i].nro && g_mod[i].patch_off < 0) n += g_mod[i].size - g_mod[i].back_len - g_mod[i].file_image_len; return n; }

// For memory accounting (memstat.m): the range of the whole guest address space block (base = NULL when not initialized)
void svc_guest_range(uint8_t **base, size_t *size) { *base = g_as; *size = g_reserve; }

enum { I_CoreMask=0, I_PriorityMask=1, I_AliasAddr=2, I_AliasSize=3, I_HeapAddr=4, I_HeapSize=5,
       I_TotalMem=6, I_UsedMem=7, I_DebuggerAttached=8, I_ResourceLimit=9, I_IdleTick=10, I_RandomEntropy=11,
       I_AslrAddr=12, I_AslrSize=13, I_StackAddr=14, I_StackSize=15, I_SysResTotal=16, I_SysResUsed=17,
       I_ProgramId=18, I_InitProcIdRange=19, I_UserExcAddr=20, I_TotalNonSys=21, I_UsedNonSys=22, I_IsApplication=23, I_FreeThreadCount=24,
       I_ThreadTickCount=25, I_IsSvcPermitted=26, I_IoRegionHint=27, I_AliasExtraSize=28,
       I_RemoteAddr=29, I_RemoteSize=30, I_RemoteUsage0=31, I_RemoteUsage1=32, I_PageSize=33 };

static uint8_t g_seen[256];

// Stack destinations and their borrowed sources. Physical alias commits live in
// g_alias_bits. One lock covers memory validation, protections, copying, budgets
// and publication; QueryMemory and used-memory queries take the same snapshot.
// g_map_lock is held over a whole lookup + check + change (and over QueryMemory's reads): map_find's index is only valid under it, since map_del moves the last entry into the freed slot.
// The lock used to cover only the add and the delete, so two threads unmapping at once (stacks of exiting threads) could delete through a stale index and drop another live mapping
#define MAX_MAP 4096
static struct { uint64_t base, size, src; uint32_t state; uint8_t alias; } g_map[MAX_MAP];
static int g_nmap;
static pthread_mutex_t g_map_lock = PTHREAD_MUTEX_INITIALIZER;
// A hole-free read / write of guest heap bytes for the cheat VM (hle_cheats.c): under g_map_lock no concurrent SetHeapSize
// can mprotect the span away between the bounds check and the copy (both hold this same lock), so a live heap address cannot
// turn into a fault while the cheat VM touches it. Both return 0 when every byte was inside the currently opened (readable
// and writable) span, 1 otherwise. The address is the guest heap address the cheat VM computed (heap base + rel + offset register)
int dm_guest_heap_write(uint64_t addr, const void *src, size_t len) {
    pthread_mutex_lock(&g_map_lock);
    int out = !dm_guest_heap_readable(addr, len);
    if (!out) { dm_guest_write_prepare((void *)(uintptr_t)addr, len); memcpy((void *)(uintptr_t)addr, src, len); }
    pthread_mutex_unlock(&g_map_lock);
    return out;
}
int dm_guest_heap_read(uint64_t addr, void *out, size_t len) {
    pthread_mutex_lock(&g_map_lock);
    int bad = !dm_guest_heap_readable(addr, len);
    if (!bad) memcpy(out, (void *)(uintptr_t)addr, len);
    pthread_mutex_unlock(&g_map_lock);
    return bad;
}
static int map_find(uint64_t a, uint64_t n) {       // returns a 1-based index, 0 = no overlap; caller holds g_map_lock
    for (int i = 0; i < g_nmap; i++) if (a < g_map[i].base + g_map[i].size && g_map[i].base < a + n) return i + 1;
    return 0;
}
static void map_add(uint64_t b, uint64_t n, uint64_t src, uint32_t st, int alias) {   // caller holds g_map_lock
    if (g_nmap >= MAX_MAP) die("mapping table full");
    g_map[g_nmap++] = (typeof(g_map[0])){b, n, src, st, (uint8_t)alias};
}
static void map_del(int i) { g_map[i] = g_map[--g_nmap]; }   // caller holds g_map_lock
// 1 when a live alias of this host already maps exactly this request: [dst, dst + size) lies inside one of its aliases at the same offset from
// its source, so the bytes there are already the source's own. This is what a host whose pages are bigger than Horizon's needs: it cannot place a
// 4 KiB request of its own next to one already placed (the kernel maps whole pages), and a code mod maps contiguous 4 KiB groups, so the second,
// third and fourth group of every page would otherwise be refused against the first one's alias. Caller holds g_map_lock.
static int alias_covers(uint64_t dst, uint64_t size, uint64_t src) {
    for (int i = 0; i < g_nmap; i++)
        if (g_map[i].state == 0x0B && g_map[i].alias == 1 && dst >= g_map[i].base && dst + size <= g_map[i].base + g_map[i].size
            && src >= g_map[i].src && dst - g_map[i].base == src - g_map[i].src) return 1;
    return 0;
}

// One bit per 4 KB page of the alias region (mapped = 1): Map sets bits, Unmap clears them; returns the number of pages whose state really changed (signed: positive for Map, negative for Unmap)
static int64_t alias_pages(uint64_t off, uint64_t n, int map) {
    int64_t ch = 0;
    for (uint64_t p = off >> 12, e = (off + n + 0xFFF) >> 12; p < e; ) {
        uint64_t sh = p & 63, k = 64 - sh < e - p ? 64 - sh : e - p, m = (k == 64 ? ~0ull : (1ull << k) - 1) << sh;
        uint64_t old = map ? atomic_fetch_or(&g_alias_bits[p >> 6], m) : atomic_fetch_and(&g_alias_bits[p >> 6], ~m);
        ch += __builtin_popcountll((map ? ~old : old) & m);
        p += k;
    }
    return map ? ch : -ch;
}
// Pages of the range not mapped yet (the bitmap is left alone)
static int64_t alias_unmapped(uint64_t off, uint64_t n) {
    int64_t c = 0;
    for (uint64_t p = off >> 12, e = (off + n + 0xFFF) >> 12; p < e; ) {
        uint64_t sh = p & 63, k = 64 - sh < e - p ? 64 - sh : e - p, m = (k == 64 ? ~0ull : (1ull << k) - 1) << sh;
        c += __builtin_popcountll(~atomic_load(&g_alias_bits[p >> 6]) & m);
        p += k;
    }
    return c;
}
static _Atomic int64_t g_alias_mapped;   // bytes mapped in the alias region (page bitmap)
// Readers of guest memory on the host's behalf that the guest names by address (the Vulkan replay's texture uploads from pool storage): a page the guest has not mapped
// is inaccessible here (PROT_NONE), so it is read as zeros instead. No lock: UnmapPhysicalMemory holds g_map_lock while vka_mem_release waits for GPU fences the replay thread
// completes, so a reader taking it could deadlock. The bitmap is read atomically, Unmap clears a range's bits before it releases the pages, and the copy itself goes through
// guest_copy, which reports a page that became inaccessible after the check instead of faulting on it (Mario Kart World 1.8.0 docked: SEGV_ACCERR in this memcpy on vk-replay)
static int guest_page_mapped(uintptr_t p) {   // p: a guest address (page aligned)
    uintptr_t al = (uintptr_t)g_alias, hp = (uintptr_t)g_heap;
    if (g_alias && p >= al && p - al < g_alias_cap) { uint64_t i = (p - al) >> 12; return (int)(atomic_load(&g_alias_bits[i >> 6]) >> (i & 63) & 1); }
    if (g_heap && p >= hp && p - hp < g_heap_cap) return p - hp < atomic_load(&g_heap_cur);
    return 1;
}
uint64_t dm_guest_unmapped(uintptr_t a, size_t n) {
    uint64_t c = 0; if (!n) return 0;
    for (uintptr_t p = a & ~(uintptr_t)0xFFF; p < a + n; p += 0x1000) c += !guest_page_mapped(p);
    return c;
}
// Copy n bytes of our own memory that may become inaccessible meanwhile: the bytes copied before the first inaccessible one (a system call reads them, so an inaccessible page
// is an error, not a signal). If the system refuses the call itself (a seccomp filter: not seen on Android), a plain copy, with a red line once
static size_t guest_copy(void *d, const void *s, size_t n) {
#if defined(__APPLE__)
    vm_size_t got = 0;
    if (vm_read_overwrite(mach_task_self(), (vm_address_t)s, n, (vm_address_t)d, &got) == KERN_SUCCESS) return got;
    // whole-range call: on failure, page by page to keep the readable prefix
    size_t k = 0;
    for (uintptr_t p = (uintptr_t)s, e = p + n; p < e; ) {
        uintptr_t q = (p & ~(uintptr_t)0xFFF) + 0x1000; if (q > e) q = e; got = 0;
        if (vm_read_overwrite(mach_task_self(), (vm_address_t)p, q - p, (vm_address_t)((uint8_t *)d + (p - (uintptr_t)s)), &got) != KERN_SUCCESS || got != q - p) break;
        k += q - p; p = q;
    }
    return k;
#else
    struct iovec l = {d, n}, r = {(void *)s, n};
    ssize_t got = process_vm_readv(getpid(), &l, 1, &r, 1, 0);
    if (got >= 0) return (size_t)got;
    if (errno == EFAULT) return 0;
    static _Atomic int nred; if (!atomic_fetch_add(&nred, 1)) LOG("[RED] process_vm_readv refused (errno %d): guest pages are copied without fault protection", errno);
    memcpy(d, s, n); return n;
#endif
}
uint64_t dm_guest_read_mapped(void *dst, uintptr_t a, size_t n) {
    uint64_t c = 0; uint8_t *d = dst;
    for (uintptr_t p = a; p < a + n; ) {
        uintptr_t e = (p & ~(uintptr_t)0xFFF) + 0x1000; if (e > a + n) e = a + n;
        if (!guest_page_mapped(p & ~(uintptr_t)0xFFF)) { memset(d + (p - a), 0, e - p); c++; p = e; continue; }
        while (e < a + n && guest_page_mapped(e)) e = e + 0x1000 < a + n ? e + 0x1000 : a + n;   // a run of mapped pages: one copy
        size_t got = guest_copy(d + (p - a), (const void *)p, e - p);
        if (got == e - p) { p = e; continue; }
        // unmapped during the copy: the readable prefix stays, the page it stopped in reads as zeros, and the rest of the run is looked at again
        uintptr_t f = ((p + got) & ~(uintptr_t)0xFFF) + 0x1000; if (f > a + n) f = a + n;
        memset(d + (p + got - a), 0, f - (p + got)); c++; p = f;
    }
    return c;
}

// Word-at-a-time boundaries of the bitmap run containing p (guest page index).
static uint64_t alias_mask(unsigned n) { return n == 64 ? UINT64_MAX : (UINT64_C(1) << n) - 1; }
static uint64_t alias_run_end(uint64_t p, uint64_t end, int mapped) {
    for (uint64_t first = p + 1; first < end;) {
        unsigned shift = first & 63, n = (unsigned)(end - first < 64 - shift ? end - first : 64 - shift);
        uint64_t bits = atomic_load(&g_alias_bits[first >> 6]);
        uint64_t different = (mapped ? ~bits : bits) & (alias_mask(n) << shift);
        if (different) return (first & ~UINT64_C(63)) + __builtin_ctzll(different);
        first += n;
    }
    return end;
}
static void alias_query(uint64_t addr, uint64_t *base, uint64_t *size, int *mapped) {
    uint64_t p = (addr - (uintptr_t)g_alias) >> 12, lo = p;
    *mapped = (atomic_load(&g_alias_bits[p >> 6]) >> (p & 63)) & 1;
    while (lo) {
        uint64_t first = (lo - 1) & ~UINT64_C(63);
        uint64_t bits = atomic_load(&g_alias_bits[first >> 6]);
        uint64_t different = (*mapped ? ~bits : bits) & alias_mask((unsigned)(lo - first));
        if (different) { lo = first + 64 - __builtin_clzll(different); break; }
        lo = first;
    }
    uint64_t hi = alias_run_end(p, g_alias_cap >> 12, *mapped);
    *base = (uintptr_t)g_alias + (lo << 12); *size = (hi - lo) << 12;
}
// Give guest memory back to the system: a fresh inaccessible mapping over [lo, hi), whole host pages. mprotect(PROT_NONE) alone keeps every page resident and dirty, only
// out of phys_footprint, and madvise(MADV_FREE) does nothing to pages that are not writable, though it returns 0 (1 GiB on the Mac: 1,024 MiB still resident and dirty; this: 0).
// A memory pool's no-copy buffer over the range keeps the old pages for the GPU work still using it until the buffer goes. Returns 1 when the range now holds zero pages;
// on failure the range is only inaccessible, with its old bytes
// A memory call on guest memory failed with ENOMEM: on Linux that is also the answer when the change would take the process past vm.max_map_count, so the count goes to
// the log before the caller stops (a diagnostic: docs/reference/memory.md, write tracking fills the process's memory maps)
static void maps_red(const char *what, uintptr_t a, size_t n, int err) {
    if (err != ENOMEM) return;
    int mx = 0, c = plat_maps_count(&mx);
    if (c >= 0) LOG("[RED] %s %#lx+%#zx: ENOMEM with %d memory maps in the process (vm.max_map_count %d)%s", what, (unsigned long)a, n, c, mx,
                    c >= mx - 64 ? ": at the limit, a change that splits a mapping fails" : "");
}
static int guest_release(uintptr_t lo, uintptr_t hi) {
    if (dm_gfx_guest_release(lo, hi)) return 1;
    // The block's flags and name (plat_guestmap.h): it merges with its neighbours again (without MAP_NORESERVE it stayed a mapping of its own for the process's life)
    if (mmap((void *)lo, hi - lo, PROT_NONE, PLAT_GUEST_MAP | MAP_FIXED, -1, 0) != MAP_FAILED) { plat_mem_name_guest((void *)lo, hi - lo); return 1; }
    int err = errno;
    static _Atomic int nred; if (atomic_fetch_add(&nred, 1) < 8) LOG("[RED] guest memory %#lx+%#lx not given back (errno %d): it stays resident", (unsigned long)lo, (unsigned long)(hi - lo), err);
    maps_red("guest_release mmap", lo, hi - lo, err);
    if (mprotect((void *)lo, hi - lo, PROT_NONE)) { err = errno; maps_red("guest_release mprotect", lo, hi - lo, err); die("guest_release mprotect %#lx+%#lx errno=%d", (unsigned long)lo, (unsigned long)(hi - lo), err); }
    return 0;
}
// Initialize holes using the OLD commit bitmap. Fresh anonymous host pages stay
// lazy; after any exposure, even an untouched 4 KiB sibling may hold stale bytes.
static void alias_initialize(uint64_t off, size_t size) {
    size_t pg = (size_t)getpagesize(), ratio = pg >> 12;
    uint64_t end = (off + size) >> 12;
    for (uint64_t p = off >> 12; p < end;) {
        int mapped = (atomic_load(&g_alias_bits[p >> 6]) >> (p & 63)) & 1;
        uint64_t next = alias_run_end(p, end, mapped);
        if (!mapped) {
            uint64_t clear = p;
            for (uint64_t q = p; q < next;) {
                uint64_t host = q / ratio, stop = (host + 1) * ratio;
                if (stop > next) stop = next;
                if (!(g_alias_exposed[host >> 6] & (UINT64_C(1) << (host & 63)))) {
                    if (clear < q) memset(g_alias + (clear << 12), 0, (q - clear) << 12);
                    clear = stop;
                }
                q = stop;
            }
            if (clear < next) memset(g_alias + (clear << 12), 0, (next - clear) << 12);
        }
        p = next;
    }
    for (uint64_t h = off / pg, last = (off + size - 1) / pg; h <= last; ++h)
        g_alias_exposed[h >> 6] |= UINT64_C(1) << (h & 63);
}

static int memory_contains(uint64_t base, uint64_t capacity, uint64_t addr, uint64_t size) {
    return addr >= base && size <= capacity && addr - base <= capacity - size;
}
static uint32_t map_arguments(uint64_t dst, uint64_t src, uint64_t size) {
    if ((dst | src) & 0xfff) return 0xCC01;
    if (!size || (size & 0xfff)) return 0xCA01;
    if (size > UINT64_MAX - src || size > UINT64_MAX - dst) return 0xD401;
    return memory_contains((uintptr_t)g_stack, g_stack_cap, dst, size) ? 0 : 0xDC01;
}
static int map_source_busy(uint64_t addr, uint64_t size) { // g_map_lock held; nonwrapping ranges
    for (int i = 0; i < g_nmap; ++i)
        if (addr < g_map[i].src + g_map[i].size && g_map[i].src < addr + size) return 1;
    return 0;
}
// Diagnostic (hle_uemalloc.c, DM_UE_FREE_CHECK): [addr, addr+size) overlaps the source of a live MapMemory (a moved thread stack); its source's base and size in *s, *n
int dm_map_source_overlap(uint64_t addr, uint64_t size, uint64_t *s, uint64_t *n) {
    pthread_mutex_lock(&g_map_lock);
    int r = 0;
    for (int i = 0; i < g_nmap && !r; ++i)
        if (g_map[i].state == 0x0B && addr < g_map[i].src + g_map[i].size && g_map[i].src < addr + size) { *s = g_map[i].src; *n = g_map[i].size; r = 1; }
    pthread_mutex_unlock(&g_map_lock);
    return r;
}
// The text seal ends where the data segment begins (dm_seal_end, loader.c): a page holding the tail of text and the
// start of data stays writable, so this model must report the same span the mapping made read-only or a module whose ro
// sits inside one host page of its data reads back as code-only and any walker that needs Code+RX, Code+R, CodeData+RW
// in that order loses it. patch/back/key seals keep their own 16 KiB layout boundaries.
static void module_readonly_run(uint64_t off, uint64_t start, uint64_t end,
                                uint64_t *lo, uint64_t *hi, uint64_t *perm) {
    if (start >= end) return;
    if (off < start) { if (start < *hi) *hi = start; }
    else if (off >= end) { if (end > *lo) *lo = end; }
    else { if (start > *lo) *lo = start; if (end < *hi) *hi = end; *perm &= ~UINT64_C(2); }
}
static void module_data_query(const module_t *m, uint64_t off, uint64_t *lo, uint64_t *hi, uint64_t *perm) {
    module_readonly_run(off, 0, dm_seal_end(m), lo, hi, perm);
    if (m->patch_off > 0) module_readonly_run(off, (uint64_t)m->patch_off & ~UINT64_C(0x3fff), m->size, lo, hi, perm);
    if (m->back_len) module_readonly_run(off, m->back_off, m->back_off + m->back_len, lo, hi, perm);
    module_readonly_run(off, m->key_page_off, m->key_page_off + m->key_page_size, lo, hi, perm);
}
static int map_source_backed(uint64_t src, uint64_t size) {
    if (memory_contains((uintptr_t)g_heap, g_heap_cur, src, size)) return 1;
    int dm_ue_heap_owns(uint64_t a, uint64_t n);   // Unreal's heap on a host malloc zone outside the guest block (hle_uemalloc.c): Unreal allocates its threads' stacks there
    if (dm_ue_heap_owns(src, size)) return 1;
    if (memory_contains((uintptr_t)g_alias, g_alias_cap, src, size))
        return !alias_unmapped(src - (uintptr_t)g_alias, size);
    module_t *m = module_of((void *)(uintptr_t)src);
    // Active NRO data is valid backing too (FFX/X-2's launcher allocates thread stacks from its bss). Deactivation below checks borrowers under this same lock before reload can restore it.
    if (!m || !m->loaded || !memory_contains((uintptr_t)m->base, m->size, src, size)) return 0;
    uint64_t lo = m->data_off ? m->data_off : (m->ro_off ? m->ro_off : m->text_end);
    uint64_t hi = m->patch_off > 0 ? (uint64_t)m->patch_off : m->back_len ? m->back_off : m->size;
    uint64_t off = src - (uintptr_t)m->base, perm = 3;
    module_data_query(m, off, &lo, &hi, &perm);
    return perm == 3 && hi >= lo && memory_contains(lo, hi - lo, off, size);
}
int svc_nro_deactivate(module_t *m) {
    pthread_mutex_lock(&g_map_lock);
    uint64_t base = (uintptr_t)m->base;
    for (int i = 0; i < g_nmap; i++)
        if (g_map[i].src < base + m->size && base < g_map[i].src + g_map[i].size) {
            pthread_mutex_unlock(&g_map_lock); return 0;
        }
    m->loaded = 0;
    pthread_mutex_unlock(&g_map_lock); return 1;
}
static void map_source_query(uint64_t addr, uint64_t *base, uint64_t *size, uint32_t *attr, uint64_t *perm) {
    uint64_t lo = *base, remaining = *size; // the final free page can end at 2^64
    for (int i = 0; i < g_nmap; ++i) {
        uint64_t src = g_map[i].src, end = src + g_map[i].size;
        uint64_t lower = lo, upper = remaining;
        if (addr >= src && addr < end) {
            if (src > lower) lower = src;
            if (end - lo < upper) upper = end - lo;
            *attr = 1; *perm = 0; // Locked / IsBorrowed, not PermissionLocked (bit 4)
        } else if (end <= addr && end > lower) lower = end;
        else if (src > addr && src - lo < upper) upper = src - lo;
        remaining = upper - (lower - lo); lo = lower;
    }
    *base = lo; *size = remaining;
}

// Diagnostic DM_ALIAS_WINDOWS=<window MB>: every 30 s, the mapped memory of each window of that size in the alias region (windows aligned to the size in absolute addresses, counted from the page
// bitmap; windows with nothing mapped are left out). For sizing an allocator that reserves fixed, aligned windows and commits pages from each window's start: Unreal's FMallocBinned3 takes
// 74 pools of 512 MB (Octopath Traveler 0, main+0x9f748)
static void *alias_windows_thread(void *arg) {
    uint64_t win = (uint64_t)(uintptr_t)arg << 20, a0 = (uint64_t)(uintptr_t)g_alias, a1 = a0 + g_alias_cap;
    for (;;) {
        sleep(30);
        char line[8192] = {0}; size_t o = 0; uint64_t tot = 0;
        pthread_mutex_lock(&g_map_lock);
        for (uint64_t w = a0 & ~(win - 1); w < a1 && o < sizeof line - 64; w += win) {
            uint64_t n = 0, p0 = (w > a0 ? w - a0 : 0) >> 12, p1 = ((w + win < a1 ? w + win : a1) - a0) >> 12;
            for (uint64_t p = p0; p < p1; p++) n += atomic_load(&g_alias_bits[p >> 6]) >> (p & 63) & 1;
            if (n) { o += snprintf(line + o, sizeof line - o, " +%#llx:%.1f", (unsigned long long)(w - (a0 & ~(win - 1))), n * 4096 / 1048576.0); tot += n; }
        }
        pthread_mutex_unlock(&g_map_lock);
        LOG("[mem] alias windows of %llu MB (window offset:MB mapped), %.1f MB in all:%s", (unsigned long long)(win >> 20), tot * 4096 / 1048576.0, line);
    }
    return NULL;
}

// ---- Address regions ----
// The SDK's VammManager hands out the alias region as address regions. The rewriter's observation gates in the sdk (patch_nso.py "Address regions", placed by its symbols in any
// build) show each one: its size, where the request returns to in the game (the first return address outside the sdk on the frame chain: the function that asked, or its caller
// when it tail-called the SDK API, whose frame is gone by then), the SDK API it came through (such as StandardAllocator) and its address. With the page bitmaps that gives how much of each region a game uses, which decides how its reservations can fit an iPhone's alias region.
// A region of 256 MB or more is logged when made; DM_REGIONS=<file> writes the live table every 2 s (the NSP script's heap check reads it, with a Switch-sized DM_ALIAS_SIZE)
typedef struct { uint64_t off, size, via; char who[40]; } region_t;   // via: the outermost sdk return address on the way (the SDK API the request came through)
static region_t *g_rgn; static int g_nrgn, g_rgn_cap; static pthread_mutex_t g_rgn_lock = PTHREAD_MUTEX_INITIALIZER;   // grows as needed: Unity 6 takes all its memory as regions
static _Thread_local uint64_t t_rgn_size, t_rgn_via; static _Thread_local char t_rgn_who[40];
// Where a request at an sdk function's entry gate returns to in the game: buf gets "main+0x…", *via the outermost sdk return address on the way (0 = none)
static void guest_caller(const uint64_t *r, char *buf, size_t n, uint64_t *via) {
    // at the function's entry the return address is the x30 the gate block pushed (at the block's sp, regs[99]: x29, x30; entry.S), x30 itself holds the gate's own
    uint64_t lr = ((const uint64_t *)(uintptr_t)r[99])[1], fp = r[29]; module_t *m = module_of((void *)(uintptr_t)lr);
    *via = 0;
    for (int i = 0; i < 32 && m && !strcmp(m->name, "sdk"); i++) {
        *via = lr - (uint64_t)(uintptr_t)m->base;   // AArch64 frame records: [fp] = the caller's fp, [fp + 8] = its return address
        uint64_t rec[2];   // read safely: static constructors run on the host's main thread, whose stack is outside the guest block
        if (!fp || (fp & 15) || plat_mem_read(fp, rec, sizeof rec)) break;
        lr = rec[1]; fp = rec[0]; m = module_of((void *)(uintptr_t)lr);
    }
    if (m) snprintf(buf, n, "%s+%#llx", m->name, (unsigned long long)(lr - (uint64_t)(uintptr_t)m->base));
    else snprintf(buf, n, "%#llx", (unsigned long long)lr);
}
static void region_ask(uint64_t *r, int param) {
    (void)param;
    t_rgn_size = r[2]; guest_caller(r, t_rgn_who, sizeof t_rgn_who, &t_rgn_via);
}
static void region_got(uint64_t *r, int param) {
    mem_init();
    uint64_t a = param >= 0 && param < 31 ? r[param] : 0, ab = (uint64_t)(uintptr_t)g_alias;
    if (a < ab || a - ab >= g_alias_cap) return;
    pthread_mutex_lock(&g_rgn_lock);
    if (g_nrgn == g_rgn_cap) {
        region_t *t = realloc(g_rgn, sizeof *t * (size_t)(g_rgn_cap ? 2 * g_rgn_cap : 256));
        if (t) { g_rgn = t; g_rgn_cap = g_rgn_cap ? 2 * g_rgn_cap : 256; }
    }
    int kept = g_nrgn < g_rgn_cap;
    if (kept) { g_rgn[g_nrgn].off = a - ab; g_rgn[g_nrgn].size = t_rgn_size; g_rgn[g_nrgn].via = t_rgn_via; memcpy(g_rgn[g_nrgn].who, t_rgn_who, sizeof t_rgn_who); g_nrgn++; }
    pthread_mutex_unlock(&g_rgn_lock);
    if (!kept) { static _Atomic int once; if (!atomic_fetch_add(&once, 1)) LOG("[RED] address region table: out of memory at %d regions, later ones are not in it", g_nrgn); }
    if (t_rgn_size >= 0x10000000) LOG("[mem] address region %.2f GB at alias +%.2f GB, returning to %s", t_rgn_size / 1073741824.0, (a - ab) / 1073741824.0, t_rgn_who);
}
static void region_free(uint64_t *r, int param) {
    (void)param;
    uint64_t off = r[1] - (uint64_t)(uintptr_t)g_alias;
    pthread_mutex_lock(&g_rgn_lock);
    for (int i = 0; i < g_nrgn; i++) if (g_rgn[i].off == off) { g_rgn[i] = g_rgn[--g_nrgn]; break; }
    pthread_mutex_unlock(&g_rgn_lock);
}
// ---- StandardAllocator's address space ----
// With virtual address memory, StandardAllocator::Initialize(nullptr, size) takes a region of size from the alias region and lays its heap out over all of it (CentralHeap), and
// games pass sizes made for the Switch's 64 GB alias region: Pokémon Legends: Z-A 12 GB, Pokémon Scarlet 12 GB, Paper Mario: The Thousand-Year Door 62 GB, Absolum 40 GB. Where the
// size is more than the alias region has room for, the request would fail (an nn::diag abort in nninitStartup), so the gate at the function's entry (patch_nso.py) gives it the room
// instead: the alias region less the regions already made (at least the SDK's 62 MB node area) and 256 MB for regions made later, in 32 MB steps; the profile key stdalloc_cap sets
// it instead (Absolum's .NET garbage collector takes 1.5 GB after it). The SDK lays the region out from that size, so it holds; the pool, not the region, bounds what the heap
// can map. A workaround for the iPhone's address space, not the game: with room for the request (a Switch-sized DM_ALIAS_SIZE) nothing changes. Found by symbol in every sdk
#define STDALLOC_LATER 0x10000000ull
// What the alias region has room for in one more region: past the end of the regions made so far, less STDALLOC_LATER for those made later, in 32 MB steps (0 = none)
static uint64_t alias_room(void) {
    mem_init();
    uint64_t reach = 0x3e00000;   // the node area with the SDK-wide cut (sdk_patches.py); a build without it keeps 1 GB, and a 12 GB request fails there as before
    pthread_mutex_lock(&g_rgn_lock);
    for (int i = 0; i < g_nrgn; i++) if (g_rgn[i].off + g_rgn[i].size > reach) reach = g_rgn[i].off + g_rgn[i].size;
    pthread_mutex_unlock(&g_rgn_lock);
    return g_alias_cap > reach + STDALLOC_LATER ? (g_alias_cap - reach - STDALLOC_LATER) & ~0x1ffffffull : 0;
}
static void stdalloc_init(uint64_t *r, int param) {
    (void)param;
    if (r[1]) return;   // a heap over memory the game passes in: no address region
    uint64_t cap = DM_GAME_STDALLOC_CAP ? DM_GAME_STDALLOC_CAP : alias_room();
    if (!cap || r[2] <= cap) return;
    char who[40]; uint64_t via; guest_caller(r, who, sizeof who, &via);
    LOG("[mem] StandardAllocator::Initialize(nullptr, %.2f GB) returning to %s: %.2f GB of address space, %s", r[2] / 1073741824.0, who, cap / 1073741824.0,
        DM_GAME_STDALLOC_CAP ? "the profile's stdalloc_cap" : "what the alias region has room for (the profile key stdalloc_cap sets it)");
    r[2] = cap;
}
// ---- Unreal's engine region ----
// Unreal Engine 4 / 5's nninitStartup reserves one address region for the engine, which the engine hands out itself: 62 GB by default (16 GB in Unreal Engine 4.18), made for the
// Switch's 64 GB alias region. The rewriter's gate on the store of its size right before the reservation (dm/tools/ue_region.py, in any Unreal main) gives it what the alias region
// has room for, as StandardAllocator's gate above: the size variable (the register the gate number names) and the request (x1) both take it, so the engine lays the region out from
// the size it got. -SwitchVirtualAddressSpaceSize= gives a size too, but UE 4.26 then skips the reservation (Pikmin 4); a smaller size given that way stays. A workaround for the
// iPhone's address space, not the game: with room for the request (a Switch-sized DM_ALIAS_SIZE) nothing changes
static void ue_region(uint64_t *r, int param) {
    if (param < 1 || param > 28 || param == 18) return;
    uint64_t cap = alias_room();
    if (!cap || r[param] <= cap) return;
    LOG("[mem] Unreal's engine region: %.2f GB asked, %.2f GB of address space, what the alias region has room for", r[param] / 1073741824.0, cap / 1073741824.0);
    r[param] = r[1] = cap;
}
__attribute__((constructor)) static void regions_attach(void) {
    gate_obs_set(OBS_REGION_ASK, region_ask); gate_obs_set(OBS_REGION_GOT, region_got); gate_obs_set(OBS_REGION_FREE, region_free);
    gate_obs_set(OBS_STDALLOC_INIT, stdalloc_init); gate_obs_set(OBS_UE_REGION, ue_region);
}
// Pages set in a bitmap's bits [lo, hi), a word at a time: a 62 GB region is 16 million pages, counted under g_map_lock, which every MapPhysicalMemory takes
static uint64_t bits_set(_Atomic uint64_t *b, uint64_t lo, uint64_t hi) {
    uint64_t n = 0;
    for (; lo < hi && (lo & 63); lo++) n += atomic_load(&b[lo >> 6]) >> (lo & 63) & 1;
    for (; lo + 64 <= hi; lo += 64) n += (uint64_t)__builtin_popcountll(atomic_load(&b[lo >> 6]));
    for (; lo < hi; lo++) n += atomic_load(&b[lo >> 6]) >> (lo & 63) & 1;
    return n;
}
// The first and last bit set in [lo, hi) (-1 when none), skipping empty words
static void bits_span(const uint64_t *b, uint64_t lo, uint64_t hi, int64_t *first, int64_t *last) {
    *first = *last = -1;
    for (uint64_t i = lo; i < hi; ) {
        uint64_t w = b[i >> 6] >> (i & 63);
        if (!w) { i = (i | 63) + 1; continue; }
        i += (uint64_t)__builtin_ctzll(w);
        if (i >= hi) break;
        if (*first < 0) *first = (int64_t)i;
        *last = (int64_t)i; i++;
    }
}
// The table: alias offset, size, where the request returns to, bytes mapped now (4 KB pages), the part ever opened (host pages: from its first to its last, region-relative),
// the sdk offset it came through
static void *regions_thread(void *arg) {
    const char *path = arg; char tmp[1024]; snprintf(tmp, sizeof tmp, "%s.partial", path);
    uint64_t hpg = (uint64_t)getpagesize();
    for (;;) {
        FILE *f = fopen(tmp, "w");
        if (f) {
            fprintf(f, "# alias region %#llx; offset\tsize\treturns to\tmapped\tfirst opened\tend of the last opened (region-relative; - = none)\tvia (sdk offset)\n", (unsigned long long)g_alias_cap);
            pthread_mutex_lock(&g_rgn_lock); int n = g_nrgn; region_t *t = malloc(sizeof *t * (size_t)(n ? n : 1)); if (t && n) memcpy(t, g_rgn, sizeof *t * (size_t)n); pthread_mutex_unlock(&g_rgn_lock);
            pthread_mutex_lock(&g_map_lock);
            for (int i = 0; t && i < n; i++) {
                uint64_t lo = t[i].off, hi = t[i].off + t[i].size > g_alias_cap ? g_alias_cap : t[i].off + t[i].size, mapped = bits_set(g_alias_bits, lo >> 12, hi >> 12);
                int64_t first, last; bits_span(g_alias_exposed, lo / hpg, (hi + hpg - 1) / hpg, &first, &last);
                char fo[24] = "-", lo2[24] = "-";
                if (first >= 0) { snprintf(fo, sizeof fo, "%#llx", (unsigned long long)((uint64_t)first * hpg > lo ? (uint64_t)first * hpg - lo : 0));
                                  snprintf(lo2, sizeof lo2, "%#llx", (unsigned long long)((uint64_t)(last + 1) * hpg - lo)); }
                fprintf(f, "%#llx\t%#llx\t%s\t%#llx\t%s\t%s\t%#llx\n", (unsigned long long)t[i].off, (unsigned long long)t[i].size, t[i].who, (unsigned long long)mapped * 4096, fo, lo2,
                        (unsigned long long)t[i].via);
            }
            pthread_mutex_unlock(&g_map_lock); free(t);
            fclose(f); rename(tmp, path);
        }
        sleep(2);
    }
    return NULL;
}

int svc_thread(int num, uint64_t *regs);   // hle_thread.c: thread and synchronization kind

uint64_t svc_dispatch(int num, uint64_t *regs, uint64_t orig_addr) {
    { void hlecount_svc(int); hlecount_svc(num); }   // DM_HLECOUNT: svc counts by number
    mem_init();
    if (svc_thread(num, regs)) return regs[0];
    switch (num) {
    case 0x01: {  // SetHeapSize(out_addr*, size)  → x1 = heap base
        size_t size = regs[1];
        // Larger than the heap region: ResultOutOfMemory (0xD001), as Horizon's KPageTable::SetHeapSize returns. nn::os::SetMemoryHeapSize turns only that, 103 and LimitReached into
        // os::ResultOutOfMemory and aborts on anything else; Donkey Kong Country: Tropical Freeze finds its heap size by a binary search between 3 and 6 GB, which needs the error back
        if (size > g_heap_cap) { LOG("SetHeapSize OOM: req %#zx > cap %#zx", size, g_heap_cap); regs[0] = 0xD001; return 0; }
        pthread_mutex_lock(&g_map_lock);
        size_t previous = g_heap_cur, image = image_bytes();
        if (size < previous && map_source_busy((uintptr_t)g_heap + size, previous - size)) {
            pthread_mutex_unlock(&g_map_lock); regs[0] = 0xD401; return 0;
        }
        if (image > APP_POOL || size > APP_POOL - image) {   // ResultLimitReached; games retry in 2 MB decrements
            // Logged once (Mario's retries would repeat it): a game that sizes its heap as pool − used memory and does not retry stops here when its modules are larger than the used memory reported
            // (profile mem_used; the NSP script's probe boot reads this line, and sets mem_used when no SetHeapSize succeeds afterwards)
            static int once; if (!once++) LOG("[mem] SetHeapSize %#zx + modules %#zx > app pool %#llx (used memory reported %#llx + bss %#zx)", size, image_bytes() - big_bss_bytes(),
                                              (unsigned long long)APP_POOL, (unsigned long long)DM_GAME_MEM_USED, big_bss_bytes());
            pthread_mutex_unlock(&g_map_lock); regs[0] = 0x10801; return 0;
        }
        uint64_t charged = (uint64_t)DM_GAME_MEM_USED + big_bss_bytes() + atomic_load(&g_alias_mapped);
        if (DM_GAME_MEM_MAP_LIMIT && (charged > APP_POOL || size > APP_POOL - charged)) {
            pthread_mutex_unlock(&g_map_lock); regs[0] = 0x10801; return 0;
        }
        int rc = 0;
        if (size > g_heap_cur) { dm_gfx_guest_open(g_heap + g_heap_cur, size - g_heap_cur); rc = mprotect(g_heap + g_heap_cur, size - g_heap_cur, PROT_READ | PROT_WRITE); }
        else if (size < g_heap_cur) (void)guest_release((uintptr_t)g_heap + size, (uintptr_t)g_heap + g_heap_cur);
        if (rc) { int err = errno; maps_red("SetHeapSize mprotect", (uintptr_t)g_heap + g_heap_cur, size - g_heap_cur, err); die("SetHeapSize mprotect failed: req=%#zx errno=%d", size, err); }
        if (g_flag.svc) LOG("SetHeapSize %#zx -> base %p mprotect=%d errno=%d", size, g_heap, rc, errno);
        else if (size > g_heap_cur) LOG("[mem] heap %.2f GB (heap region %.2f GB)", size / 1073741824.0, g_heap_cap / 1073741824.0);
        g_heap_cur = size;
        pthread_mutex_unlock(&g_map_lock);
        regs[0] = 0; regs[1] = (uint64_t)g_heap; return 0;
    }
    case 0x02: case 0x03: { // Permission/attribute stubs must not modify a borrowed source.
        uint64_t addr = regs[0], size = regs[1];
        pthread_mutex_lock(&g_map_lock);
        int busy = size > UINT64_MAX - addr || (size && map_source_busy(addr, size));
        pthread_mutex_unlock(&g_map_lock);
        regs[0] = busy ? 0xD401 : 0; return 0;
    }
    case 0x04: {  // MapMemory(dst, src, size): when creating a thread the SDK moves the stack on the heap into the stack region
        uint64_t dst = regs[0], src = regs[1], size = regs[2];
        uint32_t result = map_arguments(dst, src, size);
        if (result) { regs[0] = result; return 0; }
        pthread_mutex_lock(&g_map_lock);
        char why[200] = "";
        if (map_find(dst, size)) { result = 0xD401; snprintf(why, sizeof why, "the destination is mapped already"); }
        else if (map_source_busy(src, size)) { result = 0xD401; snprintf(why, sizeof why, "the source is mapped elsewhere"); }
        else if (!map_source_backed(src, size)) {
            result = 0xD401; void dm_ue_heap_why(uint64_t a, uint64_t n, char *buf, size_t len);   // hle_uemalloc.c
            char h[160]; dm_ue_heap_why(src, size, h, sizeof h); snprintf(why, sizeof why, "the source is not backed memory: %s", h);
        }
        else if (g_nmap == MAX_MAP) { result = 0xCE01; snprintf(why, sizeof why, "%d mappings already", MAX_MAP); }
        if (result) { pthread_mutex_unlock(&g_map_lock); regs[0] = result; LOG("[RED] MapMemory refused (%#x): %#llx <- %#llx +%#llx: %s", result, (unsigned long long)dst, (unsigned long long)src, (unsigned long long)size, why); return 0; }
        // Apple pages are 16K, Horizon pages 4K: the accessible region is extended to a 16K boundary (the extra pages opened are unused pages of the same region, semantics unaffected)
        uint64_t mask = (size_t)getpagesize() - 1;
        uint64_t lo = dst & ~mask, hi = (dst + size + mask) & ~mask;
        if (mprotect((void *)lo, hi - lo, PROT_READ | PROT_WRITE)) die("MapMemory mprotect errno=%d", errno);
        dm_guest_write_prepare((void *)lo, hi - lo);
        memcpy((void *)dst, (void *)src, size);   // move semantics: the source region is not accessed while mapped (Horizon makes it inaccessible)
        map_add(dst, size, src, 0x0B /*MappedMemory*/, 0);
        pthread_mutex_unlock(&g_map_lock);
        { static _Atomic int nl; if (g_flag.svc || atomic_fetch_add(&nl, 1) < 256) LOG("MapMemory %#llx <- %#llx +%#llx", (unsigned long long)dst, (unsigned long long)src, (unsigned long long)size); }
        regs[0] = 0; return 0;
    }
    case 0x05: {  // UnmapMemory(dst, src, size): contents are moved back to the source region; a 16K page may be shared with an adjacent mapping, permissions are not revoked
        uint64_t dst = regs[0], src = regs[1], size = regs[2];
        uint32_t result = map_arguments(dst, src, size);
        if (result) { regs[0] = result; return 0; }
        pthread_mutex_lock(&g_map_lock);
        int k = map_find(dst, size);
        if (!k || g_map[k - 1].base != dst || g_map[k - 1].size != size || g_map[k - 1].src != src) {
            pthread_mutex_unlock(&g_map_lock); LOG("UnmapMemory does not match a mapping %#llx+%#llx", dst, size); regs[0] = 0xD401; return 0; }
        dm_guest_write_prepare((void *)src, size);
        memcpy((void *)src, (void *)dst, size);
        map_del(k - 1);
        pthread_mutex_unlock(&g_map_lock);
        { static _Atomic int nl; if (g_flag.svc || atomic_fetch_add(&nl, 1) < 256) LOG("UnmapMemory %#llx -> %#llx +%#llx (contents copied back)", dst, src, size); }
        regs[0] = 0; return 0;
    }
    case 0x06: {  // QueryMemory(MemoryInfo* out, PageInfo* pout, addr) → x1 = pageinfo
        uint64_t mi = regs[0], addr = regs[2];
        // MemoryInfo: base(0) size(8) state(0x10) attr(0x14) perm(0x18) ...
        uint8_t *a = (uint8_t *)addr;
        uint64_t base, size, state, perm;
        uint32_t attr = 0;
        int k;
        pthread_mutex_lock(&g_map_lock);   // the registry branches read g_map; the other branches are cheap, so the lock simply spans the whole chain
        uint64_t ab = (uintptr_t)g_alias, ae = ab + g_alias_cap, rb = 0, rn = 0;
        int mapped = 0, in_alias = addr >= ab && addr < ae;
        if (in_alias) alias_query(addr, &rb, &rn, &mapped);
        if (a >= g_heap && a < g_heap + g_heap_cur) { base=(uint64_t)g_heap; size=g_heap_cur; state=5/*Heap*/; perm=3; }
        else if ((k = map_find(addr, 1))) { base=g_map[k-1].base; size=g_map[k-1].size; state=g_map[k-1].state; perm=3; }
        else if (in_alias && mapped) { base=rb; size=rn; state=5; perm=3; }
        else if (a >= g_as && a < g_as + g_reserve) {   // free: up to the adjacent mapping/heap boundary
            uint64_t lo = (uint64_t)g_as, hi = (uint64_t)g_as + g_reserve;
            if (a >= g_heap) lo = (uint64_t)g_heap + g_heap_cur;
            else if (hi > (uint64_t)g_heap) hi = (uint64_t)g_heap;
            if (in_alias) {
                if (rb > ab && rb > lo) lo = rb;
                if (rb + rn < ae && rb + rn < hi) hi = rb + rn;
            } else if (g_alias_cap && addr < ab) {
                alias_query(ab, &rb, &rn, &mapped);
                uint64_t edge = mapped ? ab : rb + rn;
                if ((mapped || edge < ae) && edge < hi) hi = edge;
            } else if (g_alias_cap) {
                alias_query(ae - 1, &rb, &rn, &mapped);
                uint64_t edge = mapped ? ae : rb;
                if ((mapped || edge > ab) && edge > lo) lo = edge;
            }
            for (int i = 0; i < g_nmap; i++) {
                uint64_t e = g_map[i].base + g_map[i].size;
                if (e <= addr && e > lo) lo = e;
                if (g_map[i].base > addr && g_map[i].base < hi) hi = g_map[i].base;
            }
            base=lo; size=hi-lo; state=0; perm=0; }
        else if (module_of(a)) {
            // Loaded module: report the regions in Horizon's layout -- code [0, ro) Code+RX, read-only [ro, data) Code+R, data and bss [data, patch area) CodeData+RW.
            // The SDK's C++ exception unwinding (nn::ro::detail::GetExceptionInfo) walks back from the PC over "Code+RX" regions to find the module start, forward over Code then CodeData to find its end, then reads MOD0 at the module start for .eh_frame_hdr.
            // Previously "the 4 KiB page around it, Code+RX" was reported: the backward walk ran on into other memory, found no MOD0 and aborted (Engage's IL2CPP throws a C++ exception for every managed exception).
            // The rewriter's patch area is reported as CodeData+RX: modules sit back to back in the host, and an executable patch area reported as Code+RX would merge the previous module into the backward walk
            // Modules with the patch area before the base (patch_off < 0): the patch area is reported alone as CodeData+RX, and data and bss run to the end of the image, or to a back patch area
            // (patch_nso.py TWO), which is reported as CodeData+RX like a patch area after the image
            module_t *mm = module_of(a); uint64_t off = (uint64_t)(a - mm->base), mb = (uint64_t)mm->base;
            uint64_t ro = mm->ro_off ? mm->ro_off : mm->text_end, da = mm->data_off ? mm->data_off : ro, pa = mm->patch_off > 0 ? (uint64_t)mm->patch_off : mm->back_len ? mm->back_off : mm->size;
            if (a < mm->base)  { base = mb + mm->patch_off; size = mm->patch_len; state = 4/*CodeData*/; perm = 5; }
            else if (off < ro) { base = mb;      size = ro;            state = 3/*Code*/;     perm = 5; }
            else if (off < da) { base = mb + ro; size = da - ro;       state = 3/*Code*/;     perm = 1; }
            else if (off < pa) { base = mb + da; size = pa - da;       state = 4/*CodeData*/; perm = 3; }
            else               { base = mb + pa; size = mm->size - pa; state = 4/*CodeData*/; perm = 5; }
            if (state == 4 && perm == 3) {
                uint64_t lo = base - mb, hi = lo + size;
                module_data_query(mm, off, &lo, &hi, &perm);
                base = mb + lo; size = hi - lo;
            }
        }
        else {
            // The address lies in "the current host thread's stack": report the whole stack (state 0xB = stack). When the SDK initializes the main thread record it queries here with the sp at that moment and takes the reported range as the main thread stack;
            // later nn::os::GetCurrentStackInfo asserts that sp is still inside that range and aborts if not. Previously every address outside the guest address space was reported as "the 4 KiB page containing it",
            // so the main thread stack was recorded as one page. Whether the sp at init and a later sp share a page depends on the absolute position of the host stack top, which moves with the total length of environment variables / launch arguments (a different environment occasionally aborts at startup).
            uint64_t top, ssz; plat_thread_stack(&top, &ssz);
            if (addr < top && addr >= top - ssz) { base = top - ssz; size = ssz; state = 0xB/*Stack*/; perm = 3; }
            // Other host memory: "free, no permissions", as Horizon reports unmapped addresses -- but as one region reaching the next thing the guest knows, not the
            // 4 KiB page around the address. The SDK and third-party code walk memory by asking again at "base + size" and stop when the reported base goes backwards,
            // so a page-sized answer makes a walk that starts at address 0 crawl at 4 KiB a step: Pokemon Compass's subsdk9 spent its DT_INIT in 300 million
            // QueryMemory calls (60 s on one core, the cursor past the end of the address space) and never returned. The regions below are honoured in address order
            // (the guest window, the modules, the heap, the alias region, the mappings), and past all of them the answer wraps to 0, which ends a forward walk. It used
            // to report Code+RX, and GetExceptionInfo walking back from main merged on through host memory down to 0
            else {
                uint64_t page = addr & ~0xFFFull, end = (uint64_t)g_as + g_reserve, hi;
                if (g_heap && (uint64_t)g_heap + g_heap_cur > end) end = (uint64_t)g_heap + g_heap_cur;
                if (g_alias && (uint64_t)g_alias + g_alias_cap > end) end = (uint64_t)g_alias + g_alias_cap;
                for (int i = 0; i < g_nmod; i++) if (g_mod[i].base && (uint64_t)g_mod[i].base + g_mod[i].size > end) end = (uint64_t)g_mod[i].base + g_mod[i].size;
                for (int i = 0; i < g_nmap; i++) if (g_map[i].base + g_map[i].size > end) end = g_map[i].base + g_map[i].size;
                hi = end;   // past every region: the last answer before the wrap
                #define DM_EDGE(b) do { uint64_t e_ = (uint64_t)(b); if (e_ > addr && e_ < hi) hi = e_; } while (0)
                DM_EDGE(g_as); DM_EDGE(g_heap); DM_EDGE(g_alias);
                for (int i = 0; i < g_nmod; i++) if (g_mod[i].base) DM_EDGE(g_mod[i].base);
                for (int i = 0; i < g_nmap; i++) DM_EDGE(g_map[i].base);
                #undef DM_EDGE
                if (addr >= end) { base = page; size = ~page + 1; }   // base + size wraps to 0: the next answer's base is below this one and a forward walk stops
                else { base = page; size = hi - page; }
                state = 0/*Free*/; perm = 0;
            } }
        map_source_query(addr, &base, &size, &attr, &perm);
        pthread_mutex_unlock(&g_map_lock);
        if (mi) {
            struct { uint64_t base, size; uint32_t state, attr, perm, ipc, device, reserved; }
                out = {base, size, (uint32_t)state, attr, (uint32_t)perm, 0, 0, 0};
            _Static_assert(sizeof out == 40, "MemoryInfo ABI size");
            memcpy((void *)(uintptr_t)mi, &out, sizeof out);
        }
        regs[0] = 0; regs[1] = 0;
        {   // diagnostics: the module arena and any wrap answer (Pokemon Compass's subsdk9 walks these; a wrong arm here breaks its claim math)
            static _Atomic int nq;
            if ((addr >= (uint64_t)g_mod[0].base && addr < (uint64_t)g_mod[0].base + (1ULL << 32)) || base + size == 0)
                if (atomic_fetch_add(&nq, 1) < 40) LOG("QueryMemory %#llx -> [%#llx+%#llx] state=%d perm=%d", (unsigned long long)addr, (unsigned long long)base, (unsigned long long)size, (int)state, (int)perm);
        }
        return 0;
    }
    case 0x2C: case 0x2D: {  // MapPhysicalMemory / UnmapPhysicalMemory(addr, size): only allowed inside the alias region (used by the SDK's VammManager)
        uintptr_t a = regs[0]; size_t size = regs[1];
        if (!size || ((a | size) & 0xfff) || !memory_contains((uintptr_t)g_alias, g_alias_cap, a, size)) {
            LOG("SVC %#x outside the alias region %p+%#zx", num, (void *)a, size); regs[0] = 0xD401; return 0;
        }
        pthread_mutex_lock(&g_map_lock);
        // The SDK extends committed windows across borrowed stack sources
        // (Raging Loop, StandardAllocator). Recommit preserves every live byte;
        // only decommit can invalidate backing required for eventual copyback.
        if (num == 0x2D && map_source_busy(a, size)) { pthread_mutex_unlock(&g_map_lock); regs[0] = 0xD401; return 0; }
        uint64_t off = a - (uintptr_t)g_alias;
        int64_t need = alias_unmapped(off, size) * 4096;
        // Profile mem_map_limit: a map that would take the process past the application pool fails with ResultLimitReached, as on Horizon (the pool less the used memory GetInfo reports).
        // Pokémon Legends: Z-A's nninitStartup allocates and frees everything allocatable (pool − 64 MB, mapped at the top of its StandardAllocator region: 12 GB, 4 GB after the cut in its patches.py); the SDK keeps the freed pages mapped
        // and maps new ones for later allocations, until a map fails: then it unmaps the cached block and retries (measured on the Mac: the refused 4 MB map at +0x43e2c000 was followed by
        // UnmapPhysicalMemory of the 3.15 GB block and the same map again). Without the limit the mapped total went past the pool in the first minute and the freed block stayed mapped.
        // On for every game (profile mem_map_limit off turns it off): Mario Kart World's heap sizes its free space by total − used and let no block go without it, so mapped memory grew race by race.
        // Ace Attorney Investigations Collection (Switch 1, not supported) maps a little more than the 1 GB pool its profile reports
        if (DM_GAME_MEM_MAP_LIMIT && num == 0x2C) {
            int64_t room = (int64_t)APP_POOL - (int64_t)(g_heap_cur + DM_GAME_MEM_USED + big_bss_bytes()) - atomic_load(&g_alias_mapped);
            if (need && need > room) {
                pthread_mutex_unlock(&g_map_lock);
                static _Atomic int nref; if (atomic_fetch_add(&nref, 1) < 8) LOG("[mem] MapPhysicalMemory +%#zx refused: %.2f GB mapped, the application pool is full (ResultLimitReached, the SDK frees cached pages and retries)",
                                                                       size, atomic_load(&g_alias_mapped) / 1073741824.0);
                regs[0] = 0x10801; return 0;
            }
        }
        // Host pages are 16 KB, Horizon pages 4 KB: a map is rounded out to host pages (the extra neighboring 4K pages are inside the alias region and merely become writable early, harmless);
        // An edge host page is reclaimed only when no live logical neighbor remains.
        uintptr_t pg = (uintptr_t)getpagesize(), lo = (uintptr_t)a, hi = (uintptr_t)a + size;
        uintptr_t mlo = lo & ~(pg - 1), mhi = (hi + pg - 1) & ~(pg - 1);
        int commit = num == 0x2C;
        int64_t changed = commit ? need : (int64_t)size - need;
        if (!commit) {
            if ((lo - mlo) / 4096 != (uint64_t)alias_unmapped(mlo - (uintptr_t)g_alias, lo - mlo)) mlo += pg;
            if ((mhi - hi) / 4096 != (uint64_t)alias_unmapped(hi - (uintptr_t)g_alias, mhi - hi)) mhi -= pg;
        }
        int64_t unmap_d = 0; int unmapped_bits = 0;   // Unmap: the bitmap change, made before the pages are released
        if (changed && mhi > mlo) {
            if (commit) {
                dm_gfx_guest_open((void *)mlo, mhi - mlo);
                if (mprotect((void *)mlo, mhi - mlo, PROT_READ | PROT_WRITE)) {
                    int err = errno; maps_red("MapPhysicalMemory mprotect", mlo, mhi - mlo, err);
                    die("SVC %#x mprotect %p+%#zx errno=%d", num, (void *)a, size, err);
                }
                dm_guest_write_prepare((void *)mlo, mhi - mlo);
            } else {
                // the bits go first: a host reader (dm_guest_read_mapped) that finds a page mapped must not find it inaccessible
                unmap_d = alias_pages(off, size, 0) * 4096; unmapped_bits = 1;
                if (guest_release(mlo, mhi)) {   // fresh zero pages: alias_initialize has nothing to clear when they are mapped again
                    for (uint64_t h = (mlo - (uintptr_t)g_alias) / pg, last = (mhi - 1 - (uintptr_t)g_alias) / pg; h <= last; ++h)
                        g_alias_exposed[h >> 6] &= ~(UINT64_C(1) << (h & 63));
                }
            }
        }
        if (commit && changed) alias_initialize(off, size);
        if (g_flag.svc) LOG("%sPhysicalMemory %p+%#zx", commit ? "Map" : "Unmap", (void *)a, size);
        // how deep the alias region is used (one line per 256 MB crossed): for sizing the reservation and alias region (iOS caps a single reservation at 6 GB)
        if (num == 0x2C) { static _Atomic uint64_t hw; uint64_t end = off + size, old = atomic_load(&hw);
            while (end > old && !atomic_compare_exchange_weak(&hw, &old, end)) {}
            if (end > old && end >> 28 != old >> 28) LOG("[mem] alias region mapped up to +%.2f GB (alias region %.2f GB)", end / 1073741824.0, g_alias_cap / 1073741824.0); }
        // Total actually mapped in the alias region (one line per 256 MB crossed, up or down): how much physical memory the game uses and whether it keeps growing. Counted with a page bitmap, only pages whose state really changed --
        // the SDK maps pages that are already mapped and unmaps ranges larger than what it mapped (Engage unmaps 0x1000000 and then 0x103f000 at the same address), so counting requested sizes went negative
        { int64_t d = unmapped_bits ? unmap_d : alias_pages(off, size, commit) * 4096, before = atomic_fetch_add(&g_alias_mapped, d), after = before + d;
          pthread_mutex_unlock(&g_map_lock);
          if (before >> 28 != after >> 28) { uint64_t rt = reported_total(); char t[48] = "";
              if (rt != APP_POOL) snprintf(t, sizeof t, ", reported total %.2f GB", rt / 1073741824.0);
              LOG("[mem] alias region mapped %.2f GB (application pool %.2f GB%s)", after / 1073741824.0, APP_POOL / 1073741824.0, t); } }
        regs[0] = 0; return 0;
    }
    case 0x26: {  // Break(reason, ptr, size): SDK fatal abort
        uint32_t res = 0;
        if (regs[1] && regs[2] >= 4) { uint8_t rb[4]; if (!plat_mem_read(regs[1], rb, 4)) memcpy(&res, rb, 4); }   // read through plat_mem_read: a bad pointer must not fault inside the diagnostic
        module_t *mm = module_of((void *)regs[30]);
        static int nb;
        LOG("Break#%d reason=%#llx Result=%#x svc at %s+%#llx", ++nb, regs[0], res, mm ? mm->name : "?", orig_addr);
        // ExcLeaf-style aborts (Pokemon Compass's subsdk9) arrive from a panic helper that receives (fmt, line, assert, function) and only forwards the
        // Result with X1 = the fmt pointer (its own disassembly: ldr x1,[x0]; mov x2,#0; svc 0x26). The assert and function names stay in the helper's caller's
        // frame, which no register at the SVC carries -- but the gate frame's sp slot (regs[99], entry.S) holds the guest's x29/x30 as they were at the SVC, and
        // the panic struct sits in the helper's caller's stack frame just below: the frame words nearest the gate sp that point into a module are printed, each
        // with the string it points at. Every guest read goes through plat_mem_read into a bounded buffer (nothing here dereferences guest memory directly), the
        // walk is page-clipped like the stack dump in hle_thread.c, and a string stops at NUL, a control byte or its buffer end
        {
            uint64_t sa = regs[99], stk[24]; size_t got = 0;   // [sa] = x29, [sa+8] = x30; the guest stack continues at sa+16
            while (got < sizeof stk) { size_t n = sizeof stk - got, room = (size_t)4096 - ((sa + got) & 4095); if (n > room) n = room;
                if (plat_mem_read(sa + got, (uint8_t *)stk + got, n)) break; got += n; }
            for (size_t k = 0; k < got / 8; k++) {
                module_t *sm = module_of((void *)stk[k]);
                if (!sm) continue;
                uint8_t raw[96]; char txt[96]; unsigned tn = 0;
                if (!plat_mem_read(stk[k], raw, sizeof raw)) for (; tn < sizeof raw - 1 && raw[tn] >= 0x20 && raw[tn] < 0x7f; tn++) txt[tn] = (char)raw[tn];
                txt[tn] = 0;
                LOG("  Break frame +0x%02zx = %s+%#llx%s%s%s", k * 8, sm->name, (unsigned long long)(stk[k] - (uint64_t)(uintptr_t)sm->base), tn ? " \"" : "", txt, tn ? "\"" : "");
            }
            // Pokemon Compass's subsdk9: its own module registry (the scan's records at +0x2c000, the ctor-registered heads at +0x2b390/+0x2b3b8 and the hook bases at
            // +0x2c120) decides where its RwPages claims land. Dumping it names the runtime value the claim arithmetic ran on
            module_t *s9 = NULL;
            for (int i = 0; i < g_nmod; i++) if (!strcmp(g_mod[i].name, "subsdk9")) s9 = &g_mod[i];
            if (s9 && s9->loaded) {
                uint64_t base = (uint64_t)(uintptr_t)s9->base;
                uint64_t reg[5]; int nr = 0;
                uint64_t roff[] = {0x2b390, 0x2b3b8, 0x2c000, 0x2c008, 0x2c120};
                for (int i = 0; i < 5; i++) { if (plat_mem_read(base + roff[i], (uint8_t *)reg + nr * 8, 8)) break; nr++; }
                if (nr == 5) LOG("  subsdk9 registry: [+0x2b390]=%#llx [+0x2b3b8]=%#llx [+0x2c000]=%#llx [+0x2c008]=%#llx [+0x2c120]=%#llx",
                    (unsigned long long)reg[0], (unsigned long long)reg[1], (unsigned long long)reg[2], (unsigned long long)reg[3], (unsigned long long)reg[4]);
                // the hook installer's per-hook view slots (+0x3c510..+0x3c530) and its multi-hook table (+0x3c700..+0x3c800): which detours already have a view
                uint8_t hs[0x100];
                if (!plat_mem_read(base + 0x3c500, hs, sizeof hs)) {
                    for (unsigned k = 0; k + 8 <= sizeof hs; k += 8) {
                        uint64_t v;
                        memcpy(&v, hs + k, 8);
                        if (v) {
                            module_t *hm = module_of((void *)(uintptr_t)v);
                            LOG("  subsdk9 hook-scratch +0x%03x = %#llx%s", 0x500 + k, (unsigned long long)v, hm ? "" : " (not in any module)");
                        }
                    }
                }
                // the RW-claim table: an atomic counter at +0x28000, its slot base/end at +0x2c010/+0x2c018, 0xc8-byte records; and the claim-pair chain head at +0x2c0e0
                uint64_t ct[4];
                if (!plat_mem_read(base + 0x28000, (uint8_t *)ct, sizeof ct))
                    LOG("  subsdk9 claim counter [+0x28000]=%#llx [+0x28008]=%#llx", (unsigned long long)ct[0], (unsigned long long)ct[1]);
                uint64_t tb[4]; int nr2 = 0;
                uint64_t toff[] = {0x2c010, 0x2c018, 0x2c040, 0x2c048, 0x2c0e0};
                for (int i = 0; i < 5; i++) { if (plat_mem_read(base + toff[i], (uint8_t *)tb + nr2 * 8, 8)) break; nr2++; }
                if (nr2 == 5) LOG("  subsdk9 claim tab: [+0x2c010]=%#llx [+0x2c018]=%#llx [+0x2c040]=%#llx [+0x2c048]=%#llx [+0x2c0e0]=%#llx",
                    (unsigned long long)tb[0], (unsigned long long)tb[1], (unsigned long long)tb[2], (unsigned long long)tb[3], (unsigned long long)tb[4]);
                // the first records' start (record k starts at +0x2c010 + k*0xc8)
                for (int k = 0; k < 8; k++) {
                    uint64_t rs[2];
                    if (plat_mem_read(base + 0x2c010 + (unsigned)k * 0xc8, (uint8_t *)rs, sizeof rs)) break;
                    if (rs[0] || rs[1]) LOG("  subsdk9 claim[%d] start=%#llx next=%#llx", k, (unsigned long long)rs[0], (unsigned long long)rs[1]);
                }
            }
        }
        dm_backtrace(regs[29]);
        if (regs[0] & 0x80000000ull) return 0;   // notification only, can continue
        _exit(42);
    }
    // GetSystemTick returns the counter in X0 and has no Result (switchbrew SVC 0x1E: int64_t GetSystemTick). It used to answer 0 in X0 and the ticks in X1, the shape of the
    // SVCs that return a Result and one value, so a direct `svc #0x1e` read 0 every time. Pokemon Compass's subsdk9 seeds a Mersenne Twister from it for its random mapping
    // address (`subsdk9+0x6690`, called from the retry loop at `+0x9ca8`): with the seed always 0 the same address came out, was refused as overlapping the alias region (98 % of this
    // host's 29 GiB window is alias) and the loop never ended (300+ s of CPU, 400 million SVCs). The SDK reads cntpct_el0 itself, which is why no other game met it
    case 0x1E: guest_clock_read_wait(); regs[0] = guest_ticks(); return 0;
    // Privileged process-memory SVCs (switchbrew 0x73/0x74/0x75: SetProcessMemoryPermission, MapProcessMemory, UnmapProcessMemory). A normal application cannot
    // make these; the SDK never does, so they went unanswered as placeholders until Pokemon Compass's subsdk9 called MapProcessMemory itself: it maps its own data
    // segment (which a plain MapMemory refuses: the source is module memory, not backed heap/alias memory) page-group by page-group to a random address in the free
    // window (self handle from GetInfo 0xfde9) and memcmp-verifies each piece. The placeholder answered success, mapped nothing, and the mod's memcmp at
    // subsdk9+0x16110 faulted SEGV_ACCERR reading 0x28000 bytes of the still-PROT_NONE window (found on the Thor 2026-11-26: run -090744)
    case 0x73: {  // SetProcessMemoryPermission(handle, addr, size, perm): perm bits in X3's low byte (r=1,w=2,x=4 on Horizon)
        uint64_t addr = regs[1], size = regs[2];
        int prot = ((regs[3] & 4) ? PROT_EXEC : 0) | ((regs[3] & 2) ? PROT_WRITE : 0) | ((regs[3] & 1) ? PROT_READ : 0);
        uint32_t result = (addr & 0xfff) || (size & 0xfff) ? 0xCC01
                        : size > UINT64_MAX - addr ? 0xD401
                        : dm_guest_as_contains(addr) && dm_guest_as_contains(addr + size - 1) ? 0 : 0xDC01;   // the end is inclusive: a range ending at the reserve edge is legal
        if (!result && mprotect((void *)addr, size, prot ? prot : PROT_NONE)) result = 0xD401;
        { static _Atomic int nl; if (atomic_fetch_add(&nl, 1) < 8 || result) LOG("SetProcessMemoryPermission x0=%#llx x1=%#llx x2=%#llx x3=%#llx -> %s", (unsigned long long)regs[0], (unsigned long long)regs[1], (unsigned long long)regs[2], (unsigned long long)regs[3], result ? "refused" : "ok"); }
        regs[0] = result; return 0;
    }
    case 0x74: {  // MapProcessMemory(dst X0, handle X1, src X2, size X3): map a mapped range of this process elsewhere in its address space
        uint64_t dst = regs[0], hnd = regs[1], src = regs[2], size = regs[3];
        char who[40]; if (regs[99]) guest_caller(regs, who, sizeof who, &(uint64_t){0});
        // The handle has to be the caller's own process: the host has no process table, so no other handle has pages to map. The mod takes its own
        // from GetInfo 0xfde9, which this host answers as 0, and every call in the run log passes x1=0, so 0 (and Horizon's self handle) are the values
        int self = !hnd || hnd == 0xffff8001;
        // Horizon aliases the source pages at dst, so a write at dst is visible at src. Where the source is a module's image the host made those pages
        // read-only at load, which is what the memfd move answers (plat_memalias.h): the span keeps its address, the pages get a second mapping at dst,
        // and both views are the same pages. A page that holds a word the rewriter rewrote, or the key page the loader installed, is then given its own
        // copy inside the alias, because a mod writing there would undo the host's own rewrite of the code it is patching.
        // DM_SVC_MAP_SNAPSHOT=1 selects the copy this host used first, to A/B the two on a phone: it is only correct for a read-only consumer, and
        // Compass memcmps its two views without writing through them, so it passed for the maps it makes and silently lost any write made through one
        uint32_t result = !self ? 0xDC01
                        : (dst | src) & 0xfff ? 0xCC01
                        : !size || (size & 0xfff) ? 0xCA01
                        : size > UINT64_MAX - dst ? 0xD401
                        : !dm_guest_as_contains(dst) || !dm_guest_as_contains(dst + size - 1) ? 0xDC01 : 0;   // the end is inclusive, as 0x73 already does
        pthread_mutex_lock(&g_map_lock);
        if (!result && map_find(dst, size)) result = 0xD401;
        // This table knows only the ranges the host made. The guest block also holds the heap and every thread's stack, and the run log's destinations
        // include 0x47355e0000, which sits in the stack region: placing pages there would take them away from a running thread
        // Horizon's page is 4 KiB and a host's can be 16 KiB (some phones, and the APKs are built for both). mmap places a mapping only at a
        // host-page address and works in whole host pages, so a 4 KiB request on a 16 KiB host is served by aliasing the host page that holds it -
        // which is only correct when the two spans sit at the same offset inside their page, because the alias is the file laid out from that page
        // start: byte dst + k must be byte src + k, and (dst & mask) == (src & mask) is exactly that. The first group of a page makes the mapping and
        // the groups after it are covered by it (alias_covers below, asked before the idle check, since the pages there are the host's own alias).
        // Requests whose offsets disagree take the copy, which needs no alignment
        uint64_t pg = plat_page_size(), mask = pg - 1;
        uint64_t dlo = dst & ~mask, slo = src & ~mask, dalen = ((dst + size + mask) & ~mask) - dlo;
        int congruent = (dst & mask) == (src & mask);
        // Asked before the idle check: on a host whose pages are bigger than Horizon's the span of an earlier group covers this one, and that is not
        // a conflict to refuse but the answer to it, when the pages already hold this source at this offset
        if (!result && alias_covers(dst, size, src)) {
            map_add(dst, size, src, 0x0B/*MappedMemory*/, 2);   // 2: the mapping is another entry's, so 0x75 drops the record and leaves the pages
            pthread_mutex_unlock(&g_map_lock);
            { static _Atomic int nl; if (atomic_fetch_add(&nl, 1) < 16) LOG("MapProcessMemory %#llx <- %#llx +%#llx (already aliased)", (unsigned long long)dst, (unsigned long long)src, (unsigned long long)size); }
            regs[0] = 0; return 0;
        }
        if (!result && !plat_mem_span_idle((void *)dst, size)) result = 0xD401;   // the guest's own range: on a bigger-page host the alias may reach past it
        // Which source this is decides what the host can do. A range inside a loaded module's image is what a code mod maps, and Horizon shares those
        // pages, so it is aliased. map_source_backed answers "backed" for a module's writable data too (an NRO's bss used as a thread stack, FFX/X-2),
        // so the module is asked first and the heap / alias question only about what lies in no module
        module_t *smod = module_of((void *)src);
        if (smod && (!smod->loaded || !memory_contains((uintptr_t)smod->base, smod->size, src, size))) smod = NULL;
        if (!result && !smod && !map_source_backed(src, size)) result = 0xDC01;
        if (result) {
            // Where the refused source stands: the mod's own claim arithmetic is invisible here, but which of its module bases this address belongs to decides
            // whether the host must map more (module bss beyond the file image) or the mod's target is simply outside every module. One line per module, capped
            char at[24] = "no module";
            module_t *sm = module_of((void *)src);
            if (sm) snprintf(at, sizeof at, "%s+%#llx", sm->name, (unsigned long long)((uint8_t *)src - sm->base));
            else for (int i = 0; i < g_nmod; i++) {   // not inside any module: name the one it follows, and by how far past its end (bss?) it sits
                module_t *m = &g_mod[i];
                if (!m->loaded || (uint8_t *)src < m->base + m->size) continue;
                if (strcmp(at, "no module") || (uint8_t *)src - (m->base + m->size) < 0x2000000)
                    snprintf(at, sizeof at, "past %s by %#llx", m->name, (unsigned long long)((uint8_t *)src - (m->base + m->size)));
            }
            pthread_mutex_unlock(&g_map_lock);
            LOG("MapProcessMemory refused (%#x): x0=%#llx x1=%#llx x2=%#llx x3=%#llx src=%s caller %s", result, (unsigned long long)regs[0], (unsigned long long)regs[1], (unsigned long long)regs[2], (unsigned long long)regs[3], at, (regs[99] ? who : ""));
            for (int i = 0, n = 0; i < g_nmod && n < 8; i++, n++) LOG("  mod %s base %p size %#zx patch_off %#llx", g_mod[i].name, g_mod[i].base, g_mod[i].size, (unsigned long long)g_mod[i].patch_off);
            // The mod's own view: exl::util::mem_layout's region table is 0x40-byte entries {addr, size, ...} at subsdk9+0x2c0a0 with the count at +0x28004
            // (rw_pages.cpp FindRegions, read back from the mod's image). Refused claims are judged against that table, so a refusal says nothing without it
            if (at[0] == 'n' || at[0] == 'p') {   // src in no module: the mod's own region table names which base its claim arithmetic used
                module_t *s9 = NULL; for (int i = 0; i < g_nmod; i++) if (!strcmp(g_mod[i].name, "subsdk9")) s9 = &g_mod[i];
                if (s9 && s9->loaded && s9->size >= 0x2c0e0) {
                    uint64_t b9 = (uint64_t)(uintptr_t)s9->base;
                    uint32_t cnt = 0; uint8_t cb[4];
                    if (!plat_mem_read(b9 + 0x28004, cb, 4)) cnt = cb[0] | cb[1] << 8 | cb[2] << 16 | cb[3] << 24;
                    LOG("  subsdk9 region count %u", cnt);
                    for (uint32_t i = 0; i < cnt && i < 13; i++) {
                        uint8_t e[0x40];
                        if (plat_mem_read(b9 + 0x2c0a0 + 0x40ull * i, e, sizeof e)) break;   // plat_mem_read: 0 = read
                        LOG("  region[%u] addr %#llx size %#llx src-addr %#llx +10 %#llx +18 %#llx", i,
                            (unsigned long long)*(uint64_t *)e, (unsigned long long)*(uint64_t *)(e + 8),
                            (unsigned long long)(src - *(uint64_t *)e), (unsigned long long)*(uint64_t *)(e + 0x10),
                            (unsigned long long)*(uint64_t *)(e + 0x18));
                    }
                }
            }
            regs[0] = result; return 0;
        }
        int snap = !!getenv("DM_SVC_MAP_SNAPSHOT");
        // On a host whose pages are bigger than Horizon's, only a request that is already host-page aligned can be aliased: the copy has no such
        // requirement, so the rest take it and the line below says why
        // The rounded span has to be idle as well as the guest's range: MAP_FIXED takes the whole host pages, and pages that belong to nobody in this
        // table (the heap, a thread stack) must not be taken with them. Asked after alias_covers, so a covered group never trips on its own alias
        int want = !snap && smod && congruent && plat_mem_span_idle((void *)dlo, (size_t)dalen);
        const char *why = snap ? "DM_SVC_MAP_SNAPSHOT is set" : !smod ? "the source is not a module image"
                            : !congruent ? "dst and src start at different offsets inside a host page"
                            : !want ? "the host page around the request holds pages that are not free" : NULL;
        void *al = want ? plat_mem_alias_at((void *)(uintptr_t)slo, (size_t)dalen, (void *)(uintptr_t)dlo) : NULL;
        if (!al && want) {   // a mod asked for a module's pages and the host could not share them: the copy answers it and says what it costs
            if (!why) why = errno == EEXIST ? "a live alias of this module already covers part of the span, and moving it again would cut that alias in half" : "the move failed";
            LOG("[RED] MapProcessMemory could not alias %#llx +%#llx (%s, errno=%d): a copy instead, which loses any write the mod makes through it", (unsigned long long)src, (unsigned long long)size, why, errno);
        }
        if (!al) {   // the snapshot: fresh anonymous pages at dst holding a copy of the source, good for a reader and only for a reader. After a failed
                     // alias the span may already be the memfd's and left read-write, which is what the line above says with errno
            if (mprotect((void *)dst, size, PROT_READ | PROT_WRITE | PROT_EXEC)) { int e = errno; pthread_mutex_unlock(&g_map_lock); LOG("[RED] MapProcessMemory mprotect %#llx+%#llx errno=%d", (unsigned long long)dst, (unsigned long long)size, e); regs[0] = 0xD401; return 0; }
            dm_guest_write_prepare((void *)dst, size);
            memcpy((void *)dst, (void *)src, size);
            map_add(dst, size, src, 0x0B/*MappedMemory*/, 0);   // QueryMemory reports it; UnmapProcessMemory finds it
            pthread_mutex_unlock(&g_map_lock);
            { static _Atomic int nl; if (atomic_fetch_add(&nl, 1) < 16) LOG("MapProcessMemory %#llx <- %#llx +%#llx (snapshot)", (unsigned long long)dst, (unsigned long long)src, (unsigned long long)size); }
            regs[0] = 0; return 0;
        }
        // The alias is in place. The pages holding the host's own words get private copies inside it - the key page the loader installed, and any host
        // page outside the module's text - with one deliberate exception: the module's executable text stays shared. Writing text is the whole job of a
        // code mod (exl::hook::nx64::Hook stores its trampoline through the alias and then compares the two views), and pages that merely *contain* a
        // rewriter word are common: 3,190 of main's 13,375 text pages carry one of its 104,184 changed bytes, so sealing them would put each patch in a
        // copy, fail the comparison, and bring back the break the alias exists to remove. A mod that patches over a site the rewriter changed takes back
        // the file's own instruction, which is what the console lets it do; those pages are counted in the log line so a hook that stops working can be
        // traced to one instead of being invisible. A module with no changed-word list for its build is left shared as well.
        uint64_t ihead = slo - (uint64_t)(uintptr_t)smod->base;   // the image offset the aliased span starts at
        int own = 0, shared = 0, unknown = 0, seal_fail = 0;
        for (uint64_t o = 0; o + pg <= dalen; o += pg) {
            int r = dm_host_word_page(smod, ihead + o);
            if (r < 0) { unknown = 1; continue; }
            if (r != 1) continue;
            if (ihead + o < smod->text_end) { shared++; continue; }   // the module's own text: shared, as above
            if (plat_mem_alias_private(al, (uint64_t)(uintptr_t)slo, o, (size_t)pg)) seal_fail++;   // the page would stay writable through the alias
            else own++;
        }
        if (seal_fail) {   // hand out a map whose host-owned pages are writable, or none: the second. The alias at dst is removed, which leaves a hole in
                           // the guest's free window (it had reserved the range PROT_NONE, so the guest sees it unmade and can map it again), and the source
                           // keeps its pages, which are the memfd's now and still hold what the host put there
            int e = errno;
            munmap((void *)(uintptr_t)dlo, (size_t)dalen);
            pthread_mutex_unlock(&g_map_lock);
            LOG("[RED] MapProcessMemory %#llx <- %s+%#llx +%#llx refused: %d host-owned page(s) could not be made private (errno=%d)", (unsigned long long)dst, smod->name, (unsigned long long)ihead, (unsigned long long)size, seal_fail, e);
            regs[0] = 0xD401; return 0;
        }
        if (unknown) LOG("[RED] MapProcessMemory %#llx <- %#llx +%#llx: no changed-word list of %s's build %s, so the alias shares the rewriter's sites", (unsigned long long)dst, (unsigned long long)src, (unsigned long long)size, smod->name, smod->build_id);
        map_add(dst, size, src, 0x0B/*MappedMemory*/, 1);
        pthread_mutex_unlock(&g_map_lock);
        { static _Atomic int nl; if (atomic_fetch_add(&nl, 1) < 16) LOG("MapProcessMemory %#llx <- %s+%#llx +%#llx (alias, %d host page%s sealed, %d shared over a rewriter site%s)", (unsigned long long)dst, smod->name, (unsigned long long)ihead, (unsigned long long)size, own, own == 1 ? "" : "s", shared, shared == 1 ? "" : "s"); }
        regs[0] = 0; return 0;
    }
    case 0x75: {  // UnmapProcessMemory(dst X0, handle X1, src X2, size X3): the mapping goes away; the source keeps its own pages
        uint64_t dst = regs[0], hnd = regs[1], src = regs[2], size = regs[3];
        int self = !hnd || hnd == 0xffff8001;
        uint32_t result = !self ? 0xDC01 : (dst & 0xfff) || (size & 0xfff) ? 0xCC01
                        : size > UINT64_MAX - dst ? 0xD401
                        : dm_guest_as_contains(dst) && dm_guest_as_contains(dst + size - 1) ? 0 : 0xDC01;
        pthread_mutex_lock(&g_map_lock);
        int k = result ? 0 : map_find(dst, size), alias = 0;
        // The mapping is named by all three of its addresses: an unmap that disagrees about the source is not the one this table made (the entry
        // keeps the src the 0x74 that made it was given), and taking a mapping the caller did not make would pull pages out from under it
        if (!result && (!k || g_map[k - 1].base != dst || g_map[k - 1].size != size)) { result = 0xD401; }
        else if (!result && g_map[k - 1].src != src) { result = 0xD401; LOG("[RED] UnmapProcessMemory %#llx +%#llx names src %#llx, which mapped it here as %#llx: refused", (unsigned long long)dst, (unsigned long long)size, (unsigned long long)src, (unsigned long long)g_map[k - 1].src); }
        else if (!result) { alias = g_map[k - 1].alias; map_del(k - 1); }
        // An alias is a second mapping of the memfd, so it is removed (munmap): mprotect cannot drop a shared view, and the source's own mapping
        // stays under it because the move kept its address. A snapshot's pages are the mapping, so they are closed as before
        else if (!result && alias) {
            // Free the pages only when no remaining record names a range inside them. On a host whose pages are bigger than Horizon's the first group
            // of a page makes the mapping and the groups after it are records over it (alias 2), so an unmap must not take the shared page out from
            // under them; and the LAST unmap of that page - whoever was unmapped first, in either order - has to release it, or a page of a module
            // stays read-write forever and a later MapMemory at that address is refused against the host's own left-over mapping
            uint64_t mask = plat_page_size() - 1;
            uint64_t l = dst & ~mask, hn = ((dst + size + mask) & ~mask) - l;
            int others = 0;
            for (int i = 0; i < g_nmap; i++) if (g_map[i].alias && g_map[i].base < l + hn && g_map[i].base + g_map[i].size > l) others++;
            if (others) LOG("UnmapProcessMemory %#llx +%#llx leaves the host page %#llx+%#llx in place: %d other group(s) name a range inside it", (unsigned long long)dst, (unsigned long long)size, (unsigned long long)l, (unsigned long long)hn, others);
            else if (munmap((void *)l, (size_t)hn)) { LOG("[RED] UnmapProcessMemory munmap %#llx+%#llx errno=%d", (unsigned long long)l, (unsigned long long)hn, errno); result = 0xD401; }
        }
        else if (!result && mprotect((void *)dst, size, PROT_NONE)) { LOG("[RED] UnmapProcessMemory mprotect %#llx+%#llx errno=%d", (unsigned long long)dst, (unsigned long long)size, errno); result = 0xD401; }
        pthread_mutex_unlock(&g_map_lock);   // held across the removal: a concurrent map at the same dst must not open pages over the unmap
        { static _Atomic int nl; if (atomic_fetch_add(&nl, 1) < 8 || result) LOG("UnmapProcessMemory x0=%#llx x1=%#llx x2=%#llx x3=%#llx -> %s", (unsigned long long)regs[0], (unsigned long long)regs[1], (unsigned long long)regs[2], (unsigned long long)regs[3], result ? "refused" : "ok"); }
        regs[0] = result; return 0;
    }
    case 0x27: {  // OutputDebugString(str, len)
        if (g_flag.dbg) fprintf(stderr, "[guest] %.*s\n", (int)regs[1], (char *)regs[0]);
        regs[0] = 0; return 0;
    }
    case 0x29: {  // GetInfo(out*, id, handle, subid) → x1 = value
        uint64_t id = regs[1], v = 0;
        switch (id) {
        case I_CoreMask: v = 7; break;
        case I_PriorityMask: v = 0; break;
        case I_AliasAddr: v = (uint64_t)g_alias; break;   case I_AliasSize: v = g_alias_cap; break;
        case I_HeapAddr:  v = (uint64_t)g_heap;  break;   case I_HeapSize:  v = g_heap_cap;  break;
        case I_AslrAddr:  v = (uint64_t)g_as;    break;   case I_AslrSize:  v = g_reserve;   break;
        case I_StackAddr: v = (uint64_t)g_stack; break;   case I_StackSize: v = g_stack_cap; break;
        case I_TotalMem: case I_TotalNonSys: case I_UsedMem: case I_UsedNonSys: {
            pthread_mutex_lock(&g_map_lock);
            uint64_t used = g_heap_cur + DM_GAME_MEM_USED + big_bss_bytes();   // profile mem_used, 64 MB unless the game needs more (see mem_used in dm/games/README.md)
            // with mem_map_limit, the pages mapped in the alias region count too, as on Horizon (the limit in MapPhysicalMemory is the pool less this)
            if (DM_GAME_MEM_MAP_LIMIT) used += (uint64_t)atomic_load(&g_alias_mapped);
            // a reported total below the pool (reported_total, above): used memory is the true value; within 64 MiB of that total, the total is lifted to the pool for the session
            uint64_t rt = reported_total();
            if (rt < APP_POOL && used + REP_LIFT_MARGIN > rt) {
                atomic_store(&g_rep_total, APP_POOL);
                LOG("[mem] reported total lifted %.2f -> %.2f GB: Used %.2f GB; trigger GetInfo id %llu", rt / 1073741824.0, APP_POOL / 1073741824.0,
                    used / 1073741824.0, (unsigned long long)id);
            }
            v = id == I_TotalMem || id == I_TotalNonSys ? reported_total() : used;
            pthread_mutex_unlock(&g_map_lock); break;
        }
        // the system resource the NPDM declares (profile sys_resource; 32 MB without the key). The SDK's IsVirtualAddressMemoryEnabled is "total != 0": Big Brain Academy's nninitStartup
        // asks StandardAllocator for 60 GB of virtual address memory when it is, and sets a heap only when it is not (its NPDM declares none)
        case I_SysResTotal: v = DM_GAME_SYS_RESOURCE; break; case I_SysResUsed: v = DM_GAME_SYS_RESOURCE ? 0x400000 : 0; break;
        case I_DebuggerAttached: v = 0; break;
        case I_RandomEntropy: { uint64_t dm_entropy64(void); v = dm_entropy64(); break; }   // a deterministic stream when DM_DETCLOCK is on (hle_os.c)
        case I_ProgramId: { static uint64_t pid; if (!pid) { const char *e = getenv("DM_PROGRAM_ID"); pid = e ? strtoull(e, NULL, 16) : DM_GAME_PROGRAM_ID; } v = pid; break; }   // default from the game profile's program_id; DM_PROGRAM_ID=hex overrides
        case I_IsApplication: v = 1; break;
        // nn::os::GetFreeThreadCount (SDK 11+): the thread resource limit less the threads alive, as the kernel answers it (Atmosphère kern_svc_info.cpp). pm gives an application a limit of
        // 96 threads (pm_spec.cpp BaseApplicationThreads; a boost raises it to 256). Monster Train 2's Unity 2022.3 player creates a thread only when this is at least 1: the 0 it got here
        // left its main thread waiting at boot for a thread it never created (main+0x3e1ac4)
        case I_FreeThreadCount: { int thr_limit_used(void); int u = thr_limit_used(); v = u < 96 ? 96 - u : 0; break; }
        case I_UserExcAddr: { static _Alignas(0x1000) uint8_t ctx[0x1000]; v = (uint64_t)ctx; break; }   // user exception context area: newer SDKs' SetDyingMessageRegion writes to +0x1c0 (0 would write through a null pointer)
        // The kernel's page size (Switch 2 SDKs): nn::ro::ProtectRelro takes it as the alignment of the RELRO bounds (value − 1 as a mask, 0 aborts), the VammManager maps that much up front.
        // Horizon's pages are 4 KB, the alignment of every module's segments (Donkey Kong Bananza)
        case I_PageSize: v = 0x1000; break;
        // Horizon's other types (Atmosphère kern_svc_info.cpp), answered 0 as before they were named: no thread tick count, no SVC permission bits, no I/O region, and no extra alias
        // region size (SDK 18 and later ask for it; only a process created with the extra-size flag has one)
        case I_ThreadTickCount: case I_IsSvcPermitted: case I_IoRegionHint: case I_AliasExtraSize: v = 0; break;
        // The Switch 2's remote region: nnosInitialize builds nn::os::detail::RemoteRegionManager's address space allocator over [type 29, type 29 + type 30), and
        // nn::os::GetRemoteMemoryUsage returns types 31 and 32. The SDK's only user is the GPU driver's boot (nv::InitializeGraphics → nn::gs::sdk::BootGraphicsSystem →
        // BootWithRemoteMemory), which the host's own nv::InitializeGraphics replaces (dm/gfx/hle_nv.c), so the process has no remote region and no remote memory (Donkey Kong Bananza)
        case I_RemoteAddr: case I_RemoteSize: case I_RemoteUsage0: case I_RemoteUsage1: v = 0; break;
        default: { static uint8_t seen[64]; if (id < 64 && !seen[id]) { seen[id] = 1; LOG("[RED] svc GetInfo: unknown info type %llu (answered 0)", (unsigned long long)id); } v = 0; break; }
        }
        regs[0] = 0; regs[1] = v; return 0;
    }
    default:
        {   // every hit, not once per number: the caller names the intended semantics far more often than the number does (nx3 review 2026-11-26)
            module_t *mm = module_of((void *)orig_addr);
            char who[40]; if (regs[99]) guest_caller(regs, who, sizeof who, &(uint64_t){0});
            if (!g_seen[num & 0xff]) g_seen[num & 0xff] = 1;
            LOG("[RED] SVC %#x (placeholder returns success) at %s+%#llx caller %s: x0=%#llx x1=%#llx x2=%#llx x3=%#llx", num,
                mm ? mm->name : "?", (unsigned long long)orig_addr, (regs[99] ? who : ""),
                (unsigned long long)regs[0], (unsigned long long)regs[1], (unsigned long long)regs[2], (unsigned long long)regs[3]);
        }
        regs[0] = 0; return 0;
    }
}

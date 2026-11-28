// A second mapping of a range of this process's own memory, with protections of its own (plat.h: plat_mem_alias, plat_mem_alias_at).
//
// Linux and Android cannot alias private pages: mremap moves a mapping, it does not duplicate one, and a second mmap of the same anonymous
// memory would make fresh pages. So the range's pages are moved into an anonymous file (memfd) and mapped twice. After the move the original
// address keeps its bytes, its size and its per-range protections, and the second mapping is the same physical pages: a write through either
// is seen through the other. That is what a writable alias of a module's text needs (a cheat's code write while the game runs from those
// pages, hle_cheats.c alias_setup) and what Horizon's svc MapProcessMemory gives a guest (hle_svc.c case 0x74).
//
// The moved span is remembered with its fd kept open (plat_memalias_backing below), so a second alias of the same span - or of a sub-range
// of it - maps that same file again instead of moving the pages a second time: identity holds across repeated and nested aliases, and a
// repeated alias costs one mmap. A span that straddles two earlier ones is refused rather than moved twice.
//
// Two consequences a caller must know:
//   - the range becomes one mapping, so each original range's protection is put back afterwards; a kernel that will not mprotect one of them
//     leaves the span read-write, which the caller is told about (the game's text would then be writable), and this file cannot undo the move;
//   - the pages are page-cache pages of a tmpfs inode: reclaimable through zram as the anonymous pages they replaced were, not lost.
// The mapping shows in /proc/self/maps as /memfd:<name> (deleted), which is how a run log identifies an aliased module.
//
// LOCKING: a fixed destination is checked for live pages and then mapped MAP_FIXED. That is only safe while the caller holds the lock that
// owns the destination span (hle_svc.c holds g_map_lock across validate, move and map), because another thread mapping there in between
// would be overwritten. The same holds for the source: an alias of a span the guest is writing takes its bytes as of the copy.
#ifndef PLAT_MEMALIAS_H
#define PLAT_MEMALIAS_H
#include <errno.h>
#include <stdalign.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 1u
#endif
#ifndef MEMFD_ALLOW_SEALING
#define MEMFD_ALLOW_SEALING 2u
#endif

#define PLAT_MEMALIAS_RANGES 32   // a module image is a handful of ranges (text, ro, data, bss, the key page); a run that needs more fails and says so
#define PLAT_MEMALIAS_BACKING 96  // spans moved so far: a mod aliases a page-group per hook site and the guest's own MapMemory ranges
static struct { uint64_t base, len; int fd; } g_memalias[PLAT_MEMALIAS_BACKING];
static int g_memalias_n;

// The mappings covering [addr, addr+len), from /proc/self/maps, clipped to the range asked for (a guest MapProcessMemory names a page-group
// inside one big executable mapping, so the span need not start or end at a mapping boundary). -1 when part of it is not mapped at all.
static int plat_memalias_ranges(uint64_t addr, uint64_t len, uint64_t *start, uint64_t *end, int *prot) {
    FILE *f = fopen("/proc/self/maps", "re"); if (!f) return -1;
    char line[512]; int n = 0; uint64_t want_end = addr + len, cover = addr;
    while (fgets(line, sizeof line, f)) {
        unsigned long long a, b; char perm[5] = "";   // as plat_mem_region: aarch64 bionic makes uint64_t an unsigned long, so %llx needs its own type
        if (sscanf(line, "%llx-%llx %4s", &a, &b, perm) != 3 || b <= cover) continue;
        if (a > cover) { fclose(f); return -1; }      // a hole: part of the range is not mapped
        if (n >= PLAT_MEMALIAS_RANGES) { fclose(f); return -1; }
        uint64_t s = cover, e = b < want_end ? b : want_end;
        start[n] = s; end[n] = e;
        prot[n] = (perm[0] == 'r' ? PROT_READ : 0) | (perm[1] == 'w' ? PROT_WRITE : 0) | (perm[2] == 'x' ? PROT_EXEC : 0);
        n++; cover = e; if (cover >= want_end) break;
    }
    fclose(f);
    return cover == want_end ? n : -1;
}

// True when nothing live occupies [at, at+n): no mapping at all, or mappings that are all PROT_NONE. The guest's alias region is one PROT_NONE
// reservation (hle_svc.c mem_init), so opening pages the game reserved and never filled is what svc MapProcessMemory is for; clobbering pages
// in use is not. (MAP_FIXED_NOREPLACE cannot be used here: it refuses a PROT_NONE mapping too.)
static int plat_memalias_span_empty(uint64_t at, uint64_t n) {
    FILE *f = fopen("/proc/self/maps", "re"); if (!f) return 0;
    char line[512]; int live = 0;
    while (fgets(line, sizeof line, f)) {
        unsigned long long a, b; char perm[5] = "";
        if (sscanf(line, "%llx-%llx %4s", &a, &b, perm) != 3) continue;
        if (b <= at || a >= at + n) continue;
        if (perm[0] != '-' || perm[1] != '-' || perm[2] != '-') { live = 1; break; }
    }
    fclose(f);
    return !live;
}

// Write the span's bytes into the backing file. A range the guest cannot read (PROT_NONE) is opened read-write for the copy and put back with
// the rest afterwards: its bytes may be the game's own (it can write a page and then protect it), and mapping the file over it would zero them.
static int plat_memalias_stage(int fd, uint64_t a, uint64_t len, uint64_t *st, uint64_t *en, int *pr, int n, int wr_only) {
    (void)len;
    for (int i = 0; i < n; i++) {
        if (wr_only && !(pr[i] & PROT_WRITE)) continue;   // the second pass, right before the remap, covers the ranges a guest could write in
        int closed = !(pr[i] & PROT_READ);
        if (closed && mprotect((void *)(uintptr_t)st[i], (size_t)(en[i] - st[i]), PROT_READ | PROT_WRITE)) return -1;
        uint64_t at = st[i];
        while (at < en[i]) {   // in chunks: a module image is tens of MB and this must not need a buffer of its own
            size_t want = (size_t)(en[i] - at), chunk = want > (256u << 10) ? (256u << 10) : want;
            ssize_t w;
            do w = pwrite(fd, (const void *)(uintptr_t)at, chunk, (off_t)(at - a));
            while (w < 0 && errno == EINTR);
            if (w <= 0) { if (closed) mprotect((void *)(uintptr_t)st[i], (size_t)(en[i] - st[i]), pr[i]); return -1; }
            at += (uint64_t)w;
        }
        // Put the range back the moment its bytes are in the file: a range opened for the copy would otherwise stay read-write for the rest of the
        // span's staging, and any later failure (another range, the ftruncate, the remap) would leave it open with nobody left to close it
        if (closed && mprotect((void *)(uintptr_t)st[i], (size_t)(en[i] - st[i]), pr[i])) return -1;
    }
    return 0;
}

// Map [addr, addr+len) a second time. dst = NULL asks the kernel for any address (plat_mem_alias); dst != NULL asks for that exact one, which
// the caller must have reserved and must hold the lock for. Returns the new address, or NULL with errno set. The span's bytes and per-range
// protections are unchanged; after the first call for a span they are the backing file's pages rather than anonymous ones.
static void *plat_memalias_at(void *addr, size_t len, void *dst, const char *name) {
    uint64_t pg = (uint64_t)sysconf(_SC_PAGESIZE), a = (uint64_t)(uintptr_t)addr;
    if (!len || pg == 0 || (a & (pg - 1)) || (len & (pg - 1))) { errno = EINVAL; return NULL; }
    int fixed = dst && dst != MAP_FAILED;
    uint64_t want = fixed ? (uint64_t)(uintptr_t)dst : 0;
    if (fixed && !plat_memalias_span_empty(want, len)) { errno = EEXIST; return NULL; }

    // Already moved: a span inside an earlier one maps that file again, which is what keeps two live aliases of one module identical and what
    // makes a repeat cost one mmap instead of another copy. A span that only partly overlaps an earlier one is refused, not moved a second time:
    // the MAP_FIXED below would take the overlapping pages away from the live alias, whose writes would silently stop reaching the original.
    for (int i = 0; i < g_memalias_n; i++) {
        uint64_t b = g_memalias[i].base, e = b + g_memalias[i].len;
        if (a >= e || a + len <= b) continue;   // no overlap with this backing
        if (a < b || a + len > e) { errno = EEXIST; return NULL; }   // partly: the earlier alias would be cut in half
        void *p = mmap(dst, len, PROT_READ | PROT_WRITE, fixed ? (MAP_SHARED | MAP_FIXED) : MAP_SHARED,
                       g_memalias[i].fd, (off_t)(a - g_memalias[i].base));
        if (p == MAP_FAILED) return NULL;
        if (fixed && p != dst) { munmap(p, len); errno = EAGAIN; return NULL; }
        return p;
    }

    uint64_t st[PLAT_MEMALIAS_RANGES], en[PLAT_MEMALIAS_RANGES]; int pr[PLAT_MEMALIAS_RANGES];
    int n = plat_memalias_ranges(a, len, st, en, pr);
    if (n < 0) { errno = ENOENT; return NULL; }
    int fd = (int)syscall(SYS_memfd_create, name && *name ? name : "dm-alias", MFD_CLOEXEC);
    if (fd < 0) return NULL;
    void *alias = NULL;
    if (ftruncate(fd, (off_t)len) || plat_memalias_stage(fd, a, len, st, en, pr, n, 0)) goto out;
    // The bytes are staged before the span is moved, so anything the guest writes to a writable range in between is lost. Stage those ranges
    // again immediately before the remap: the open window is then a few instructions rather than a copy of the whole span. It is not zero -
    // a caller that cannot stop the game's threads (svc MapProcessMemory) cannot close it from here - so a write racing the move can still be
    // lost, which the caller logs. The cheat path is not exposed: it aliases before the guest starts.
    if (plat_memalias_stage(fd, a, len, st, en, pr, n, 1)) goto out;
    // The file replaces the span's pages in place. MAP_FIXED is deliberate: the ranges were just proven contiguous over exactly this span.
    if (mmap((void *)(uintptr_t)a, len, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0) != (void *)(uintptr_t)a) goto out;
    for (int i = 0; i < n; i++)
        if (mprotect((void *)(uintptr_t)st[i], (size_t)(en[i] - st[i]), pr[i])) {
            alias = NULL; goto out;   // errno is the mprotect's: the span keeps its bytes and address but is the file's now, possibly read-write
        }
    alias = mmap(dst, len, PROT_READ | PROT_WRITE, fixed ? (MAP_SHARED | MAP_FIXED) : MAP_SHARED, fd, 0);
    if (alias == MAP_FAILED) { alias = NULL; goto out; }
    if (fixed && alias != dst) { alias = NULL; errno = EAGAIN; goto out; }
    if (g_memalias_n < PLAT_MEMALIAS_BACKING) g_memalias[g_memalias_n++] = (typeof(g_memalias[0])){a, len, fd};   // the fd stays open: it is the identity
    else close(fd);   // no room to remember it: correct but a repeat of this span would move the pages again
    return alias;
out:
    { int e = errno; if (fd >= 0) close(fd); errno = e; }
    return alias;   // NULL, with the span's bytes and addresses intact (its pages are the file's from the MAP_FIXED on)
}

// Give [alias + off, alias + off + n) - a sub-range of an alias made by plat_memalias_at over the source span [a, a + ...) - pages of its own
// holding the same bytes. The guest can write them and the original keeps what the host put there: this is how a range that holds the host's
// own words (a module's key page, or a word patch_nso.py rewrote into an SVC or a TLS read, listed in <name>.changed.tsv) is aliased without
// handing the guest a writable view of host state. Reads still show the same bytes, so a mod's identity check passes; a write there is lost.
static int plat_memalias_private(void *alias, uint64_t a, uint64_t off, size_t n) {
    uint64_t pg = (uint64_t)sysconf(_SC_PAGESIZE);
    if (!n || !pg || (off | n) % pg) return -1;   // mmap and mprotect work in host pages, which are 16 KiB on some phones
    uint8_t *at = (uint8_t *)alias + off;
    void *p = mmap(at, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED | MAP_ANONYMOUS, -1, 0);
    if (p != at) return -1;
    memcpy(at, (const void *)(uintptr_t)(a + off), n);   // the original bytes, still readable (a key page is read-only, not gone)
    return 0;
}
#endif

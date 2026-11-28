// A second mapping of a range of this process's memory that shares its pages (dm/host/plat/plat_memalias.h: plat_memalias_at), which is what
// hle_cheats.c alias_setup needs on Android and what svc MapProcessMemory (hle_svc.c case 0x74) must give a guest. Linux only (memfd
// and /proc/self/maps). The test builds a module-shaped span - executable text, read-only data, read-write data and a
// PROT_NONE gap - aliases it, and then checks the four things the host depends on: the bytes are identical, the original protections survive
// the move, the guest's code still RUNS from the moved pages, and a write through the alias changes what runs.
// Run: make -C dm/host/tests alias (in `run` on a Linux host; on Android, build with the NDK clang and run it on the phone).
#define _GNU_SOURCE 1
#include "../plat/plat_memalias.h"
#include <sys/syscall.h>
#include <sys/wait.h>

static int fails, checks;
#define CHECK(c, ...) do { checks++; int ok_ = !!(c); fails += !ok_; printf("%s ", ok_ ? "PASS" : "FAIL"); \
    if (!ok_) { printf("(%d) ", __LINE__); printf(__VA_ARGS__); } printf("\n"); } while (0)

enum { TEXT = 0x4000, RODATA = 0x4000, GAP = 0x4000, DATA = 0x4000, TOTAL = TEXT + RODATA + GAP + DATA };
static uint8_t *g_base;

// Write "return v" at a pointer: the test patches code through the alias and runs it, which has to mean the same on both ISAs
static void patch_ret(void *p, int v) {
#if defined(__aarch64__)
    *(uint32_t *)p = 0x52800000u + ((uint32_t)(v & 0xFFFF) << 5);   // mov w0, #v
    *((uint32_t *)p + 1) = 0xd65f03c0;   // ret
#elif defined(__x86_64__)
    ((uint8_t *)p)[0] = 0xB8; ((uint8_t *)p)[1] = (uint8_t)v; ((uint8_t *)p)[2] = 0xC3;   // mov eax, v; ret
#endif
    __builtin___clear_cache((char *)p, (char *)p + 8);
}

// The span, laid out like a loaded module: r-x text at the start, r-- ro, a PROT_NONE hole, rw data at the end
static void make_module(void) {
    g_base = mmap(NULL, TOTAL, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (g_base == MAP_FAILED) { perror("mmap module"); exit(2); }
#if defined(__aarch64__)
    patch_ret(g_base, 7);
    memset(g_base + TEXT, 0xAB, 16);
    *(uint64_t *)(g_base + TEXT + RODATA + GAP) = 0x1122334455667788ull;
#elif defined(__x86_64__)
    memset(g_base + TEXT, 0xAB, 16);
    *(uint64_t *)(g_base + TEXT + RODATA + GAP) = 0x1122334455667788ull;
#endif
    if (mprotect(g_base, TEXT, PROT_READ | PROT_EXEC) ||
        mprotect(g_base + TEXT, RODATA, PROT_READ) ||
        mprotect(g_base + TEXT + RODATA, GAP, PROT_NONE) ||
        mprotect(g_base + TEXT + RODATA + GAP, DATA, PROT_READ | PROT_WRITE)) { perror("mprotect module"); exit(2); }
}

// The span's protections as the kernel has them, per quarter
static int prot_of(uint64_t at) {
    FILE *f = fopen("/proc/self/maps", "re"); if (!f) return -1;
    char line[512]; int r = -1;
    while (fgets(line, sizeof line, f)) {
        unsigned long long a, b; char p[5] = "";   // %llx needs its own type on aarch64 bionic (uint64_t is an unsigned long there)
        if (sscanf(line, "%llx-%llx %4s", &a, &b, p) != 3 || at < a || at >= b) continue;
        r = (p[0] == 'r' ? 4 : 0) | (p[1] == 'w' ? 2 : 0) | (p[2] == 'x' ? 1 : 0); break;
    }
    fclose(f); return r;
}

static int runs_seven(void) { return ((int (*)(void))g_base)(); }

// Can this kernel execute anonymous memory at all? A hardened one (the docker-desktop WSL distro, found here 2026-11-27: the call below dies
// with SIGSEGV after a successful mprotect read+exec) would fail the execute checks for a reason that has nothing to do with the alias, so they
// are asked once in a child process and skipped with a loud SKIP when the kernel refuses. The phone and a Linux host do execute.
static int anon_exec_ok(void) {
    static int seen = -1;
    if (seen >= 0) return seen;
    fflush(NULL);
    pid_t p = fork();
    if (p == 0) _exit(runs_seven() == 7 ? 0 : 1);
    int st = 1;
    if (p > 0) waitpid(p, &st, 0);
    seen = p > 0 && WIFEXITED(st) && !WEXITSTATUS(st);
    if (!seen) printf("note: this kernel will not execute anonymous memory; the checks that run guest code are skipped\n");
    return seen;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);   // a crash must still show which check was last (a test piping its output is fully buffered)
    make_module();
    int exec = anon_exec_ok();
    CHECK(!exec || runs_seven() == 7, "the text runs before the alias (the baseline the alias must not break)");
    CHECK(prot_of((uint64_t)(uintptr_t)g_base) == 5, "text is r-x");
    CHECK(prot_of((uint64_t)(uintptr_t)(g_base + TEXT)) == 4, "ro is r--");
    CHECK(prot_of((uint64_t)(uintptr_t)(g_base + TEXT + RODATA)) == 0, "the gap is inaccessible");

    void *al = plat_memalias_at(g_base, TOTAL, NULL, "t-alias");
    CHECK(al != NULL, "plat_memalias_at: %s", al ? "" : strerror(errno));
    if (!al) { printf("== alias: %d checks, %d failed (no alias) ==\n", checks, fails); return 1; }

    // bytes identical where they are readable
    CHECK(!memcmp(al, g_base, TEXT) && !memcmp((uint8_t *)al + TEXT, g_base + TEXT, RODATA) &&
          !memcmp((uint8_t *)al + TEXT + RODATA + GAP, g_base + TEXT + RODATA + GAP, DATA), "the alias shows the same bytes");
    CHECK(prot_of((uint64_t)(uintptr_t)g_base) == 5 && prot_of((uint64_t)(uintptr_t)(g_base + TEXT)) == 4 &&
          prot_of((uint64_t)(uintptr_t)(g_base + TEXT + RODATA)) == 0 &&
          prot_of((uint64_t)(uintptr_t)(g_base + TEXT + RODATA + GAP)) == 6,
          "the original's protections survived the move (r-x, r--, none, rw-)");
    CHECK(prot_of((uint64_t)(uintptr_t)al) == 6, "the alias itself is read+write");
    if (exec) CHECK(runs_seven() == 7, "the text still RUNS from the moved pages (an executable mapping of a memfd is allowed here)");
    else printf("SKIP the text still RUNS from the moved pages (no anonymous exec here)\n");

    // the point of it all: patch through the alias, execute the original
    patch_ret(al, 9);
    if (exec) CHECK(runs_seven() == 9, "a write through the alias changes what the ORIGINAL mapping executes");
    else printf("SKIP a write through the alias changes what the ORIGINAL executes (no anonymous exec here)\n");
    uint64_t *d = (uint64_t *)((uint8_t *)al + TEXT + RODATA + GAP);
    *d = 0xdeadbeefcafe1234ull;
    CHECK(*(uint64_t *)(g_base + TEXT + RODATA + GAP) == 0xdeadbeefcafe1234ull, "a data write through the alias shows in the original");
    *(uint64_t *)(g_base + TEXT + RODATA + GAP) = 0x5555111122223333ull;
    CHECK(*d == 0x5555111122223333ull, "and the other way round");

    // a write that straddles the last page of the span, the case a page-group boundary check is for
    memcpy((uint8_t *)al + TOTAL - 8, "\x01\x02\x03\x04\x05\x06\x07\x08", 8);
    CHECK(!memcmp(g_base + TOTAL - 8, "\x01\x02\x03\x04\x05\x06\x07\x08", 8), "a write at the span's end straddles into the original");

    // the fixed-destination form, which is what svc 0x74 needs: the guest picks the address
    void *win = mmap(NULL, TOTAL, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(win != MAP_FAILED, "a PROT_NONE window for the fixed alias");
    void *al2 = plat_memalias_at(g_base, TOTAL, win, "t-alias2");
    CHECK(al2 == win, "plat_memalias_at at a fixed address returns exactly that address (%s)", al2 == win ? "" : strerror(errno));
    CHECK(al2 && !memcmp(al2, g_base, TEXT), "the fixed alias shows the same bytes too");
    void *again = plat_memalias_at(g_base, TOTAL, win, "t-alias3");
    CHECK(again == NULL && errno == EEXIST, "a second alias at the same address is refused, not clobbered (errno %d %s)", errno, strerror(errno));

    // a range that is not mapped is refused rather than half-done
    void *hole = mmap(NULL, TOTAL * 2, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(hole != MAP_FAILED, "reserve a span with a hole in it");
    if (hole != MAP_FAILED) {
        munmap((uint8_t *)hole + TOTAL, TOTAL);   // the hole: [hole+TOTAL, hole+2*TOTAL) is unmapped
        void *bad = plat_memalias_at(hole, TOTAL * 2, NULL, "t-alias4");
        CHECK(bad == NULL && errno == ENOENT, "an unmapped span inside the range is refused (errno %d %s)", errno, strerror(errno));
    }

    // a page-group in the middle of one big mapping, which is exactly what svc MapProcessMemory asks for: the span need not be a mapping
    uint64_t pg = (uint64_t)sysconf(_SC_PAGESIZE); if (!pg) pg = 0x1000;
    uint8_t *big = mmap(NULL, (size_t)(3 * pg), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(big != MAP_FAILED, "a three-page mapping to alias one page of");
    if (big != MAP_FAILED) {
        memset(big, 0xCC, (size_t)(3 * pg));
        if (!mprotect(big, (size_t)(3 * pg), PROT_READ | PROT_EXEC)) {
            void *mid = plat_memalias_at(big + pg, (size_t)pg, NULL, "t-alias5");
            CHECK(mid != NULL, "a page-group inside one mapping is aliased (%s)", mid ? "" : strerror(errno));
            if (mid) {
                CHECK(!memcmp(mid, big + pg, (size_t)pg), "the partial alias shows the same bytes");
                *(uint32_t *)mid = 0x12345678;
                CHECK(*(uint32_t *)(big + pg) == 0x12345678, "a write through the partial alias shows in the original");
                // the aliased page is r-x again, so writing it HERE would fault: which is the invariant the whole design rests on (the game's
                // text is not writable; only the alias is). The read-back above is the proof the pages are shared
                CHECK(prot_of((uint64_t)(uintptr_t)(big + pg)) == 5, "the aliased page is back to r-x, so the original was never made writable");
                CHECK(prot_of((uint64_t)(uintptr_t)big) == 5 && prot_of((uint64_t)(uintptr_t)(big + 2 * pg)) == 5,
                      "the pages either side of the aliased one keep their own mapping and protection");
                munmap(mid, (size_t)pg);
            }
        } else printf("note: mprotect read+exec on the three-page map failed (%s)\n", strerror(errno));
        munmap(big, (size_t)(3 * pg));
    }

    // repeated and nested aliases of one span must still be the same pages (the backing file is reused, the span is not moved twice):
    // RwPages nests, and a cheat's alias of main lives beside a mod's aliases of parts of it
    void *al3 = plat_memalias_at(g_base, TOTAL, NULL, "t-alias6");
    CHECK(al3 != NULL, "a second alias of the same span (%s)", al3 ? "" : strerror(errno));
    if (al3) {
        patch_ret(al, 17);
        CHECK(!memcmp(al3, al, 8), "a write through the first alias shows in the second (one backing file, not two copies)");
        patch_ret(al3, 25);
        CHECK(!memcmp(al, al3, 8), "and the other way round");
        if (exec) CHECK(runs_seven() == 25, "and the original executes the second alias's write");
        else printf("SKIP and the original executes the second alias's write (no anonymous exec here)\n");
        // a sub-range of a moved span aliases from the same file too
        void *sub = plat_memalias_at(g_base + TEXT + RODATA + GAP, DATA, NULL, "t-alias7");
        CHECK(sub != NULL && !memcmp(sub, g_base + TEXT + RODATA + GAP, DATA), "a sub-range of a moved span shares its backing file");
        if (sub) { *(uint64_t *)sub = 0x0102030405060708ull; CHECK(*(uint64_t *)(g_base + TEXT + RODATA + GAP) == 0x0102030405060708ull, "and writes to it reach the original"); munmap(sub, DATA); }
        munmap(al3, TOTAL);
    }

    // the private overlay: the pages holding the host's own words, aliased so a guest write cannot reach them (hle_svc.c 0x74 uses this for a
    // module's key page and for a page-group that contains a word patch_nso.py rewrote)
    {
        uint8_t *kp = g_base + TEXT + RODATA + GAP;   // a page of data inside the span
        uint64_t before = *(uint64_t *)kp;
        CHECK(plat_memalias_private(al, (uint64_t)(uintptr_t)g_base, TEXT + RODATA + GAP, 0x1000) == 0, "a page of the alias made private");
        CHECK(!memcmp((uint8_t *)al + TEXT + RODATA + GAP, kp, 0x1000), "the overlaid page still reads the same as the original");
        *(uint64_t *)((uint8_t *)al + TEXT + RODATA + GAP) = 0xfeedface12345678ull;
        CHECK(*(uint64_t *)kp == before, "a write to the overlaid page does NOT reach the original (the host's bytes are safe)");
        *(uint64_t *)((uint8_t *)al + TEXT + RODATA + GAP + 0x2000) = 0x9988776655443322ull;   // past the overlaid page, still in the span
        CHECK(*(uint64_t *)(kp + 0x2000) == 0x9988776655443322ull, "the page after the overlaid one is still shared");
    }

    // A span that only partly overlaps one already moved is refused: a second move would take those pages away from the live alias, whose writes
    // would then stop reaching the original, and nothing the guest can ask for is worth that silently (Compass aliases a page-group and later a wider
    // range of the same module, which is exactly this shape)
    {
        errno = 0;
        void *part = plat_memalias_at(g_base + TOTAL - 0x2000, 0x4000, NULL, "t-part");
        CHECK(part == NULL && errno == EEXIST, "an alias overlapping only the end of a span already moved is refused (EEXIST)");
        if (part) munmap(part, 0x4000);
        uint8_t *dp = (uint8_t *)al + TEXT + RODATA + GAP + 0x3000;
        *dp = 0x5a;
        CHECK(g_base[TEXT + RODATA + GAP + 0x3000] == 0x5a, "and the alias made before it is still live afterwards (the refusal changed nothing)");
        CHECK(plat_memalias_private(al, (uint64_t)(uintptr_t)g_base, 0x800, 0x1000) == -1, "a private overlay is refused below the host's page size");
    }

    // letting go of the alias must leave the game's own mapping intact (the ~RwPages path)
    CHECK(munmap(al, TOTAL) == 0, "unmap the first alias");
    if (exec) CHECK(runs_seven() == 25, "the original still runs after the alias is gone (with the last write through it)");
    else printf("SKIP the original still runs after the alias is gone (no anonymous exec here)\n");
    if (al2) munmap(al2, TOTAL);
    if (win != MAP_FAILED) munmap(win, TOTAL);
    CHECK(prot_of((uint64_t)(uintptr_t)g_base) == 5, "the original's protection is still r-x at the end");

    printf("== alias: %d checks, %d failed ==\n", checks, fails);
    return fails != 0;
}

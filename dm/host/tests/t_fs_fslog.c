// DM_FSLOG on an image mount (hle_fs.c fslog_init, fslog_img_open): a game on a .nup package or a RomFS image reads through image entries, not descriptors,
// and its reads must be named in the log like a folder game's. The log used to stay unopened for them: fslog_init() ran only on the folder branch of
// h_fs_OpenFile, and the image branch returned before it, so fslog_img_open() found g_fslog NULL and never kept a path.
// fslog_init() latches once per process, so this is a binary of its own: DM_FSLOG is set before the first open, and nothing else here opens a file first.
// The image is the hand-written DMROMFS1 layout of t_fs.c ("RomFS image"): /data/a = "hello", /data/b an empty directory, /data/c = "xy".
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "../hle_fs.c"

struct dm_flags g_flag;
uint64_t g_t0_ns;
uint64_t now_ns(void) { return 0; }
void dm_guest_write_prepare(void *a, size_t n) { (void)a; (void)n; }

static int checks, fails;
#define CHECK(c, text) do { checks++; int ok = !!(c); fails += !ok; printf("%s %s\n", ok ? "PASS" : "FAIL", text); } while (0)

static int log_has(const char *path, const char *want) {   // a TSV line whose second column is want
    FILE *f = fopen(path, "r"); char l[512], key[600]; int found = 0;
    if (!f) return 0;
    snprintf(key, sizeof key, "\t%s\t", want);
    while (fgets(l, sizeof l, f)) if (strstr(l, key)) found = 1;
    fclose(f); return found;
}

int main(void) {
    char root[1024], img[1100], log[1100];
    const char *tmp = getenv("TMPDIR");
    snprintf(root, sizeof root, "%s/t_fs_fslog.XXXXXX", tmp ? tmp : "/tmp");
    if (!mkdtemp(root)) { perror("mkdtemp"); return 2; }
    snprintf(img, sizeof img, "%s/rom.img", root); snprintf(log, sizeof log, "%s/fslog.tsv", root);

    uint8_t b[32 + 7 + 5 * 24 + 7] = {0}; uint64_t hd[3] = {39, 5 * 24 + 7, 5};
    img_ent e[5] = {{1, 1, 0, 0, 0, 0}, {2, 3, 0, 4, 0, 0}, {32, 5, 4, 1, 1, 0}, {5, 0, 5, 1, 0, 0}, {37, 2, 6, 1, 1, 0}};
    memcpy(b, "DMROMFS1", 8); memcpy(b + 8, hd, sizeof hd); memcpy(b + 32, "helloxy", 7); memcpy(b + 39, e, sizeof e); memcpy(b + 39 + sizeof e, "dataabc", 7);
    { FILE *f = fopen(img, "wb"); if (!f) { perror("fopen"); return 2; } fwrite(b, 1, sizeof b, f); fclose(f); }

    setenv("DM_ROMFS", img, 1); setenv("DM_FSLOG", log, 1); unsetenv("DM_ROMFS_OVERLAY");   // before the first open: fslog_init() reads it once
    CHECK(h_fs_MountRom("rom", NULL, 0) == RES_OK && g_nmnt > 0 && g_mnt[0].img, "mount the image (an image mount, not a folder)");

    uint64_t h = 0; size_t n = 0; char got[16] = {0};
    CHECK(h_fs_OpenFile(&h, "rom:/data/a", MODE_READ) == RES_OK && IMG_H(FH_IN(h)), "open a file of the image: the handle is an image entry");
    CHECK(access(log, F_OK) == 0, "DM_FSLOG's file exists after an open of an image file (it was never created)");
    CHECK(h_fs_ReadFile(&n, h, 0, got, 5) == RES_OK && n == 5 && !memcmp(got, "hello", 5), "read it");
    h_fs_CloseFile(h);
    CHECK(h_fs_OpenFile(&h, "rom:/data/c", MODE_READ) == RES_OK && h_fs_ReadFile(&n, h, 0, got, 2) == RES_OK && n == 2, "read a second file");
    h_fs_CloseFile(h);

    fflush(NULL);   // the log is line-buffered; this is for the check below, not a crutch for the host
    CHECK(log_has(log, "rom:/data/a"), "the log names the first image file by the path it was opened with");
    CHECK(log_has(log, "rom:/data/c"), "and the second");
    CHECK(!log_has(log, "?"), "no read of an image file is logged as \"?\"");

    unlink(log); unlink(img); rmdir(root);
    printf("== fs log on an image mount: %d checks, %d failed ==\n", checks, fails);
    return fails != 0;
}

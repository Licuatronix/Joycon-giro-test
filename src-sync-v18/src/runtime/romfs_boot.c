/* RomFS set-up on the launcher thread, before game entry. See o2n/romfs_io.h. */

#include <switch.h>

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "o2n/config.h"
#include "o2n/dlc.h"
#include "o2n/gfx.h"
#include "o2n/ipc.h"
#include "o2n/log.h"
#include "o2n/reclaim.h"
#include "o2n/romfs_io.h"
#include "o2n/rstb.h"
#include "zstd.h"
#include "o2n/util.h"

/* Files and folders; files past O2N_ROMFS_OPEN_AT_BOOT are opened when first
   read, so this bounds only the walk's and the image's memory (some MiB). */
#define ROMFS_MAX_ENTRIES 32768
#define CHECK_BYTES 64

static O2nRomfsImage g_img;
static O2nRomfsHandle *g_handles;
static FsFile *g_files;
static O2nIpcRomStorage g_storage;
static const char **g_names;
static O2nRomfsFileStat *g_fstat;
/* The overlay pack (o2n/romfs.h): its file object and the ranges served. */
static FsFile g_ovl_file;
static O2nRovl *g_ovl;
/* Files in parts (o2n/romfs.h): their file objects, handles and sizes. */
static FsFile *g_part_files;
static O2nRomfsHandle *g_part_handles;
static uint64_t *g_part_sizes;
/* Files opened when first read (o2n/romfs_io.h): their state, and the card
   path of the romfs folder. */
static O2nRomfsLazy *g_lazy;
static char *g_root;

typedef struct {
    O2nRomfsEntry *e;
    uint8_t *nparts; /* per entry: its parts, 0 for one file */
    uint32_t parts;  /* all entries' parts */
    uint32_t n;
    bool full;
    const char *const *hide; /* paths left out (game.ini romfs_hide) */
    uint32_t nhide;
    bool hit[O2N_ROMFS_HIDE_MAX];
} Walk;

/* Index of the romfs_hide path equal to rel, or -1. Called for every file and
   directory, so a directory path leaves out its whole subtree. */
static int hide_index(const Walk *w, const char *rel)
{
    for (uint32_t i = 0; i < w->nhide; i++) {
        if (strcmp(w->hide[i], rel) == 0) {
            return (int)i;
        }
    }
    return -1;
}

/* A folder of parts (o2n/romfs.h): their count and summed size. Every name
   in it must be a part, from 0 without a gap, none empty. */
static bool parts_scan(const char *path, uint32_t *count, uint64_t *total)
{
    DIR *d = opendir(path);
    if (!d) {
        O2N_ERR("romfs: cannot list %s", path);
        return false;
    }
    uint64_t seen = 0;
    int top = -1;
    bool ok = true;
    *total = 0;
    struct dirent *de;
    while (ok && (de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
            continue;
        }
        char full[O2N_PATH_MAX + O2N_ROMFS_PATH_MAX + 8];
        struct stat st;
        int k = o2n_romfs_part_index(de->d_name);
        int fl = snprintf(full, sizeof(full), "%s/%s", path, de->d_name);
        if (k < 0 || fl < 0 || (size_t)fl >= sizeof(full) || stat(full, &st) != 0 ||
            !S_ISREG(st.st_mode) || st.st_size <= 0) {
            O2N_ERR("romfs: %s does not belong in a folder of parts (only the files 0 to %u, "
                    "none empty)",
                    full, O2N_ROMFS_PART_MAX - 1);
            ok = false;
            break;
        }
        seen |= 1ull << k;
        top = k > top ? k : top;
        *total += (uint64_t)st.st_size;
    }
    closedir(d);
    if (ok && (top < 0 || seen != (top == 63 ? ~0ull : (1ull << (top + 1)) - 1))) {
        O2N_ERR("romfs: %s: the parts must be 0 to n without a gap", path);
        ok = false;
    }
    *count = ok ? (uint32_t)(top + 1) : 0;
    return ok;
}

/* Adds everything under root/rel (rel "" for the root itself). */
static bool walk(Walk *w, const char *root, const char *rel)
{
    char path[O2N_PATH_MAX];
    snprintf(path, sizeof(path), "%s%s%s", root, rel[0] ? "/" : "", rel);
    DIR *d = opendir(path);
    if (!d) {
        O2N_ERR("romfs: cannot list %s", path);
        return false;
    }
    bool ok = true, empty = true;
    struct dirent *de;
    while (ok && (de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
            continue;
        }
        empty = false;
        char child[O2N_ROMFS_PATH_MAX + 1], full[O2N_PATH_MAX + O2N_ROMFS_PATH_MAX + 2];
        int n = snprintf(child, sizeof(child), "%s%s%s", rel, rel[0] ? "/" : "", de->d_name);
        int fn = snprintf(full, sizeof(full), "%s/%s", root, child);
        struct stat st;
        if (n < 0 || (size_t)n >= sizeof(child) || fn < 0 || (size_t)fn >= sizeof(full) ||
            stat(full, &st) != 0) {
            O2N_ERR("romfs: cannot read %s", full);
            ok = false;
            break;
        }
        /* A folder of parts is the file it stands for. */
        size_t base = S_ISDIR(st.st_mode) ? o2n_romfs_parts_base(de->d_name) : 0;
        if (base) {
            child[n - (strlen(de->d_name) - base)] = 0;
        }
        int hi = hide_index(w, child);
        if (hi >= 0) {
            w->hit[hi] = true;
            O2N_INFO("romfs: left out %s%s (game.ini romfs_hide); the game finds it missing",
                     child, S_ISDIR(st.st_mode) && !base ? "/ and everything under it" : "");
            continue;
        }
        if (base) {
            uint32_t np;
            uint64_t total;
            if (w->n >= ROMFS_MAX_ENTRIES) {
                w->full = true;
                ok = false;
            } else if ((ok = parts_scan(full, &np, &total))) {
                w->e[w->n].path = strdup(child);
                w->e[w->n].size = total;
                w->e[w->n].dir = false;
                w->nparts[w->n] = (uint8_t)np;
                w->parts += np;
                ok = w->e[w->n++].path != NULL;
                O2N_INFO("romfs: %s is stored in %u parts, 0x%lx bytes in all", child, np,
                         (unsigned long)total);
            }
        } else if (S_ISDIR(st.st_mode)) {
            ok = walk(w, root, child);
        } else if (w->n >= ROMFS_MAX_ENTRIES) {
            w->full = true;
            ok = false;
        } else {
            w->e[w->n].path = strdup(child);
            w->e[w->n].size = (uint64_t)st.st_size;
            w->e[w->n].dir = false;
            ok = w->e[w->n++].path != NULL;
        }
    }
    closedir(d);
    if (ok && empty && rel[0]) {
        if (w->n >= ROMFS_MAX_ENTRIES) {
            w->full = true;
            return false;
        }
        w->e[w->n].path = strdup(rel);
        w->e[w->n].size = 0;
        w->e[w->n].dir = true;
        ok = w->e[w->n++].path != NULL;
    }
    return ok;
}

/* The raw read path against stdio, on the first file with enough bytes. */
static bool self_check(const char *root, const Walk *w)
{
    for (uint32_t i = 0; i < w->n; i++) {
        if (w->e[i].dir || w->nparts[i] || w->e[i].size < CHECK_BYTES ||
            (g_lazy && g_lazy[i].lazy)) {
            continue;
        }
        uint8_t *raw = (uint8_t *)malloc(CHECK_BYTES), want[CHECK_BYTES];
        char full[O2N_PATH_MAX];
        snprintf(full, sizeof(full), "%s/%s", root, w->e[i].path);
        FILE *f = fopen(full, "rb");
        bool have = f && fread(want, 1, CHECK_BYTES, f) == CHECK_BYTES;
        if (f) {
            fclose(f);
        }
        uint64_t got = 0;
        uint32_t rc = raw ? o2n_romfs_file_read(&g_handles[i], 0, (uint64_t)(uintptr_t)raw,
                                                CHECK_BYTES, &got)
                          : 1;
        bool same = have && rc == 0 && got == CHECK_BYTES && memcmp(raw, want, CHECK_BYTES) == 0;
        O2N_INFO("romfs: raw read check on %s: result 0x%x, %lu bytes, %s", w->e[i].path, rc,
                 (unsigned long)got, same ? "same as stdio" : "DIFFERENT from stdio");
        free(raw);
        return same;
    }
    O2N_INFO("romfs: no file of %u bytes to check the raw read path with", CHECK_BYTES);
    return true;
}

/* Closing for others: reads O2N_ROMFS_LAZY_OPEN + 2 files opened at their
   first read, entry first first, so the last ones close the least recently
   read; then entry first again, against stdio's bytes (want). All of them
   are closed after. */
static bool sweep_check(const Walk *w, uint32_t first, uint8_t *raw, const uint8_t *want)
{
    uint32_t opens0, closes0, opens1, closes1, n = 0, failed = 0;
    o2n_romfs_io_lazy_counts(&opens0, &closes0);
    for (uint32_t i = first; i < w->n && n < O2N_ROMFS_LAZY_OPEN + 2; i++) {
        if (!g_lazy[i].lazy || w->e[i].size == 0) {
            continue;
        }
        uint64_t len = w->e[i].size < CHECK_BYTES ? w->e[i].size : CHECK_BYTES;
        failed += o2n_romfs_io_read_file(i, 0, (uint64_t)(uintptr_t)raw, len) != 0;
        n++;
    }
    uint32_t rc = o2n_romfs_io_read_file(first, 0, (uint64_t)(uintptr_t)raw, CHECK_BYTES);
    o2n_romfs_io_lazy_counts(&opens1, &closes1);
    bool same = rc == 0 && memcmp(raw, want, CHECK_BYTES) == 0;
    for (uint32_t i = 0; i < w->n; i++) {
        if (g_lazy[i].lazy) {
            o2n_romfs_io_lazy_close(i);
        }
    }
    /* With more files than slots, at least the first one went. */
    bool full = n == O2N_ROMFS_LAZY_OPEN + 2;
    O2N_INFO("romfs: closing for others, checked: %u files read (%u failed), %u opened, %u closed "
             "for others; the first read again: 0x%x, %s",
             n, failed, opens1 - opens0, closes1 - closes0, rc,
             same ? "same as stdio" : "DIFFERENT from stdio");
    return failed == 0 && same && (!full || closes1 - closes0 >= 2);
}

/* Opening at the first read against stdio, on the first file opened so with
   enough bytes: read (opens it), closed, read again (opens it again); then
   sweep_check. */
static bool lazy_check(const char *root, const Walk *w)
{
    for (uint32_t i = 0; i < w->n; i++) {
        if (!g_lazy[i].lazy || w->e[i].size < CHECK_BYTES) {
            continue;
        }
        uint8_t *raw = (uint8_t *)malloc(2 * CHECK_BYTES), want[CHECK_BYTES];
        char full[O2N_PATH_MAX];
        snprintf(full, sizeof(full), "%s/%s", root, w->e[i].path);
        FILE *f = fopen(full, "rb");
        bool have = f && fread(want, 1, CHECK_BYTES, f) == CHECK_BYTES;
        if (f) {
            fclose(f);
        }
        uint32_t rc1 = 1, rc2 = 1, obj = 0, left = 1;
        if (raw) {
            rc1 = o2n_romfs_io_read_file(i, 0, (uint64_t)(uintptr_t)raw, CHECK_BYTES);
            obj = g_lazy[i].object;
            o2n_romfs_io_lazy_close(i);
            left = g_lazy[i].object;
            rc2 = o2n_romfs_io_read_file(i, 0, (uint64_t)(uintptr_t)raw + CHECK_BYTES,
                                         CHECK_BYTES);
            o2n_romfs_io_lazy_close(i);
        }
        bool same = have && rc1 == 0 && rc2 == 0 && obj != 0 && left == 0 &&
                    memcmp(raw, want, CHECK_BYTES) == 0 &&
                    memcmp(raw + CHECK_BYTES, want, CHECK_BYTES) == 0;
        O2N_INFO("romfs: opening at the first read, checked on %s: object %u, read 0x%x, closed, "
                 "read again 0x%x; %s",
                 w->e[i].path, obj, rc1, rc2, same ? "same as stdio" : "DIFFERENT from stdio");
        if (same) {
            same = sweep_check(w, i, raw, want);
        }
        free(raw);
        return same;
    }
    O2N_INFO("romfs: no file of %u bytes to check opening at the first read with", CHECK_BYTES);
    return true;
}

static void free_walk(Walk *w)
{
    for (uint32_t i = 0; i < w->n; i++) {
        free((void *)w->e[i].path);
    }
    free(w->e);
    free(w->nparts);
}

/* Opens the parts of entry i (path is the card path of the file they stand
   for) from g_part_*[*next] on, and checks their sizes add up. */
static bool open_parts(FsFileSystem *sd, const char *path, const Walk *w, uint32_t i,
                       uint32_t *next)
{
    uint32_t first = *next;
    uint64_t sum = 0;
    for (uint32_t k = 0; k < w->nparts[i]; k++) {
        char pp[FS_MAX_PATH];
        int pl = snprintf(pp, sizeof(pp), "%s%s/%u", path, O2N_ROMFS_PARTS_SUFFIX, k);
        FsFile *f = &g_part_files[first + k];
        s64 size = 0;
        Result rc = pl > 0 && (size_t)pl < sizeof(pp) ? fsFsOpenFile(sd, pp, FsOpenMode_Read, f)
                                                      : MAKERESULT(Module_Libnx, LibnxError_BadInput);
        if (R_SUCCEEDED(rc)) {
            ++*next;
            rc = fsFileGetSize(f, &size);
        }
        if (R_FAILED(rc)) {
            O2N_ERR("romfs: open %s: 0x%x; not served", pp, rc);
            return false;
        }
        g_part_handles[first + k].session = f->s.session;
        g_part_handles[first + k].object = f->s.object_id;
        g_part_sizes[first + k] = (uint64_t)size;
        sum += (uint64_t)size;
    }
    if (sum != w->e[i].size) {
        O2N_ERR("romfs: the parts of %s add up to 0x%lx bytes now, 0x%lx when listed; not served",
                path, (unsigned long)sum, (unsigned long)w->e[i].size);
        return false;
    }
    g_handles[i].session = g_part_handles[first].session;
    g_handles[i].object = g_part_handles[first].object;
    g_handles[i].nparts = w->nparts[i];
    g_handles[i].parts = &g_part_handles[first];
    g_handles[i].part_sizes = &g_part_sizes[first];
    return true;
}

/* The whole RomFS as one image built on the PC (tools/host/o2n_romfs_image.c, from the same
   romfs.c): the folder <romfs>.o2n-image next to the romfs folder, holding its parts 0, 1, ...
   (FAT32 holds files below 4 GiB). Served as it is, without listing the romfs folder: for a game of
   more files than the walk takes (ROMFS_MAX_ENTRIES) or than a FAT32 folder holds (about 65536
   slots, three or more for a long name). romfs_hide does not apply to it; movies.pack does
   (image_overlay_start). */
#define IMAGE_SUFFIX O2N_ROMFS_IMAGE_SUFFIX
static FsFile g_image_files[O2N_ROMFS_PART_MAX];
static O2nRomfsHandle g_image_parts[O2N_ROMFS_PART_MAX];
static uint64_t g_image_sizes[O2N_ROMFS_PART_MAX];
static uint32_t g_image_nparts;
static uint64_t g_image_size;
static uint32_t g_image_err_logged;

/* movies.pack over the image: ranges at absolute image offsets, sorted, not overlapping. */
typedef struct {
    uint64_t at, length, data; /* data: in the pack; IMAGE_SRC_MEM: an address */
    uint32_t src;              /* index into g_image_src, or IMAGE_SRC_MEM */
} ImageOvl;
#define IMAGE_SRC_MEM UINT32_MAX
static ImageOvl *g_image_ovl;
static uint32_t g_image_novl;
static O2nRomfsHandle g_image_src[1u + O2N_MOD_MAX]; /* movies.pack, then the mods' packs */
static uint64_t g_image_virt; /* the end of the mods' files, placed after the image; or 0 */
static uint64_t g_image_ovl_bytes;

static uint32_t image_read_raw(uint64_t off, uint64_t addr, uint64_t size);

/* Reads [off, off + size) of the image, the ranges of movies.pack from the pack. */
static uint32_t image_read(uint64_t off, uint64_t addr, uint64_t size)
{
    const ImageOvl *ov = __atomic_load_n(&g_image_ovl, __ATOMIC_ACQUIRE);
    const uint64_t end = g_image_virt ? g_image_virt : g_image_size;
    if (!ov || off > end || size > end - off) {
        return image_read_raw(off, addr, size);
    }
    uint64_t done = 0;
    while (done < size) {
        uint64_t at = off + done, n = size - done;
        const ImageOvl *hit = NULL;
        /* The first range that ends past at: the ranges are sorted and do
           not overlap, and a pack may hold thousands (EVT105). */
        uint32_t lo = 0, hi = g_image_novl;
        while (lo < hi) {
            uint32_t mid = lo + (hi - lo) / 2;
            if (ov[mid].at + ov[mid].length <= at) {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }
        if (lo < g_image_novl) {
            if (ov[lo].at <= at) {
                hit = &ov[lo];
            } else if (ov[lo].at - at < n) {
                n = ov[lo].at - at; /* the image's own bytes up to the range */
            }
        }
        uint32_t rc;
        if (!hit && at >= g_image_size) {
            o2n_memset((void *)(uintptr_t)(addr + done), 0, n); /* between two files of the mods */
            done += n;
            continue;
        }
        if (!hit) {
            if (n > g_image_size - at) {
                n = g_image_size - at;
            }
            rc = image_read_raw(at, addr + done, n);
            if (rc) {
                return rc;
            }
            done += n;
            continue;
        }
        uint64_t in = at - hit->at;
        if (hit->length - in < n) {
            n = hit->length - in;
        }
        uint64_t got = 0;
        if (hit->src == IMAGE_SRC_MEM) {
            o2n_memcpy((void *)(uintptr_t)(addr + done), (const void *)(uintptr_t)(hit->data + in), n);
            done += n;
            continue;
        }
        rc = o2n_romfs_file_read(&g_image_src[hit->src], hit->data + in, addr + done, n, &got);
        if (rc || got == 0) {
            if (__atomic_fetch_add(&g_image_err_logged, 1, __ATOMIC_RELAXED) < 8) {
                O2N_ERR("romfs image: %s read at 0x%lx (0x%lx bytes): 0x%x, %lu read",
                        O2N_ROVL_NAME, (unsigned long)(hit->data + in), (unsigned long)n, rc,
                        (unsigned long)got);
            }
            return rc ? rc : O2N_FS_RC_OUT_OF_RANGE;
        }
        __atomic_add_fetch(&g_image_ovl_bytes, got, __ATOMIC_RELAXED);
        done += got;
    }
    return 0;
}

/* image_read as the O2nIpcRomStorage read (o2n/ipc.h), which has a context
   since v0.1.6 (DLC images); the game's image needs none. */
static uint32_t image_storage_read(void *ctx, uint64_t off, uint64_t addr, uint64_t size)
{
    (void)ctx;
    return image_read(off, addr, size);
}

static uint32_t image_read_raw(uint64_t off, uint64_t addr, uint64_t size)
{
    if (off > g_image_size || size > g_image_size - off) {
        if (__atomic_fetch_add(&g_image_err_logged, 1, __ATOMIC_RELAXED) < 8) {
            O2N_ERR("romfs image: a read of [0x%lx, +0x%lx) runs past its end (0x%lx)",
                    (unsigned long)off, (unsigned long)size, (unsigned long)g_image_size);
        }
        return O2N_FS_RC_OUT_OF_RANGE;
    }
    uint64_t done = 0;
    while (done < size) {
        uint32_t k;
        uint64_t in, left, got = 0;
        if (!o2n_romfs_part_at(g_image_sizes, g_image_nparts, off + done, &k, &in, &left)) {
            return O2N_FS_RC_OUT_OF_RANGE;
        }
        uint64_t n = size - done < left ? size - done : left;
        uint32_t rc = o2n_romfs_file_read(&g_image_parts[k], in, addr + done, n, &got);
        if (rc || got == 0) {
            if (__atomic_fetch_add(&g_image_err_logged, 1, __ATOMIC_RELAXED) < 8) {
                O2N_ERR("romfs image: IFile Read of part %u at 0x%lx (0x%lx bytes): 0x%x, %lu read",
                        k, (unsigned long)in, (unsigned long)n, rc, (unsigned long)got);
            }
            return rc ? rc : O2N_FS_RC_OUT_OF_RANGE;
        }
        done += got;
    }
    return 0;
}

/* 1: the image is served; 0: there is one, and it cannot be served; -1: there is none. */
static int image_start(const char *dir, const char *dev)
{
    char path[FS_MAX_PATH];
    struct stat st;
    int pl = snprintf(path, sizeof(path), "%s%s", dir, O2N_ROMFS_IMAGE_SUFFIX);
    if (pl < 0 || (size_t)pl >= sizeof(path) || stat(path, &st) != 0 || !S_ISDIR(st.st_mode)) {
        return -1;
    }
    u64 t0 = armGetSystemTick();
    uint32_t np;
    uint64_t total;
    FsFileSystem *sd = fsdevGetDeviceFileSystem("sdmc");
    if (!sd || !parts_scan(path, &np, &total)) {
        O2N_ERR("romfs image: %s cannot be read; not served", path);
        return 0;
    }
    for (uint32_t k = 0; k < np; k++) {
        char pp[FS_MAX_PATH];
        snprintf(pp, sizeof(pp), "%s/%u", path + strlen(dev), k);
        s64 size = 0;
        Result rc = fsFsOpenFile(sd, pp, FsOpenMode_Read, &g_image_files[k]);
        if (R_SUCCEEDED(rc)) {
            rc = fsFileGetSize(&g_image_files[k], &size);
        }
        if (R_FAILED(rc)) {
            O2N_ERR("romfs image: open %s: 0x%x; not served", pp, rc);
            for (uint32_t j = 0; j <= k && j < np; j++) {
                if (serviceIsActive(&g_image_files[j].s)) {
                    fsFileClose(&g_image_files[j]);
                }
            }
            return 0;
        }
        g_image_parts[k].session = g_image_files[k].s.session;
        g_image_parts[k].object = g_image_files[k].s.object_id;
        g_image_sizes[k] = (uint64_t)size;
    }
    g_image_nparts = np;
    g_image_size = total;
    /* The header's first word is its own size (0x50): a cheap check that part 0 is an image. */
    uint8_t head[16] = {0};
    if (image_read(0, (uint64_t)(uintptr_t)head, sizeof(head)) != 0 || head[0] != 0x50 ||
        head[1] || head[2] || head[3]) {
        O2N_ERR("romfs image: %s/0 does not start with a RomFS header; not served", path);
        return 0;
    }
    g_storage.size = g_image_size;
    g_storage.read = image_storage_read;
    g_storage.ctx = NULL;
    o2n_ipc_set_rom_storage(&g_storage);
    O2N_INFO("romfs image: %s, %u parts, 0x%lx bytes, %lu ms; served for fsp-srv 200 (the romfs "
             "folder is not listed)",
             path, np, (unsigned long)total,
             (unsigned long)(armTicksToNs(armGetSystemTick() - t0) / 1000000));
    return 1;
}

/* Whether rel, or a folder above it, is left out by romfs_hide (a packed
   RomFS's index lists only files and empty folders); logs a hide path the
   first time it matches. */
static bool pack_hidden(Walk *w, const char *rel)
{
    for (uint32_t i = 0; i < w->nhide; i++) {
        size_t n = strlen(w->hide[i]);
        if (strncmp(rel, w->hide[i], n) == 0 && (rel[n] == 0 || rel[n] == '/')) {
            if (!w->hit[i]) {
                w->hit[i] = true;
                O2N_INFO("romfs: left out %s%s (game.ini romfs_hide); the game finds it missing",
                         w->hide[i], rel[n] ? "/ and everything under it" : "");
            }
            return true;
        }
    }
    return false;
}

/* A packed RomFS's index (o2n/romfs.h) into w: its files and empty folders,
   each file's offset in the data into *bases, the data parts into ix. */
static bool pack_read(const char *index, Walk *w, uint64_t **bases, O2nRomfsPackIndex *ix)
{
    FILE *f = fopen(index, "rb");
    if (f) {
        setvbuf(f, NULL, _IONBF, 0); /* one read, not one per KiB (newlib's 1 KiB buffer) */
    }
    struct stat st;
    size_t len = f && fstat(fileno(f), &st) == 0 && st.st_size > 0 ? (size_t)st.st_size : 0;
    uint8_t *d = len ? (uint8_t *)malloc(len) : NULL;
    bool ok = d && fread(d, 1, len, f) == len;
    if (f) {
        fclose(f);
    }
    char err[160] = "";
    if (!ok) {
        O2N_ERR("romfs: cannot read %s; not served", index);
        free(d);
        return false;
    }
    if (o2n_romfs_pack_open(d, len, ix, err, sizeof(err)) != 0) {
        O2N_ERR("romfs: %s: %s; not served", index, err);
        free(d);
        return false;
    }
    uint32_t cap = ix->count ? ix->count : 1;
    w->e = (O2nRomfsEntry *)calloc(cap, sizeof(O2nRomfsEntry));
    w->nparts = (uint8_t *)calloc(cap, 1);
    *bases = (uint64_t *)calloc(cap, sizeof(uint64_t));
    if (!w->e || !w->nparts || !*bases) {
        O2N_ERR("romfs: out of memory for %u entries; not served", ix->count);
        free(d);
        return false;
    }
    O2nRomfsPackItem it;
    int r;
    while ((r = o2n_romfs_pack_next(d, len, ix, &it, err, sizeof(err))) == 1) {
        char *path = (char *)malloc(it.path_len + 1);
        if (!path) {
            snprintf(err, sizeof(err), "out of memory");
            r = -1;
            break;
        }
        memcpy(path, it.path, it.path_len);
        path[it.path_len] = 0;
        if (pack_hidden(w, path)) {
            free(path);
            continue;
        }
        w->e[w->n].path = path;
        w->e[w->n].size = it.size;
        w->e[w->n].dir = it.dir;
        (*bases)[w->n++] = it.offset;
    }
    free(d);
    if (r != 0) {
        O2N_ERR("romfs: %s: %s; not served", index, err);
        return false;
    }
    return true;
}

/* Opens the data parts of the packed RomFS in folder pack (card path) and
   points every file's handle at them, at its offset in the data. */
static bool pack_open(FsFileSystem *sd, const char *pack, const O2nRomfsPackIndex *ix,
                      const Walk *w, const uint64_t *bases, uint32_t *opened)
{
    for (uint32_t k = 0; k < ix->parts; k++) {
        char pp[FS_MAX_PATH];
        int pl = snprintf(pp, sizeof(pp), "%s/%u", pack, k);
        FsFile *f = &g_part_files[k];
        s64 size = 0;
        Result rc = pl > 0 && (size_t)pl < sizeof(pp) ? fsFsOpenFile(sd, pp, FsOpenMode_Read, f)
                                                      : MAKERESULT(Module_Libnx, LibnxError_BadInput);
        if (R_SUCCEEDED(rc)) {
            ++*opened;
            rc = fsFileGetSize(f, &size);
        }
        if (R_FAILED(rc) || (uint64_t)size != ix->sizes[k]) {
            O2N_ERR("romfs: data part %s: 0x%x, 0x%lx bytes, the index says 0x%lx; not served", pp,
                    rc, (unsigned long)size, (unsigned long)ix->sizes[k]);
            return false;
        }
        g_part_handles[k].session = f->s.session;
        g_part_handles[k].object = f->s.object_id;
        g_part_sizes[k] = ix->sizes[k];
    }
    for (uint32_t i = 0; i < w->n; i++) {
        if (w->e[i].dir) {
            continue;
        }
        g_handles[i].session = g_part_handles[0].session;
        g_handles[i].object = g_part_handles[0].object;
        g_handles[i].nparts = ix->parts;
        g_handles[i].parts = g_part_handles;
        g_handles[i].part_sizes = g_part_sizes;
        g_handles[i].base = bases[i];
    }
    return true;
}

/* The packed read path against stdio, on the first file whose first
   CHECK_BYTES lie in one data part (pack: the folder, "sdmc:/..."). */
static bool pack_check(const char *pack, const Walk *w, const uint64_t *bases,
                       const O2nRomfsPackIndex *ix)
{
    for (uint32_t i = 0; i < w->n; i++) {
        uint32_t k;
        uint64_t in, left;
        if (w->e[i].dir || w->e[i].size < CHECK_BYTES ||
            !o2n_romfs_part_at(ix->sizes, ix->parts, bases[i], &k, &in, &left) ||
            left < CHECK_BYTES) {
            continue;
        }
        uint8_t *raw = (uint8_t *)malloc(CHECK_BYTES), want[CHECK_BYTES];
        char full[O2N_PATH_MAX + 16];
        snprintf(full, sizeof(full), "%s/%u", pack, k);
        FILE *f = fopen(full, "rb");
        bool have = f && fseek(f, (long)in, SEEK_SET) == 0 && fread(want, 1, CHECK_BYTES, f) == CHECK_BYTES;
        if (f) {
            fclose(f);
        }
        o2n_romfs_io_set(&g_img, g_handles, g_names, NULL);
        uint32_t rc = raw ? o2n_romfs_io_read_file(i, 0, (uint64_t)(uintptr_t)raw, CHECK_BYTES) : 1;
        bool same = have && rc == 0 && memcmp(raw, want, CHECK_BYTES) == 0;
        O2N_INFO("romfs: packed read check on %s (part %u at 0x%lx): result 0x%x, %s",
                 w->e[i].path, k, (unsigned long)in, rc,
                 same ? "same as stdio" : "DIFFERENT from stdio");
        free(raw);
        return same;
    }
    O2N_INFO("romfs: no file of %u bytes to check the packed read path with", CHECK_BYTES);
    return true;
}

bool o2n_romfs_start(const char *dir, const char *const *hide, uint32_t nhide)
{
    if (!dir || !dir[0]) {
        O2N_INFO("romfs: the dump has no romfs folder; fsp-srv 200 goes to the service");
        return false;
    }
    const char *dev = "sdmc:";
    if (strncmp(dir, dev, strlen(dev)) != 0) {
        O2N_ERR("romfs: %s is not on the SD card; not served", dir);
        return false;
    }
    int im = image_start(dir, dev);
    if (im >= 0) {
        return im == 1;
    }
    u64 t0 = armGetSystemTick();
    Walk w = {0};
    w.hide = hide;
    w.nhide = nhide < O2N_ROMFS_HIDE_MAX ? nhide : O2N_ROMFS_HIDE_MAX;
    /* A packed RomFS beside the folder's name is served in its place. */
    char pack[O2N_PATH_MAX], index[O2N_PATH_MAX + 16];
    snprintf(pack, sizeof(pack), "%s%s", dir, O2N_ROMFS_PACK_SUFFIX);
    snprintf(index, sizeof(index), "%s/%s", pack, O2N_ROMFS_PACK_INDEX);
    struct stat ist;
    bool packed = stat(index, &ist) == 0;
    uint64_t *bases = NULL;
    O2nRomfsPackIndex ix = {0};
    char err[160] = "";
    if (packed) {
        if (!pack_read(index, &w, &bases, &ix)) {
            free(bases);
            free_walk(&w);
            return false;
        }
    } else {
        w.e = (O2nRomfsEntry *)calloc(ROMFS_MAX_ENTRIES, sizeof(O2nRomfsEntry));
        w.nparts = (uint8_t *)calloc(ROMFS_MAX_ENTRIES, 1);
        if (!w.e || !w.nparts) {
            O2N_ERR("romfs: out of memory; not served");
            free_walk(&w);
            return false;
        }
        if (!walk(&w, dir, "")) {
            if (w.full) {
                O2N_ERR("romfs: more than %u files and folders; not served (a packed RomFS has "
                        "no such limit: scripts/sdftp.py push-romfs --pack)",
                        ROMFS_MAX_ENTRIES);
            }
            free_walk(&w);
            return false;
        }
    }
    for (uint32_t i = 0; i < w.nhide; i++) {
        if (!w.hit[i]) {
            O2N_ERR("romfs: romfs_hide %s matches nothing in %s", w.hide[i], packed ? pack : dir);
        }
    }
    if (o2n_romfs_build(w.e, w.n, &g_img, err, sizeof(err)) != 0) {
        O2N_ERR("romfs: %s; not served", err);
        free(bases);
        free_walk(&w);
        return false;
    }
    FsFileSystem *sd = fsdevGetDeviceFileSystem("sdmc");
    g_handles = (O2nRomfsHandle *)calloc(w.n ? w.n : 1, sizeof(O2nRomfsHandle));
    g_files = (FsFile *)calloc(w.n && !packed ? w.n : 1, sizeof(FsFile));
    uint32_t np = packed ? ix.parts : w.parts ? w.parts : 1, parts_open = 0;
    g_part_files = (FsFile *)calloc(np, sizeof(FsFile));
    g_part_handles = (O2nRomfsHandle *)calloc(np, sizeof(O2nRomfsHandle));
    g_part_sizes = (uint64_t *)calloc(np, sizeof(uint64_t));
    /* More files (and parts) than O2N_ROMFS_OPEN_AT_BOOT: the rest are
       opened when first read, as objects of the SD card's domain session,
       by their path in the folder (the read log's names). */
    uint32_t want = 0;
    for (uint32_t i = 0; !packed && i < w.n; i++) {
        want += w.e[i].dir ? 0 : w.nparts[i] ? w.nparts[i] : 1;
    }
    bool lazy = want > O2N_ROMFS_OPEN_AT_BOOT;
    if (lazy) {
        g_lazy = (O2nRomfsLazy *)calloc(w.n ? w.n : 1, sizeof(O2nRomfsLazy));
        g_root = strdup(dir + strlen(dev));
    }
    /* For the read log and those opens: each file's path, the walk's until
       the romfs is served, and its counters. Without them the reads are
       only counted in total. */
    g_names = (const char **)calloc(w.n ? w.n : 1, sizeof(char *));
    g_fstat = (O2nRomfsFileStat *)calloc(w.n ? w.n : 1, sizeof(O2nRomfsFileStat));
    if (g_names && g_fstat) {
        for (uint32_t i = 0; i < w.n; i++) {
            g_names[i] = w.e[i].path;
        }
    } else {
        if (!lazy) {
            O2N_ERR("romfs: out of memory for the per-file read log; reads are counted in total");
        }
        free(g_names);
        free(g_fstat);
        g_names = NULL;
        g_fstat = NULL;
    }
    bool ok = sd && g_handles && g_files && g_part_files && g_part_handles && g_part_sizes &&
              (!lazy || (g_lazy && g_root && g_names));
    if (ok && lazy && sd->s.object_id == 0) {
        O2N_ERR("romfs: %u files, and the SD card's session is not a domain to open those past "
                "%u on; not served",
                want, O2N_ROMFS_OPEN_AT_BOOT);
        ok = false;
    } else if (!ok) {
        O2N_ERR("romfs: %s; not served", sd ? "out of memory" : "no SD card file system");
    }
    uint32_t opened = 0, later = 0;
    if (ok && packed) {
        ok = pack_open(sd, pack + strlen(dev), &ix, &w, bases, &parts_open);
        opened = parts_open;
    }
    for (uint32_t i = 0; ok && !packed && i < w.n; i++) {
        if (w.e[i].dir) {
            continue;
        }
        char path[FS_MAX_PATH];
        snprintf(path, sizeof(path), "%s/%s", dir + strlen(dev), w.e[i].path);
        if (w.nparts[i]) {
            ok = open_parts(sd, path, &w, i, &parts_open);
            opened += ok ? w.nparts[i] : 0;
            continue;
        }
        if (lazy && opened >= O2N_ROMFS_OPEN_AT_BOOT) {
            g_lazy[i].lazy = 1;
            g_lazy[i].part = -1;
            g_lazy[i].name = w.e[i].path;
            g_handles[i].lazy = &g_lazy[i];
            later++;
            continue;
        }
        Result rc = fsFsOpenFile(sd, path, FsOpenMode_Read, &g_files[i]);
        if (R_FAILED(rc)) {
            O2N_ERR("romfs: open %s: 0x%x; not served", path, rc);
            ok = false;
            break;
        }
        g_handles[i].session = g_files[i].s.session;
        g_handles[i].object = g_files[i].s.object_id;
        if (opened++ == 0) {
            O2N_INFO("romfs: file objects on session 0x%x (own handle %u), first object %u",
                     g_files[i].s.session, g_files[i].s.own_handle, g_files[i].s.object_id);
        }
    }
    if (ok && !(packed ? pack_check(pack, &w, bases, &ix) : self_check(dir, &w))) {
        O2N_ERR("romfs: the raw read path does not match stdio; not served");
        ok = false;
    }
    if (ok && lazy) {
        o2n_romfs_io_set_lazy(g_lazy, sd->s.session, sd->s.object_id, g_root);
        o2n_romfs_io_set(&g_img, g_handles, g_names, NULL);
        if (!lazy_check(dir, &w)) {
            O2N_ERR("romfs: opening files at their first read does not work; not served");
            ok = false;
        }
    }
    if (!ok) {
        o2n_romfs_io_set(NULL, NULL, NULL, NULL);
        o2n_romfs_io_set_lazy(NULL, 0, 0, NULL);
        free(g_lazy);
        free(g_root);
        free(g_names); /* its paths are the walk's */
        free(g_fstat);
        g_lazy = NULL;
        g_root = NULL;
        g_names = NULL;
        g_fstat = NULL;
        for (uint32_t i = 0; g_files && !packed && i < w.n; i++) {
            if (!w.e[i].dir && serviceIsActive(&g_files[i].s)) {
                fsFileClose(&g_files[i]);
            }
        }
        for (uint32_t k = 0; g_part_files && k < parts_open; k++) {
            fsFileClose(&g_part_files[k]);
        }
        free(g_files);
        free(g_handles);
        free(g_part_files);
        free(g_part_handles);
        free(g_part_sizes);
        g_files = NULL;
        g_handles = NULL;
        g_part_files = NULL;
        g_part_handles = NULL;
        g_part_sizes = NULL;
        o2n_romfs_free(&g_img);
        free(bases);
        free_walk(&w);
        return false;
    }
    free(bases);
    /* The names take the walk's paths over. */
    for (uint32_t i = 0; g_names && i < w.n; i++) {
        w.e[i].path = NULL;
    }
    free_walk(&w);
    o2n_romfs_io_set(&g_img, g_handles, g_names, g_fstat);
    g_storage.size = g_img.size;
    g_storage.read = o2n_romfs_io_read;
    g_storage.ctx = o2n_romfs_io_base();
    o2n_ipc_set_rom_storage(&g_storage);
    char more[96] = "";
    if (later) {
        snprintf(more, sizeof(more), " (%u more opened at their first read, at most %u at once)",
                 later, O2N_ROMFS_LAZY_OPEN);
    } else if (packed) {
        snprintf(more, sizeof(more), " (the data parts of the packed RomFS in %s%s)", "romfs",
                 O2N_ROMFS_PACK_SUFFIX);
    }
    O2N_INFO("romfs: %u files, %u directories, image 0x%lx bytes (metadata 0x%x at 0x%lx), "
             "%u files open%s, %lu ms; served for fsp-srv 200",
             g_img.file_count, g_img.dir_count, (unsigned long)g_img.size, g_img.meta_size,
             (unsigned long)g_img.meta_offset, opened, more,
             (unsigned long)(armTicksToNs(armGetSystemTick() - t0) / 1000000));
    return true;
}

/* The image file of entry e (its size), or NULL. */
static const O2nRomfsFile *file_of_entry(uint32_t e)
{
    for (uint32_t j = 0; j < g_img.file_count; j++) {
        if (g_img.files[j].entry == e) {
            return &g_img.files[j];
        }
    }
    return NULL;
}

/* Whether range r (file entry e) still holds the bytes the pack was made
   over: the file's size and the hash of the range's first bytes. */
static bool overlay_check(const O2nRovlEntry *r, uint32_t e, uint8_t *buf)
{
    const O2nRomfsFile *f = file_of_entry(e);
    if (!f || f->size != r->file_size) {
        O2N_ERR("romfs: %s: %s is 0x%lx bytes, the pack was made for 0x%lx; its range at "
                "+0x%lx is left out",
                O2N_ROVL_NAME, r->path, (unsigned long)(f ? f->size : 0),
                (unsigned long)r->file_size, (unsigned long)r->offset);
        return false;
    }
    uint64_t n = r->length < O2N_ROVL_CHECK ? r->length : O2N_ROVL_CHECK;
    uint32_t rc = o2n_romfs_io_read_file(e, r->offset, (uint64_t)(uintptr_t)buf, n);
    if (rc || o2n_fnv64(O2N_FNV64_INIT, buf, n) != r->check) {
        O2N_ERR("romfs: %s: the bytes of %s at +0x%lx are not the ones the pack was made over "
                "(read 0x%x); the range is left out",
                O2N_ROVL_NAME, r->path, (unsigned long)r->offset, rc);
        return false;
    }
    return true;
}

/* The image's directory and file tables and their hash tables, read whole
   for the overlay's lookups: from the card a lookup takes several reads, and
   a pack may name thousands of files (EVT105: 11616). */
#define IMAGE_TABS_MAX (48u << 20)
typedef struct {
    uint8_t *hash[2], *tab[2]; /* [0] directories, [1] files */
    uint64_t hashn[2], tab_size[2], data;
} ImageTabs;

static void image_tabs_free(ImageTabs *t)
{
    for (int k = 0; k < 2; k++) {
        free(t->hash[k]);
        free(t->tab[k]);
        t->hash[k] = t->tab[k] = NULL;
    }
}

/* False, with err set, if the header is not readable, the tables are past
   IMAGE_TABS_MAX together, or there is no memory for them. */
static bool image_tabs_load(ImageTabs *t, char *err, size_t errsz)
{
    memset(t, 0, sizeof(*t));
    uint8_t h[0x50];
    if (image_read_raw(0, (uint64_t)(uintptr_t)h, sizeof(h)) != 0) {
        snprintf(err, errsz, "the image's header is not readable");
        return false;
    }
    uint64_t at[4], sz[4];
    for (int k = 0; k < 4; k++) {
        at[k] = o2n_rd64(h + 0x08 + 0x10 * k);
        sz[k] = o2n_rd64(h + 0x10 + 0x10 * k);
    }
    t->data = o2n_rd64(h + 0x48);
    uint64_t all = 0;
    for (int k = 0; k < 4; k++) {
        if (sz[k] > IMAGE_TABS_MAX || (all += sz[k]) > IMAGE_TABS_MAX) {
            snprintf(err, errsz, "the image's tables are over %u MiB", IMAGE_TABS_MAX >> 20);
            return false;
        }
    }
    if (sz[0] < 4 || sz[2] < 4) {
        snprintf(err, errsz, "the image has no hash tables");
        return false;
    }
    /* Header order: directory hash, directories, file hash, files. */
    uint8_t **dst[4] = {&t->hash[0], &t->tab[0], &t->hash[1], &t->tab[1]};
    for (int k = 0; k < 4; k++) {
        *dst[k] = (uint8_t *)malloc(sz[k] ? sz[k] : 1);
        if (!*dst[k] || (sz[k] && image_read_raw(at[k], (uint64_t)(uintptr_t)*dst[k], sz[k]))) {
            snprintf(err, errsz, "%s %lu KiB of the image's tables",
                     *dst[k] ? "cannot read" : "no memory for", (unsigned long)(sz[k] >> 10));
            image_tabs_free(t);
            return false;
        }
    }
    t->hashn[0] = sz[0] / 4;
    t->hashn[1] = sz[2] / 4;
    t->tab_size[0] = sz[1];
    t->tab_size[1] = sz[3];
    return true;
}

/* A file of the image by its path (relative, '/' between names): its data's
   offset in the image and its size, through the image's own hash tables. */
static bool image_find_entry(const ImageTabs *t, const char *path, uint64_t *at, uint64_t *size,
                             uint32_t *entry)
{
    uint32_t parent = 0; /* the root's entry */
    const char *p = path;
    for (;;) {
        const char *slash = strchr(p, '/');
        size_t len = slash ? (size_t)(slash - p) : strlen(p);
        if (!len || len > 0x300) {
            return false;
        }
        const int file = !slash;
        const uint8_t *tab = t->tab[file];
        const uint64_t tab_size = t->tab_size[file];
        uint32_t head = file ? 0x20 : 0x18, next_at = file ? 24 : 16;
        uint32_t b = o2n_romfs_hash(parent, p, len) % (uint32_t)t->hashn[file];
        uint32_t eo = o2n_rd32(t->hash[file] + (uint64_t)b * 4);
        bool found = false;
        for (uint32_t steps = 0; eo != O2N_ROMFS_EMPTY && steps < 4096; steps++) {
            if ((uint64_t)eo + head > tab_size) {
                return false;
            }
            const uint8_t *e = tab + eo;
            if (o2n_rd32(e) == parent && o2n_rd32(e + head - 4) == len &&
                len <= tab_size - eo - head && memcmp(e + head, p, len) == 0) {
                if (file) {
                    *at = t->data + o2n_rd64(e + 8);
                    *size = o2n_rd64(e + 16);
                    if (entry) {
                        *entry = eo;
                    }
                    return true;
                }
                parent = eo;
                found = true;
                break;
            }
            eo = o2n_rd32(e + next_at);
        }
        if (!found) {
            return false;
        }
        p = slash + 1;
    }
}

static bool image_find(const ImageTabs *t, const char *path, uint64_t *at, uint64_t *size)
{
    return image_find_entry(t, path, at, size, NULL);
}

static int image_ovl_cmp(const void *a, const void *b)
{
    const ImageOvl *x = a, *y = b;
    return x->at < y->at ? -1 : x->at > y->at;
}

/* movies.pack for a game served from its image (o2n/romfs.h): each range is
   found by its file's path in the image and checked as for the folder. All
   of its ranges are served, or none: a pack can hold a size table lowered
   for the files it carries (EVT105's texture cut), and the table without
   its files, or the files without it, would not match the game's reads. */
static void image_overlay_start(const char *path)
{
    const char *dev = "sdmc:";
    FsFileSystem *sd = fsdevGetDeviceFileSystem("sdmc");
    struct stat st;
    if (!sd || strncmp(path, dev, strlen(dev)) != 0 || stat(path, &st) != 0) {
        return;
    }
    const u64 t0 = armGetSystemTick();
    s64 size = 0;
    Result rc = fsFsOpenFile(sd, path + strlen(dev), FsOpenMode_Read, &g_ovl_file);
    if (R_SUCCEEDED(rc)) {
        rc = fsFileGetSize(&g_ovl_file, &size);
    }
    if (R_FAILED(rc)) {
        O2N_ERR("romfs image: open %s: 0x%x; the game's own bytes are served", path, rc);
        return;
    }
    /* The entry table's size from the header, up to O2N_ROVL_IMAGE_MAX
       entries (o2n_rovl_parse refuses a count past that). */
    uint8_t head[O2N_ROVL_HEADER];
    u64 got = 0;
    uint32_t count = 0;
    if (size >= (s64)O2N_ROVL_HEADER &&
        R_SUCCEEDED(fsFileRead(&g_ovl_file, 0, head, sizeof(head), FsReadOption_None, &got)) &&
        got == sizeof(head)) {
        count = o2n_rd32(head + 8);
    }
    const uint32_t room = count < O2N_ROVL_IMAGE_MAX ? count : O2N_ROVL_IMAGE_MAX;
    size_t tab = O2N_ROVL_HEADER + (size_t)room * O2N_ROVL_ENTRY;
    if ((uint64_t)size < tab) {
        tab = (size_t)size;
    }
    uint8_t *buf = (uint8_t *)malloc(tab > O2N_ROVL_CHECK ? tab : O2N_ROVL_CHECK);
    O2nRovlEntry *ents = (O2nRovlEntry *)calloc(room ? room : 1, sizeof(O2nRovlEntry));
    ImageOvl *ov = (ImageOvl *)calloc(room ? room : 1, sizeof(ImageOvl));
    char err[128] = "";
    int n = -1;
    if (buf && ents && ov &&
        R_SUCCEEDED(fsFileRead(&g_ovl_file, 0, buf, tab, FsReadOption_None, &got)) &&
        got == tab) {
        n = o2n_rovl_parse(buf, tab, (uint64_t)size, ents, O2N_ROVL_IMAGE_MAX, err, sizeof(err));
    } else {
        snprintf(err, sizeof(err), "cannot read its entry table (%u entries)", count);
    }
    ImageTabs tabs;
    if (n > 0 && !image_tabs_load(&tabs, err, sizeof(err))) {
        n = -1;
    }
    uint32_t kept = 0;
    uint64_t bytes = 0;
    for (int i = 0; i < n; i++) {
        uint64_t at = 0, fsize = 0;
        if (!image_find(&tabs, ents[i].path, &at, &fsize)) {
            O2N_ERR("romfs image: %s names %s, which the image does not have; left out",
                    O2N_ROVL_NAME, ents[i].path);
            continue;
        }
        if (fsize != ents[i].file_size || ents[i].offset > fsize ||
            ents[i].length > fsize - ents[i].offset) {
            O2N_ERR("romfs image: %s: %s is 0x%lx bytes, the pack was made for 0x%lx; left out",
                    O2N_ROVL_NAME, ents[i].path, (unsigned long)fsize,
                    (unsigned long)ents[i].file_size);
            continue;
        }
        uint64_t c = ents[i].length < O2N_ROVL_CHECK ? ents[i].length : O2N_ROVL_CHECK;
        if (image_read_raw(at + ents[i].offset, (uint64_t)(uintptr_t)buf, c) != 0 ||
            o2n_fnv64(O2N_FNV64_INIT, buf, c) != ents[i].check) {
            O2N_ERR("romfs image: %s: the bytes of %s at +0x%lx are not the ones the pack was "
                    "made over; left out",
                    O2N_ROVL_NAME, ents[i].path, (unsigned long)ents[i].offset);
            continue;
        }
        ov[kept++] = (ImageOvl){at + ents[i].offset, ents[i].length, ents[i].data, 0};
        bytes += ents[i].length;
    }
    if (n > 0) {
        image_tabs_free(&tabs);
    }
    free(ents);
    free(buf);
    qsort(ov, kept, sizeof(*ov), image_ovl_cmp);
    for (uint32_t i = 1; i < kept && n >= 0; i++) {
        if (ov[i - 1].at + ov[i - 1].length > ov[i].at) {
            snprintf(err, sizeof(err), "two ranges overlap in the image");
            n = -1;
        }
    }
    if (n > 0 && kept < (uint32_t)n) {
        snprintf(err, sizeof(err), "%u of its %d ranges were left out, so none is served",
                 (uint32_t)n - kept, n);
        n = -1;
    }
    const unsigned long ms = (unsigned long)(armTicksToNs(armGetSystemTick() - t0) / 1000000ull);
    if (n < 0) {
        O2N_ERR("romfs image: %s: %s; the game's own bytes are served (%lu ms)", path, err, ms);
    }
    if (n <= 0) {
        fsFileClose(&g_ovl_file);
        free(ov);
        return;
    }
    g_image_src[0] =
        (O2nRomfsHandle){.session = g_ovl_file.s.session, .object = g_ovl_file.s.object_id};
    g_image_novl = kept;
    __atomic_store_n(&g_image_ovl, ov, __ATOMIC_RELEASE);
    O2N_INFO("romfs image: %s: %u of %d ranges are served from it (0x%lx bytes; checked in %lu "
             "ms)",
             O2N_ROVL_NAME, kept, n, (unsigned long)bytes, ms);
}

/* RomFS mods over an o2n-image (o2n/romfs_io.h): LayeredFS-style folders
   games/<game>/mods/<mod>/romfs/<path>. The original image is untouched:
   its metadata tables are copied to memory and patched there (an
   overridden file's entry points at the mod file's bytes, appended past
   the image end in the virtual storage; a new file or folder gets an
   entry appended to the tables and linked into the hash chain and its
   parent), the header served points at the patched tables, and reads
   are served piecewise: header and tables from memory, mod bytes from
   the card (opened when first read), everything else from the image
   (movies.pack ranges included; a mod wins over them because the guest
   reads the mod's appended offset, never the original range). Mods are
   indexed once at boot; nothing scans the card per read. Any failure
   leaves the original image served, with a log line. */
#define MODS_MAX_FILES 16384u
#define MODS_MAX_DIRS 4096u
typedef struct {
    char *rel;       /* path in the RomFS */
    char *lazy_name; /* <mod>/romfs/<rel>, relative to the mods folder */
    char *mod;
    uint64_t size;
    uint64_t at; /* virtual storage offset of its bytes */
    uint8_t *mem; /* bytes in RAM instead of on the card (the grown size table) */
    O2nRomfsLazy lazy;
    uint8_t seen;
} ModFile;
static ModFile *g_mod_files;
static uint32_t g_nmod_files;
static uint8_t *g_mods_meta;
static uint64_t g_mods_meta_at, g_mods_meta_len, g_mods_size;
static uint8_t g_mods_header[0x50];
static char *g_mods_root;
static uint32_t g_mods_err_logged;

static uint32_t mods_read(uint64_t off, uint64_t addr, uint64_t size)
{
    if (off > g_mods_size || size > g_mods_size - off) {
        if (__atomic_fetch_add(&g_mods_err_logged, 1, __ATOMIC_RELAXED) < 8) {
            O2N_ERR("mods: a read of [0x%lx, +0x%lx) runs past the virtual image end (0x%lx)",
                    (unsigned long)off, (unsigned long)size, (unsigned long)g_mods_size);
        }
        return O2N_FS_RC_OUT_OF_RANGE;
    }
    uint64_t done = 0;
    while (done < size) {
        uint64_t at = off + done, n = size - done;
        if (at < sizeof(g_mods_header)) {
            if (n > sizeof(g_mods_header) - at) {
                n = sizeof(g_mods_header) - at;
            }
            memcpy((void *)(uintptr_t)(addr + done), g_mods_header + at, n);
            done += n;
            continue;
        }
        if (at >= g_mods_meta_at && at < g_mods_meta_at + g_mods_meta_len) {
            if (n > g_mods_meta_at + g_mods_meta_len - at) {
                n = g_mods_meta_at + g_mods_meta_len - at;
            }
            memcpy((void *)(uintptr_t)(addr + done), g_mods_meta + (at - g_mods_meta_at), n);
            done += n;
            continue;
        }
        /* Mod ranges are appended in order: binary search by offset. */
        ModFile *hit = NULL;
        uint64_t next = g_mods_meta_at;
        uint32_t lo = 0, hi = g_nmod_files;
        while (lo < hi) {
            uint32_t mid = lo + (hi - lo) / 2;
            if (g_mod_files[mid].at + g_mod_files[mid].size <= at) {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }
        if (lo < g_nmod_files) {
            ModFile *m = &g_mod_files[lo];
            if (m->size && at >= m->at && at < m->at + m->size) {
                hit = m;
            } else if (m->at > at) {
                next = m->at;
            }
        }
        if (hit) {
            if (n > hit->at + hit->size - at) {
                n = hit->at + hit->size - at;
            }
            if (!__atomic_exchange_n(&hit->seen, 1, __ATOMIC_RELAXED)) {
                O2N_INFO("mods: first read of %s from mod %s (0x%lx bytes)", hit->rel, hit->mod,
                         (unsigned long)hit->size);
            }
            uint32_t rc = 0;
            if (hit->mem) {
                memcpy((void *)(uintptr_t)(addr + done), hit->mem + (at - hit->at), n);
            } else {
                rc = o2n_romfs_mods_read(&hit->lazy, at - hit->at, addr + done, n);
            }
            if (rc) {
                if (__atomic_fetch_add(&g_mods_err_logged, 1, __ATOMIC_RELAXED) < 8) {
                    O2N_ERR("mods: reading %s from mod %s at +0x%lx: 0x%x", hit->rel, hit->mod,
                            (unsigned long)(at - hit->at), rc);
                }
                return rc;
            }
            done += n;
            continue;
        }
        if (at < sizeof(g_mods_header) + 0x200 && n > sizeof(g_mods_header) - at) {
            /* unreachable: the header case above took it */
        }
        if (next > at && n > next - at) {
            n = next - at;
        }
        if (at < g_mods_meta_at && n > g_mods_meta_at - at) {
            n = g_mods_meta_at - at;
        }
        uint32_t rc = image_read(at, addr + done, n);
        if (rc) {
            return rc;
        }
        done += n;
    }
    return 0;
}

static uint32_t mods_storage_read(void *ctx, uint64_t off, uint64_t addr, uint64_t size)
{
    (void)ctx;
    return mods_read(off, addr, size);
}

/* An entry of the image's tables by path: kind 0 directory, 1 file.
   *eo its entry offset in its table, *parent its parent directory's.
   For a file also its data offset and size of its data. False when absent. */
static bool mods_find_entry(const ImageTabs *t, const char *path, int kind, uint32_t *eo,
                             uint32_t *parent, uint64_t *at, uint64_t *size)
{
    uint32_t par = 0;
    const char *p = path;
    for (;;) {
        const char *slash = strchr(p, '/');
        size_t len = slash ? (size_t)(slash - p) : strlen(p);
        if (!len || len > 0x300) {
            return false;
        }
        const int file = !slash && kind == 1;
        if (!slash && kind == 0) {
            /* the last component is the directory itself */
        } else if (!slash && kind != 1) {
            return false;
        }
        const uint8_t *tab = t->tab[file];
        const uint64_t tab_size = t->tab_size[file];
        uint32_t head = file ? 0x20 : 0x18, next_at = file ? 24 : 16;
        uint32_t b = o2n_romfs_hash(par, p, len) % (uint32_t)t->hashn[file];
        uint32_t e = o2n_rd32(t->hash[file] + (uint64_t)b * 4);
        bool found = false;
        for (uint32_t steps = 0; e != O2N_ROMFS_EMPTY && steps < 8192; steps++) {
            if ((uint64_t)e + head > tab_size) {
                return false;
            }
            const uint8_t *en = tab + e;
            if (o2n_rd32(en) == par && o2n_rd32(en + head - 4) == len &&
                len <= tab_size - e - head && memcmp(en + head, p, len) == 0) {
                if (!slash) {
                    *eo = e;
                    *parent = par;
                    if (file) {
                        *at = t->data + o2n_rd64(en + 8);
                        *size = o2n_rd64(en + 16);
                    }
                    return true;
                }
                par = e;
                found = true;
                break;
            }
            e = o2n_rd32(en + next_at);
        }
        if (!found) {
            return false;
        }
        p = slash + 1;
    }
}

typedef struct {
    ModFile *v;
    uint32_t n, cap;
    char **dirs; /* empty folders in mods, relative paths */
    uint32_t ndirs, capdirs;
    bool full;
} ModScan;

static bool mods_scan_dir(ModScan *sc, const char *mods_dir, const char *mod, const char *rel)
{
    char path[O2N_PATH_MAX + O2N_ROMFS_PATH_MAX];
    int pl = snprintf(path, sizeof(path), "%s/%s/romfs%s%s", mods_dir, mod, rel[0] ? "/" : "",
                      rel);
    if (pl < 0 || (size_t)pl >= sizeof(path)) {
        O2N_ERR("mods: path too long under %s/%s/romfs/%s; mod left out", mods_dir, mod, rel);
        return false;
    }
    DIR *d = opendir(path);
    if (!d) {
        O2N_ERR("mods: cannot list %s; mod left out", path);
        return false;
    }
    bool ok = true, empty = true;
    struct dirent *de;
    while (ok && (de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
            continue;
        }
        empty = false;
        char child[O2N_ROMFS_PATH_MAX + 1];
        int cn = snprintf(child, sizeof(child), "%s%s%s", rel, rel[0] ? "/" : "", de->d_name);
        char full[O2N_PATH_MAX + O2N_ROMFS_PATH_MAX + 64];
        int fn = snprintf(full, sizeof(full), "%s/%s/romfs/%s", mods_dir, mod, child);
        struct stat st;
        if (cn < 0 || (size_t)cn >= sizeof(child) || fn < 0 || (size_t)fn >= sizeof(full) ||
            stat(full, &st) != 0) {
            O2N_ERR("mods: cannot read %s; mod left out", full);
            ok = false;
            break;
        }
        if (S_ISDIR(st.st_mode)) {
            ok = mods_scan_dir(sc, mods_dir, mod, child);
        } else if (S_ISREG(st.st_mode)) {
            if (sc->n >= MODS_MAX_FILES) {
                sc->full = true;
                ok = false;
                break;
            }
            if (sc->n == sc->cap) {
                uint32_t cap = sc->cap ? sc->cap * 2 : 64;
                ModFile *v = (ModFile *)realloc(sc->v, cap * sizeof(ModFile));
                if (!v) {
                    ok = false;
                    break;
                }
                sc->v = v;
                sc->cap = cap;
            }
            ModFile *m = &sc->v[sc->n];
            memset(m, 0, sizeof(*m));
            m->rel = strdup(child);
            m->mod = strdup(mod);
            char lazy[O2N_ROMFS_PATH_MAX + 64];
            snprintf(lazy, sizeof(lazy), "%s/romfs/%s", mod, child);
            m->lazy_name = strdup(lazy);
            m->size = (uint64_t)st.st_size;
            if (!m->rel || !m->mod || !m->lazy_name) {
                ok = false;
                break;
            }
            sc->n++;
        }
    }
    closedir(d);
    if (ok && empty && rel[0]) {
        if (sc->ndirs >= MODS_MAX_DIRS) {
            sc->full = true;
            return false;
        }
        if (sc->ndirs == sc->capdirs) {
            uint32_t cap = sc->capdirs ? sc->capdirs * 2 : 32;
            char **v = (char **)realloc(sc->dirs, cap * sizeof(char *));
            if (!v) {
                return false;
            }
            sc->dirs = v;
            sc->capdirs = cap;
        }
        sc->dirs[sc->ndirs] = strdup(rel);
        if (!sc->dirs[sc->ndirs]) {
            return false;
        }
        sc->ndirs++;
    }
    return ok;
}

static int mod_cmp(const void *a, const void *b)
{
    const ModFile *x = a, *y = b;
    int c = strcmp(x->mod, y->mod);
    return c ? c : strcmp(x->rel, y->rel);
}

static uint64_t align_up(uint64_t v, uint64_t a)
{
    return (v + a - 1) & ~(a - 1);
}

/* The resource size table, grown for the mods (o2n/rstb.h): the game
   reserves memory for a resource from System/Resource/ResourceSizeTable.*.
   rsizetable.zs, so a mod file that unpacks bigger than the image's file
   (whose table the romfs prep diet already lowered) fails to load however
   freely its bytes are served. At index time the image's table is merged
   entry-by-entry at the maximum with every mod's own table (a mod that
   ships one, a randomizer seed: several mods may each ship one, and the
   last-wins file serving would keep only one of them), then every winning
   mod file's entry, and the entries of the files inside a mod .pack, rise
   by however much the file grew, measured unpacked. The result is served
   from RAM in the last mod table's place, or as one more appended mod file
   when no mod ships a table. Any failure leaves the mods served as they
   are, with a log line: this must never cost the boot. */
#define MODS_RSTB_MAX_UNPACKED (128ull << 20) /* one file decompressed at boot */
#define MODS_RSTB_MAX_DICTS 64u

typedef struct {
    uint32_t id;
    ZSTD_DDict *ddict;
} ModDict;

typedef struct {
    ModDict v[MODS_RSTB_MAX_DICTS];
    uint32_t n;
    bool tried;
} ModDicts;

typedef struct {
    O2nRstbGrow *v;
    char **keys; /* owned key strings, parallel to v */
    uint32_t n, cap;
} GrowList;

static bool grow_push(GrowList *gl, const char *key, uint64_t new_size, uint64_t orig_size,
                      bool orig_known, bool is_new)
{
    if (gl->n == gl->cap) {
        uint32_t cap = gl->cap ? gl->cap * 2 : 64;
        O2nRstbGrow *v = (O2nRstbGrow *)realloc(gl->v, cap * sizeof(*v));
        char **keys = (char **)realloc(gl->keys, cap * sizeof(*keys));
        if (!v || !keys) {
            return false;
        }
        gl->v = v;
        gl->keys = keys;
        gl->cap = cap;
    }
    char *k = strdup(key);
    if (!k) {
        return false;
    }
    gl->keys[gl->n] = k;
    gl->v[gl->n] = (O2nRstbGrow){k, new_size, orig_size, orig_known, is_new};
    gl->n++;
    return true;
}

static void grow_free(GrowList *gl)
{
    for (uint32_t i = 0; i < gl->n; i++) {
        free(gl->keys[i]);
    }
    free(gl->keys);
    free(gl->v);
    memset(gl, 0, sizeof(*gl));
}

/* The table key of a RomFS path: o2n_rstb_key strips trailing ".zs" and
   ".mc" suffixes, repeatedly (a ".pack.zs", a ".mc.zs" inside a pack). */
static void rstb_key(const char *rel, char *out, size_t cap)
{
    o2n_rstb_key(rel, out, cap);
}

static bool rstb_has_zs_suffix(const char *rel)
{
    size_t len = strlen(rel);
    return len > 3 && strcmp(rel + len - 3, ".zs") == 0;
}

static bool rstb_is_pack(const char *rel)
{
    char key[O2N_ROMFS_PATH_MAX + 1];
    rstb_key(rel, key, sizeof(key));
    size_t len = strlen(key);
    return (len > 5 && strcmp(key + len - 5, ".pack") == 0) ||
           (len > 5 && strcmp(key + len - 5, ".sarc") == 0);
}

/* A whole mod file from the card, or NULL (too big, unreadable, no memory). */
static uint8_t *mods_read_file(const char *mods_dir, const ModFile *m, uint64_t cap,
                               size_t *len)
{
    if (m->size > cap) {
        return NULL;
    }
    char path[O2N_PATH_MAX + O2N_ROMFS_PATH_MAX + 64];
    int pl = snprintf(path, sizeof(path), "%s/%s", mods_dir, m->lazy_name);
    if (pl < 0 || (size_t)pl >= sizeof(path)) {
        return NULL;
    }
    FILE *f = fopen(path, "rb");
    if (!f) {
        return NULL;
    }
    uint8_t *buf = (uint8_t *)malloc(m->size ? (size_t)m->size : 1);
    size_t got = buf ? fread(buf, 1, (size_t)m->size, f) : 0;
    fclose(f);
    if (!buf || got != m->size) {
        free(buf);
        return NULL;
    }
    *len = (size_t)m->size;
    return buf;
}

static uint8_t *image_read_file(const ImageTabs *tabs, const char *rel, uint64_t cap,
                                size_t *len)
{
    uint32_t eo, par;
    uint64_t at, size;
    if (!mods_find_entry(tabs, rel, 1, &eo, &par, &at, &size) || size > cap) {
        return NULL;
    }
    uint8_t *buf = (uint8_t *)malloc(size ? (size_t)size : 1);
    if (!buf || (size && image_read_raw(at, (uint64_t)(uintptr_t)buf, size) != 0)) {
        free(buf);
        return NULL;
    }
    *len = (size_t)size;
    return buf;
}

static uint8_t *mods_unzs(ModDicts *dicts, const ImageTabs *tabs, const uint8_t *frame,
                          size_t frame_len, size_t *len);

static const ZSTD_DDict *mods_dict_for(ModDicts *dicts, const ImageTabs *tabs,
                                       const uint8_t *frame, size_t len)
{
    uint32_t id = ZSTD_getDictID_fromFrame(frame, len);
    if (!id) {
        return NULL;
    }
    if (!dicts->tried) {
        dicts->tried = true;
        size_t pack_len = 0, unpacked = 0;
        uint8_t *pack = image_read_file(tabs, "Pack/ZsDic.pack.zs", MODS_RSTB_MAX_UNPACKED,
                                        &pack_len);
        /* mods_unzs streams when the frame declares no content size; the
           dictionary pack itself names no dictionary, so this cannot
           recurse into the load already in progress (tried is set). */
        uint8_t *archive = pack ? mods_unzs(dicts, tabs, pack, pack_len, &unpacked) : NULL;
        free(pack);
        if (archive) {
            /* Walk the SARC nodes for each dictionary's bytes. */
            if (unpacked >= 0x20 && memcmp(archive, "SARC", 4) == 0) {
                bool be = !(archive[6] == 0xFF && archive[7] == 0xFE);
                if (!be) {
                    uint32_t header_len = archive[4] | archive[5] << 8;
                    uint32_t data_off = o2n_rd32(archive + 0xC);
                    if (header_len + 0xC <= unpacked &&
                        memcmp(archive + header_len, "SFAT", 4) == 0) {
                        uint32_t nodes = archive[header_len + 6] |
                                         archive[header_len + 7] << 8;
                        for (uint32_t i = 0; i < nodes && dicts->n < MODS_RSTB_MAX_DICTS;
                             i++) {
                            const uint8_t *node = archive + header_len + 0xC + i * 16;
                            if (header_len + 0xC + (uint64_t)(i + 1) * 16 > unpacked) {
                                break;
                            }
                            uint32_t start = o2n_rd32(node + 8);
                            uint32_t end = o2n_rd32(node + 12);
                            if (end < start || (uint64_t)data_off + end > unpacked) {
                                continue;
                            }
                            const uint8_t *data = archive + data_off + start;
                            size_t dlen = end - start;
                            ZSTD_DDict *dd = ZSTD_createDDict(data, dlen);
                            if (dd) {
                                dicts->v[dicts->n] = (ModDict){
                                    ZSTD_getDictID_fromDict(data, dlen), dd};
                                dicts->n++;
                            }
                        }
                    }
                }
            }
            free(archive);
        }
        O2N_INFO("mods: rsizetable: %u zstd dictionaries from Pack/ZsDic.pack.zs", dicts->n);
    }
    for (uint32_t i = 0; i < dicts->n; i++) {
        if (dicts->v[i].id == id) {
            return dicts->v[i].ddict;
        }
    }
    return NULL;
}

/* Decompresses one .zs file whole (dictionary by frame id). NULL on any
   failure; *len is the unpacked size. */
static uint8_t *mods_unzs(ModDicts *dicts, const ImageTabs *tabs, const uint8_t *frame,
                          size_t frame_len, size_t *len)
{
    uint64_t unpacked = 0;
    if (!o2n_rstb_zstd_content_size(frame, frame_len < 18 ? frame_len : 18, &unpacked)) {
        /* No declared size: stream it out, bounded. */
        const ZSTD_DDict *sdd = mods_dict_for(dicts, tabs, frame, frame_len);
        if (!sdd && ZSTD_getDictID_fromFrame(frame, frame_len)) {
            return NULL;
        }
        ZSTD_DCtx *ctx = ZSTD_createDCtx();
        if (!ctx || (sdd && ZSTD_isError(ZSTD_DCtx_refDDict(ctx, sdd)))) {
            ZSTD_freeDCtx(ctx);
            return NULL;
        }
        size_t cap = 1 << 20, used = 0;
        uint8_t *buf = (uint8_t *)malloc(cap);
        ZSTD_inBuffer in = {frame, frame_len, 0};
        bool bad = !buf;
        while (!bad && in.pos < in.size) {
            if (used == cap) {
                if (cap >= MODS_RSTB_MAX_UNPACKED) {
                    bad = true;
                    break;
                }
                cap *= 2;
                uint8_t *nb = (uint8_t *)realloc(buf, cap);
                if (!nb) {
                    bad = true;
                    break;
                }
                buf = nb;
            }
            ZSTD_outBuffer out = {buf + used, cap - used, 0};
            size_t rc = ZSTD_decompressStream(ctx, &out, &in);
            used += out.pos;
            if (ZSTD_isError(rc)) {
                bad = true;
            }
        }
        ZSTD_freeDCtx(ctx);
        if (bad) {
            free(buf);
            return NULL;
        }
        *len = used;
        return buf;
    }
    if (unpacked > MODS_RSTB_MAX_UNPACKED) {
        return NULL;
    }
    uint8_t *out = (uint8_t *)malloc(unpacked ? (size_t)unpacked : 1);
    if (!out) {
        return NULL;
    }
    const ZSTD_DDict *dd = mods_dict_for(dicts, tabs, frame, frame_len);
    size_t got;
    if (dd) {
        ZSTD_DCtx *ctx = ZSTD_createDCtx();
        got = ctx ? ZSTD_decompress_usingDDict(ctx, out, (size_t)unpacked, frame, frame_len, dd)
                  : (size_t)-1;
        ZSTD_freeDCtx(ctx);
    } else if (ZSTD_getDictID_fromFrame(frame, frame_len)) {
        got = (size_t)-1; /* names a dictionary we do not have */
    } else {
        got = ZSTD_decompress(out, (size_t)unpacked, frame, frame_len);
    }
    if (got == (size_t)-1 || ZSTD_isError(got) || got != unpacked) {
        free(out);
        return NULL;
    }
    *len = (size_t)unpacked;
    return out;
}

/* The unpacked size of one .zs frame, counted by streaming it through a
   scratch buffer (dictionary by frame id), bounded by
   MODS_RSTB_MAX_UNPACKED. For frames that declare no content size: only
   decompressing tells, and the bytes themselves are not kept. False on a
   truncated or corrupt frame, a missing dictionary, or over the bound. */
static bool mods_unzs_count(ModDicts *dicts, const ImageTabs *tabs, const uint8_t *frame,
                            size_t frame_len, uint64_t *size)
{
    if (!frame_len) {
        return false;
    }
    const ZSTD_DDict *dd = mods_dict_for(dicts, tabs, frame, frame_len);
    if (!dd && ZSTD_getDictID_fromFrame(frame, frame_len)) {
        return false; /* names a dictionary we do not have */
    }
    ZSTD_DCtx *ctx = ZSTD_createDCtx();
    uint8_t *scratch = (uint8_t *)malloc(64u << 10);
    if (!ctx || !scratch || (dd && ZSTD_isError(ZSTD_DCtx_refDDict(ctx, dd)))) {
        ZSTD_freeDCtx(ctx);
        free(scratch);
        return false;
    }
    ZSTD_inBuffer in = {frame, frame_len, 0};
    uint64_t total = 0;
    size_t rc = 1;
    bool bad = false;
    while (!bad && in.pos < in.size) {
        ZSTD_outBuffer out = {scratch, 64u << 10, 0};
        rc = ZSTD_decompressStream(ctx, &out, &in);
        total += out.pos;
        if (ZSTD_isError(rc) || total > MODS_RSTB_MAX_UNPACKED) {
            bad = true;
        }
    }
    ZSTD_freeDCtx(ctx);
    free(scratch);
    if (bad || rc != 0) {
        return false; /* rc != 0 with the input spent: the frame is cut short */
    }
    *size = total;
    return true;
}

/* The unpacked size of one .zs frame: its declared content size when it
   has one, else counted by streaming (mods_unzs_count). */
static bool mods_frame_unpacked_size(ModDicts *dicts, const ImageTabs *tabs,
                                     const uint8_t *frame, size_t frame_len, uint64_t *size)
{
    if (o2n_rstb_zstd_content_size(frame, frame_len < 18 ? frame_len : 18, size)) {
        return true;
    }
    return mods_unzs_count(dicts, tabs, frame, frame_len, size);
}

/* The unpacked size of a mod file: its own size, or its .zs frame's
   unpacked size, declared or counted by streaming. */
static bool mods_unpacked_size(const char *mods_dir, const ModFile *m, ModDicts *dicts,
                               const ImageTabs *tabs, uint64_t *size)
{
    if (!rstb_has_zs_suffix(m->rel)) {
        *size = m->size;
        return true;
    }
    char path[O2N_PATH_MAX + O2N_ROMFS_PATH_MAX + 64];
    int pl = snprintf(path, sizeof(path), "%s/%s", mods_dir, m->lazy_name);
    if (pl < 0 || (size_t)pl >= sizeof(path)) {
        return false;
    }
    FILE *f = fopen(path, "rb");
    if (!f) {
        return false;
    }
    uint8_t head[18];
    size_t got = fread(head, 1, sizeof(head), f);
    fclose(f);
    if (o2n_rstb_zstd_content_size(head, got, size)) {
        return true;
    }
    /* No declared size: read the frame whole and count it streaming. */
    size_t frame_len = 0;
    uint8_t *frame = mods_read_file(mods_dir, m, MODS_RSTB_MAX_UNPACKED, &frame_len);
    bool ok = frame && mods_unzs_count(dicts, tabs, frame, frame_len, size);
    free(frame);
    return ok;
}

static bool image_unpacked_size(const ImageTabs *tabs, const char *rel, ModDicts *dicts,
                                uint64_t *size, bool *exists)
{
    uint32_t eo, par;
    uint64_t at, fsize;
    *exists = mods_find_entry(tabs, rel, 1, &eo, &par, &at, &fsize);
    if (!*exists) {
        return false;
    }
    if (!rstb_has_zs_suffix(rel)) {
        *size = fsize;
        return true;
    }
    uint8_t head[18];
    uint64_t want = fsize < sizeof(head) ? fsize : sizeof(head);
    if (image_read_raw(at, (uint64_t)(uintptr_t)head, want) != 0) {
        return false;
    }
    if (o2n_rstb_zstd_content_size(head, (size_t)want, size)) {
        return true;
    }
    /* No declared size: read the frame whole and count it streaming. */
    size_t frame_len = 0;
    uint8_t *frame = image_read_file(tabs, rel, MODS_RSTB_MAX_UNPACKED, &frame_len);
    bool ok = frame && mods_unzs_count(dicts, tabs, frame, frame_len, size);
    free(frame);
    return ok;
}

/* How many entries o2n_sarc_list may return for this archive: its SFAT
   node count, read from the header the same way the lister reads it, so
   the entries array is sized by the archive itself and no fixed cap
   leaves a big pack out. 0 when the header is not a SARC's. */
static size_t mods_sarc_node_count(const uint8_t *data, size_t len)
{
    if (len < 0x14 || memcmp(data, "SARC", 4) != 0) {
        return 0;
    }
    bool be = !(data[6] == 0xFF && data[7] == 0xFE);
    size_t header_len = be ? (size_t)(data[4] << 8 | data[5])
                           : (size_t)(data[4] | data[5] << 8);
    if (header_len < 0x14 || header_len + 0xC > len ||
        memcmp(data + header_len, "SFAT", 4) != 0) {
        return 0;
    }
    const uint8_t *nodes = data + header_len + 6;
    return be ? (size_t)(nodes[0] << 8 | nodes[1]) : (size_t)(nodes[0] | nodes[1] << 8);
}

static int mods_sarc_entry_cmp(const void *a, const void *b)
{
    return strcmp(((const O2nSarcEntry *)a)->name, ((const O2nSarcEntry *)b)->name);
}

/* The unpacked size of one file inside a pack: its SARC size, or for a
   ".zs" inside, that frame's unpacked size (declared, else counted by
   streaming over the entry's bytes) -- the table entry must cover what
   the game unpacks, not the compressed bytes the pack stores. */
static bool mods_sarc_entry_unpacked_size(ModDicts *dicts, const ImageTabs *tabs,
                                          const O2nSarcEntry *e, uint64_t *size)
{
    if (!rstb_has_zs_suffix(e->name)) {
        *size = e->size;
        return true;
    }
    return e->data && mods_frame_unpacked_size(dicts, tabs, e->data, e->size, size);
}

/* The entries of the files inside one mod .pack: each inner file's entry
   grows by however much it grew, unpacked, past the original pack's file
   of the same name. Best effort: a pack that cannot be read or
   decompressed here is logged and left to its own entry. */
static void mods_rstb_pack(const char *mods_dir, const ImageTabs *tabs, ModDicts *dicts,
                           GrowList *gl, const ModFile *m, bool is_new)
{
    size_t frame_len = 0, sarc_len = 0;
    uint8_t *frame = mods_read_file(mods_dir, m, MODS_RSTB_MAX_UNPACKED, &frame_len);
    uint8_t *sarc = NULL;
    bool compressed = rstb_has_zs_suffix(m->rel);
    if (frame && compressed) {
        sarc = mods_unzs(dicts, tabs, frame, frame_len, &sarc_len);
        free(frame);
    } else {
        sarc = frame;
        sarc_len = frame_len;
    }
    if (!sarc) {
        O2N_INFO("mods: rsizetable: %s cannot be opened here; only its own entry grows",
                 m->rel);
        return;
    }
    size_t cap = mods_sarc_node_count(sarc, sarc_len);
    O2nSarcEntry *entries = (O2nSarcEntry *)malloc((cap ? cap : 1) * sizeof(*entries));
    int count = entries ? o2n_sarc_list(sarc, sarc_len, entries, cap) : -1;
    if (count < 0) {
        O2N_INFO("mods: rsizetable: %s is not a readable SARC here; only its own entry grows",
                 m->rel);
        free(entries);
        free(sarc);
        return;
    }
    /* The original pack's inner files, by name (sorted for bsearch: a big
       pack's inner pass must not go quadratic). */
    O2nSarcEntry *orig = NULL;
    int norig = 0;
    uint8_t *orig_sarc = NULL;
    if (!is_new) {
        size_t olen = 0;
        uint8_t *oframe = image_read_file(tabs, m->rel, MODS_RSTB_MAX_UNPACKED, &olen);
        if (oframe && compressed) {
            size_t ulen = 0;
            orig_sarc = mods_unzs(dicts, tabs, oframe, olen, &ulen);
            olen = ulen;
            free(oframe);
        } else {
            orig_sarc = oframe;
        }
        if (orig_sarc) {
            size_t ocap = mods_sarc_node_count(orig_sarc, olen);
            orig = (O2nSarcEntry *)malloc((ocap ? ocap : 1) * sizeof(*orig));
            norig = orig ? o2n_sarc_list(orig_sarc, olen, orig, ocap) : -1;
            if (norig < 0) {
                norig = 0;
            } else if (norig > 1) {
                qsort(orig, (size_t)norig, sizeof(*orig), mods_sarc_entry_cmp);
            }
        }
    }
    uint32_t inner = 0, unknown = 0;
    for (int i = 0; i < count; i++) {
        uint64_t new_size = 0;
        if (!mods_sarc_entry_unpacked_size(dicts, tabs, &entries[i], &new_size) ||
            new_size == 0) {
            unknown++;
            continue;
        }
        uint64_t orig_size = 0;
        bool orig_known = false, orig_found = false;
        if (norig) {
            O2nSarcEntry probe = {.name = entries[i].name, .size = 0, .data = NULL};
            const O2nSarcEntry *hit = (const O2nSarcEntry *)bsearch(
                &probe, orig, (size_t)norig, sizeof(*orig), mods_sarc_entry_cmp);
            if (hit) {
                orig_found = true;
                orig_known = mods_sarc_entry_unpacked_size(dicts, tabs, hit, &orig_size);
            }
        }
        char key[O2N_ROMFS_PATH_MAX + 1];
        rstb_key(entries[i].name, key, sizeof(key));
        if (grow_push(gl, key, new_size, orig_size, orig_known, !orig_found)) {
            inner++;
        }
    }
    O2N_INFO("mods: rsizetable: %s: %d file(s) inside, %u entries checked, %u without a "
             "usable unpacked size",
             m->rel, count, inner, unknown);
    free(orig);
    free(orig_sarc);
    free(entries);
    free(sarc);
}

static void rstb_log(void *ctx, const char *key, uint32_t was, uint32_t now, uint64_t file_size,
                     bool added)
{
    (void)ctx;
    /* old -> want, and the unpacked file size the want was computed from
       (0 when merging a mod's own table), so a fair reservation can be
       checked in the log: want - file is the margin, by type. */
    if (added) {
        O2N_INFO("mods: rsizetable: %s gets an entry of 0x%x bytes (file 0x%lx)", key, now,
                 (unsigned long)file_size);
    } else {
        O2N_INFO("mods: rsizetable: %s entry 0x%x -> 0x%x bytes (file 0x%lx)", key, was, now,
                 (unsigned long)file_size);
    }
}

/* Finds System/Resource/ResourceSizeTable.*.rsizetable.zs in the image.
   o2n_rstb_is_table_name owns the name test (".rsizetable.zs" is 14
   bytes; a hand-counted suffix here once never matched and no table was
   ever found). */
static bool mods_rstb_table_rel(const ImageTabs *tabs, char *out, size_t cap)
{
    uint32_t eo, par;
    uint64_t at, size;
    if (!mods_find_entry(tabs, "System/Resource", 0, &eo, &par, &at, &size)) {
        return false;
    }
    uint32_t e = o2n_rd32(tabs->tab[0] + eo + 12); /* first file */
    for (uint32_t steps = 0; e != O2N_ROMFS_EMPTY && steps < 8192; steps++) {
        if ((uint64_t)e + 0x20 > tabs->tab_size[1]) {
            return false;
        }
        const uint8_t *en = tabs->tab[1] + e;
        uint32_t name_len = o2n_rd32(en + 28);
        if (name_len < 0x100 && (uint64_t)e + 0x20 + name_len <= tabs->tab_size[1]) {
            char name[0x100];
            memcpy(name, en + 0x20, name_len);
            name[name_len] = 0;
            if (o2n_rstb_is_table_name(name, name_len)) {
                int rl = snprintf(out, cap, "System/Resource/%s", name);
                if (rl < 0 || (size_t)rl >= cap) {
                    return false;
                }
                O2N_INFO("mods: rsizetable: table in the image: %s", out);
                return true;
            }
        }
        e = o2n_rd32(en + 4); /* sibling */
    }
    return false;
}

/* Which scan entries win their path (the last mod in alphabetical order
   carrying it): this pass runs before the scan is deduplicated, so that
   every mod's own size table is still here to merge, but only a winning
   file's entry may grow: an overridden copy is not served, so its size
   must not raise the entry, and its pack need not be opened. NULL when
   out of memory, and then every file counts as winning (entries only
   ever over-reserve). */
typedef struct {
    const char *rel;
    uint32_t i;
} ModWinnerIdx;

static int mod_winner_cmp(const void *a, const void *b)
{
    const ModWinnerIdx *x = a, *y = b;
    int c = strcmp(x->rel, y->rel);
    return c ? c : (x->i < y->i ? -1 : x->i > y->i);
}

static bool *mods_winners(const ModScan *sc)
{
    if (!sc->n) {
        return NULL;
    }
    ModWinnerIdx *idx = (ModWinnerIdx *)malloc(sc->n * sizeof(*idx));
    bool *win = (bool *)calloc(sc->n, sizeof(*win));
    if (!idx || !win) {
        free(idx);
        free(win);
        O2N_INFO("mods: rsizetable: no memory to mark winning mod files; every copy's "
                 "entry is checked");
        return NULL;
    }
    for (uint32_t i = 0; i < sc->n; i++) {
        idx[i] = (ModWinnerIdx){sc->v[i].rel, i};
    }
    qsort(idx, sc->n, sizeof(*idx), mod_winner_cmp);
    for (uint32_t i = 0; i < sc->n; i++) {
        if (i + 1 == sc->n || strcmp(idx[i].rel, idx[i + 1].rel) != 0) {
            win[idx[i].i] = true; /* last of its path in scan order */
        }
    }
    free(idx);
    return win;
}

/* Room o2n_rstb_merge_max may need for base+other, from the two headers
   (name field at +10, CRC count at +14, name count at +18): every entry
   of both, at the wider name field. Falls back to both lengths plus
   slack when a header is not a RESTBL's (the merge then refuses it). */
static size_t mods_rstb_merge_cap(const uint8_t *base, size_t base_len, const uint8_t *other,
                                  size_t other_len)
{
    size_t cap = base_len + other_len + 64;
    if (base_len >= 0x16 && other_len >= 0x16 && memcmp(base, "RESTBL", 6) == 0 &&
        memcmp(other, "RESTBL", 6) == 0) {
        uint64_t field = o2n_rd32(base + 10) > o2n_rd32(other + 10) ? o2n_rd32(base + 10)
                                                                     : o2n_rd32(other + 10);
        uint64_t need = 0x16 + ((uint64_t)o2n_rd32(base + 14) + o2n_rd32(other + 14)) * 8 +
                        ((uint64_t)o2n_rd32(base + 18) + o2n_rd32(other + 18)) * (field + 4) +
                        64;
        if (need > cap) {
            cap = (size_t)need;
        }
    }
    return cap;
}

static void mods_rstb_apply(const char *mods_dir, ModScan *sc, const ImageTabs *tabs)
{
    const u64 t0 = armGetSystemTick();
    char table_rel[O2N_ROMFS_PATH_MAX + 1];
    if (!mods_rstb_table_rel(tabs, table_rel, sizeof(table_rel))) {
        O2N_INFO("mods: rsizetable: no System/Resource/ResourceSizeTable.*.rsizetable.zs in "
                 "the image; mod entries are not grown");
        return;
    }
    /* The last mod table in scan (alphabetical) order carries the result;
       every mod table, this one included, is merged into it below, so a
       table an earlier mod shipped is not lost to last-wins serving. */
    int table_mod = -1;
    uint32_t ntables = 0;
    for (uint32_t i = 0; i < sc->n; i++) {
        if (strcmp(sc->v[i].rel, table_rel) == 0) {
            table_mod = (int)i;
            ntables++;
        }
    }
    ModDicts dicts = {0};
    GrowList gl = {0};
    bool *win = mods_winners(sc);
    uint32_t unknown = 0, overridden = 0;
    for (uint32_t i = 0; i < sc->n; i++) {
        ModFile *m = &sc->v[i];
        if (strcmp(m->rel, table_rel) == 0 || m->size == 0) {
            continue;
        }
        if (win && !win[i]) {
            overridden++;
            continue;
        }
        uint64_t new_size = 0, orig_size = 0;
        bool exists = false;
        bool orig_known = image_unpacked_size(tabs, m->rel, &dicts, &orig_size, &exists);
        if (!mods_unpacked_size(mods_dir, m, &dicts, tabs, &new_size) || new_size == 0) {
            unknown++;
            O2N_INFO("mods: rsizetable: %s has no usable unpacked size; its entry is not "
                     "grown",
                     m->rel);
            continue;
        }
        char key[O2N_ROMFS_PATH_MAX + 1];
        rstb_key(m->rel, key, sizeof(key));
        grow_push(&gl, key, new_size, orig_size, orig_known, !exists);
        if (rstb_is_pack(m->rel)) {
            mods_rstb_pack(mods_dir, tabs, &dicts, &gl, m, !exists);
        }
    }
    if (overridden) {
        O2N_INFO("mods: rsizetable: %u overridden mod file(s) left to the winning copy",
                 overridden);
    }
    /* The base is the image's own table, decompressed; the mods' tables
       merge into it at the maximum before any entry grows, so no entry
       ever drops below what the image or any mod's table already held. */
    size_t frame_len = 0, merged_len = 0;
    uint8_t *frame = image_read_file(tabs, table_rel, MODS_RSTB_MAX_UNPACKED, &frame_len);
    uint8_t *merged = frame ? mods_unzs(&dicts, tabs, frame, frame_len, &merged_len) : NULL;
    free(frame);
    if (!merged) {
        O2N_ERR("mods: rsizetable: %s cannot be read or decompressed; mod entries are not "
                "grown (mods that grew past the original may not load)",
                table_rel);
        goto out;
    }
    O2nRstbStats merge_st = {0, 0, 0, 0};
    bool merge_changed = false;
    for (uint32_t i = 0; i < sc->n; i++) {
        ModFile *m = &sc->v[i];
        if (strcmp(m->rel, table_rel) != 0) {
            continue;
        }
        if (m->size == 0) {
            O2N_ERR("mods: rsizetable: the table from mod %s is empty; it is not merged",
                    m->mod);
            continue;
        }
        size_t oframe_len = 0, other_len = 0;
        uint8_t *oframe = mods_read_file(mods_dir, m, MODS_RSTB_MAX_UNPACKED, &oframe_len);
        uint8_t *other = oframe ? mods_unzs(&dicts, tabs, oframe, oframe_len, &other_len)
                                : NULL;
        free(oframe);
        if (!other) {
            O2N_ERR("mods: rsizetable: the table from mod %s cannot be read or "
                    "decompressed; it is not merged",
                    m->mod);
            continue;
        }
        size_t cap = mods_rstb_merge_cap(merged, merged_len, other, other_len);
        uint8_t *out_buf = (uint8_t *)malloc(cap);
        size_t out_len = 0;
        O2nRstbStats st = {0, 0, 0, 0};
        bool ok = out_buf && o2n_rstb_merge_max(merged, merged_len, other, other_len,
                                                out_buf, cap, &out_len, &st, rstb_log,
                                                NULL);
        free(other);
        if (!ok) {
            O2N_ERR("mods: rsizetable: the table from mod %s is not a table this build "
                    "can merge; it is not merged",
                    m->mod);
            free(out_buf);
            continue;
        }
        free(merged);
        merged = out_buf;
        merged_len = out_len;
        merge_st.grown += st.grown;
        merge_st.added += st.added;
        merge_st.unchanged += st.unchanged;
        merge_st.skipped += st.skipped;
        merge_changed = merge_changed || st.grown || st.added;
        O2N_INFO("mods: rsizetable: merged the table from mod %s at the maximum (%u "
                 "entries raised, %u added, %u already covered)",
                 m->mod, st.grown, st.added, st.unchanged);
    }
    if (ntables > 1) {
        O2N_INFO("mods: rsizetable: %u mod tables merged; the result is served from mod "
                 "%s, the last in alphabetical order",
                 ntables, sc->v[table_mod].mod);
    }
    /* Then grow for the mod files themselves. */
    size_t cap = merged_len + 24 * (size_t)gl.n + 16;
    uint8_t *grown = (uint8_t *)malloc(cap);
    size_t grown_len = 0;
    O2nRstbStats st = {0, 0, 0, 0};
    bool ok = grown && o2n_rstb_grow(merged, merged_len, gl.v, gl.n, grown, cap, &grown_len,
                                     &st, rstb_log, NULL);
    if (!ok) {
        free(grown);
        grown = NULL;
        if (!merge_changed) {
            O2N_ERR("mods: rsizetable: %s is not a table this build can grow; mod entries "
                    "are not grown",
                    table_rel);
            free(merged);
            goto out;
        }
        /* The merged table alone is still worth serving. */
        O2N_ERR("mods: rsizetable: %s cannot be grown for the mod files; the merged mod "
                "tables are served without that growth",
                table_rel);
        grown = merged;
        grown_len = merged_len;
        merged = NULL;
    }
    free(merged);
    if (!merge_changed && !st.grown && !st.added) {
        O2N_INFO("mods: rsizetable: %s already covers the mods (%u entries checked, %u "
                 "without a usable size); served as it is",
                 table_rel, st.unchanged, unknown);
        free(grown);
        goto out;
    }
    /* Serve the result as a stored .zs from RAM, in the last mod table's
       place when a mod ships one, else as one appended mod file. */
    size_t frame_cap = grown_len + grown_len / 0x20000 * 3 + 64;
    uint8_t *stored = (uint8_t *)malloc(frame_cap);
    size_t stored_len = stored ? o2n_rstb_zstd_store(grown, grown_len, stored, frame_cap) : 0;
    free(grown);
    if (!stored_len) {
        O2N_ERR("mods: rsizetable: no memory to serve the grown table; mod entries are not "
                "grown");
        free(stored);
        goto out;
    }
    if (table_mod >= 0) {
        ModFile *m = &sc->v[table_mod];
        free(m->mem);
        m->mem = stored;
        m->size = stored_len;
        O2N_INFO("mods: rsizetable: %s served from mod %s, merged and grown for the mods "
                 "(merge: %u raised, %u added; grow: %u raised, %u added; %lu ms)",
                 table_rel, m->mod, merge_st.grown, merge_st.added, st.grown, st.added,
                 (unsigned long)(armTicksToNs(armGetSystemTick() - t0) / 1000000ull));
    } else {
        if (sc->n == sc->cap) {
            uint32_t ncap = sc->cap ? sc->cap * 2 : 64;
            ModFile *v = (ModFile *)realloc(sc->v, ncap * sizeof(ModFile));
            if (!v) {
                O2N_ERR("mods: rsizetable: no memory to serve the grown table");
                free(stored);
                goto out;
            }
            sc->v = v;
            sc->cap = ncap;
        }
        ModFile *m = &sc->v[sc->n];
        memset(m, 0, sizeof(*m));
        m->rel = strdup(table_rel);
        m->mod = strdup("rsizetable");
        m->lazy_name = strdup("");
        m->mem = stored;
        m->size = stored_len;
        if (!m->rel || !m->mod || !m->lazy_name) {
            free(m->rel);
            free(m->mod);
            free(m->lazy_name);
            free(stored);
            O2N_ERR("mods: rsizetable: no memory to serve the grown table");
            goto out;
        }
        sc->n++;
        O2N_INFO("mods: rsizetable: %s grown for the mods and served from RAM (grow: %u "
                 "entries raised, %u added, %u already covered; %lu ms)",
                 table_rel, st.grown, st.added, st.unchanged,
                 (unsigned long)(armTicksToNs(armGetSystemTick() - t0) / 1000000ull));
    }
out:
    grow_free(&gl);
    free(win);
    for (uint32_t i = 0; i < dicts.n; i++) {
        ZSTD_freeDDict(dicts.v[i].ddict);
    }
}

void o2n_romfs_mods_folders_start(const char *mods_dir)
{
    const char *dev = "sdmc:";
    if (!g_image_nparts) {
        struct stat st;
        if (stat(mods_dir, &st) == 0 && S_ISDIR(st.st_mode)) {
            O2N_INFO("mods: %s present, but the RomFS is not an o2n-image; mods are only "
                     "served over an image in this build, the folder is ignored",
                     mods_dir);
        }
        return;
    }
    FsFileSystem *sd = fsdevGetDeviceFileSystem("sdmc");
    DIR *d = sd && strncmp(mods_dir, dev, strlen(dev)) == 0 ? opendir(mods_dir) : NULL;
    if (!d) {
        O2N_INFO("mods: no %s folder; the image is served as it is", mods_dir);
        return;
    }
    const u64 t0 = armGetSystemTick();
    ModScan sc = {0};
    uint32_t nmods = 0;
    bool ok = true;
    struct dirent *de;
    while (ok && (de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') {
            if (strcmp(de->d_name, ".") && strcmp(de->d_name, "..")) {
                O2N_INFO("mods: %s is disabled (leading '.'); skipped", de->d_name);
            }
            continue;
        }
        char romfs[O2N_PATH_MAX + 64];
        struct stat st;
        int pl = snprintf(romfs, sizeof(romfs), "%s/%s/romfs", mods_dir, de->d_name);
        if (pl < 0 || (size_t)pl >= sizeof(romfs) || stat(romfs, &st) != 0 ||
            !S_ISDIR(st.st_mode)) {
            O2N_INFO("mods: %s has no romfs folder; skipped", de->d_name);
            continue;
        }
        nmods++;
        ok = mods_scan_dir(&sc, mods_dir, de->d_name, "");
    }
    closedir(d);
    if (!ok || sc.full) {
        O2N_ERR("mods: indexing %s failed%s; the original image is served", mods_dir,
                sc.full ? " (too many files)" : "");
        goto fail;
    }
    if (!sc.n && !sc.ndirs) {
        O2N_INFO("mods: %s holds no mod files; the image is served as it is", mods_dir);
        goto fail;
    }
    /* Alphabetical mod order, last wins on the same path. */
    qsort(sc.v, sc.n, sizeof(ModFile), mod_cmp);

    ImageTabs tabs;
    char err[160] = "";
    if (!image_tabs_load(&tabs, err, sizeof(err))) {
        O2N_ERR("mods: %s; the original image is served", err);
        goto fail;
    }
    /* Merge and grow the resource size table for these mods before
       deduplicating and classifying: every mod's own table must still be
       here to merge (deduplication would keep only the last), and the
       pass may add the table itself as one more appended file. The
       result rides in the last mod table's entry, which deduplication
       keeps. */
    mods_rstb_apply(mods_dir, &sc, &tabs);
    uint32_t kept = 0;
    for (uint32_t i = 0; i < sc.n; i++) {
        if (kept && strcmp(sc.v[kept - 1].rel, sc.v[i].rel) == 0) {
            O2N_INFO("mods: %s: mod %s overrides mod %s", sc.v[i].rel, sc.v[i].mod,
                     sc.v[kept - 1].mod);
            free(sc.v[kept - 1].rel);
            free(sc.v[kept - 1].lazy_name);
            free(sc.v[kept - 1].mod);
            free(sc.v[kept - 1].mem);
            sc.v[kept - 1] = sc.v[i];
        } else {
            sc.v[kept++] = sc.v[i];
        }
    }
    sc.n = kept;
    /* Classify and size the appended table entries. New folders: every
       parent of a mod file or empty folder the image does not have. */
    typedef struct {
        char *path;
        uint32_t eo;
    } NewDir;
    NewDir *newdirs = NULL;
    uint32_t nnewdirs = 0, capnewdirs = 0;
    uint64_t file_extra = 0;
    uint32_t nover = 0, nnew = 0;
    bool bad = false;
    for (uint32_t i = 0; i < sc.n && !bad; i++) {
        uint32_t eo, par;
        uint64_t at, size;
        if (mods_find_entry(&tabs, sc.v[i].rel, 1, &eo, &par, &at, &size)) {
            nover++;
        } else {
            nnew++;
            const char *slash = strrchr(sc.v[i].rel, '/');
            file_extra += 0x20 + align_up(slash ? strlen(slash + 1) : strlen(sc.v[i].rel), 4);
        }
    }
    /* Collect missing parent folders (files and empty folders). */
    for (uint32_t pass = 0; pass < 2 && !bad; pass++) {
        uint32_t total = pass ? sc.ndirs : sc.n;
        for (uint32_t i = 0; i < total && !bad; i++) {
            const char *rel = pass ? sc.dirs[i] : sc.v[i].rel;
            char buf[O2N_ROMFS_PATH_MAX + 1];
            snprintf(buf, sizeof(buf), "%s", rel);
            /* Every proper prefix that is a folder of this path. */
            for (char *s = buf; *s; s++) {
                if (*s != '/' && !(pass && s[1] == 0)) {
                    continue;
                }
                char saved = *s;
                if (*s == '/') {
                    *s = 0;
                }
                uint32_t eo, par;
                uint64_t at, size;
                bool exists = mods_find_entry(&tabs, buf, 0, &eo, &par, &at, &size);
                if (!exists) {
                    for (uint32_t k = 0; k < nnewdirs && !exists; k++) {
                        exists = strcmp(newdirs[k].path, buf) == 0;
                    }
                }
                if (!exists) {
                    if (nnewdirs >= MODS_MAX_DIRS) {
                        bad = true;
                    } else {
                        if (nnewdirs == capnewdirs) {
                            uint32_t cap = capnewdirs ? capnewdirs * 2 : 32;
                            NewDir *v = (NewDir *)realloc(newdirs, cap * sizeof(NewDir));
                            if (!v) {
                                bad = true;
                            } else {
                                newdirs = v;
                                capnewdirs = cap;
                            }
                        }
                        if (!bad) {
                            newdirs[nnewdirs].path = strdup(buf);
                            newdirs[nnewdirs].eo = 0;
                            bad = !newdirs[nnewdirs].path;
                            nnewdirs += !bad;
                        }
                    }
                }
                *s = saved;
                if (bad) {
                    break;
                }
            }
        }
    }
    if (bad) {
        O2N_ERR("mods: too many new folders or out of memory; the original image is served");
        image_tabs_free(&tabs);
        for (uint32_t k = 0; k < nnewdirs; k++) {
            free(newdirs[k].path);
        }
        free(newdirs);
        goto fail;
    }
    uint64_t dir_extra = 0;
    for (uint32_t k = 0; k < nnewdirs; k++) {
        const char *slash = strrchr(newdirs[k].path, '/');
        dir_extra += 0x18 + align_up(slash ? strlen(slash + 1) : strlen(newdirs[k].path), 4);
    }
    uint64_t dh_sz = tabs.hashn[0] * 4, fh_sz = tabs.hashn[1] * 4;
    uint64_t dt_alloc = tabs.tab_size[0] + dir_extra, ft_alloc = tabs.tab_size[1] + file_extra;
    uint64_t meta_len = dh_sz + dt_alloc + fh_sz + ft_alloc;
    uint8_t *meta = (uint8_t *)calloc(1, meta_len ? (size_t)meta_len : 1);
    if (!meta) {
        O2N_ERR("mods: no memory for %lu KiB of patched tables; the original image is served",
                (unsigned long)(meta_len >> 10));
        image_tabs_free(&tabs);
        for (uint32_t k = 0; k < nnewdirs; k++) {
            free(newdirs[k].path);
        }
        free(newdirs);
        goto fail;
    }
    uint8_t *dh = meta, *dt = dh + dh_sz, *fh = dt + dt_alloc, *ft = fh + fh_sz;
    memcpy(dh, tabs.hash[0], dh_sz);
    memcpy(dt, tabs.tab[0], tabs.tab_size[0]);
    memcpy(fh, tabs.hash[1], fh_sz);
    memcpy(ft, tabs.tab[1], tabs.tab_size[1]);
    /* Upstream mod packs (prueba130) patch file-table words through image
       ranges; fold those words into our table copy so pack mods and folder
       mods compose. Folder overrides below overwrite their own entries. */
    {
        uint8_t hh[8];
        if (g_image_novl && image_read_raw(0x38, (uint64_t)(uintptr_t)hh, sizeof(hh)) == 0) {
            const uint64_t file_tab = o2n_rd64(hh);
            uint32_t folded = 0;
            for (uint32_t i = 0; i < g_image_novl; i++) {
                const ImageOvl *ov = &g_image_ovl[i];
                if (ov->src == IMAGE_SRC_MEM && ov->length == 16 && ov->at >= file_tab + 8 &&
                    ov->at + 16 <= file_tab + tabs.tab_size[1]) {
                    memcpy(ft + (ov->at - file_tab), (const void *)(uintptr_t)ov->data, 16);
                    folded++;
                }
            }
            if (folded) {
                O2N_INFO("mods: %u upstream pack file(s) folded into the folder-mods tables", folded);
            }
        }
    }
    uint64_t dt_used = tabs.tab_size[0], ft_used = tabs.tab_size[1];
    /* New folders, parents first (shorter paths first). */
    for (uint32_t a = 0; a < nnewdirs; a++) {
        for (uint32_t b = a + 1; b < nnewdirs; b++) {
            if (strlen(newdirs[b].path) < strlen(newdirs[a].path)) {
                NewDir tmp = newdirs[a];
                newdirs[a] = newdirs[b];
                newdirs[b] = tmp;
            }
        }
    }
    for (uint32_t k = 0; k < nnewdirs; k++) {
        const char *path = newdirs[k].path;
        const char *slash = strrchr(path, '/');
        const char *name = slash ? slash + 1 : path;
        size_t name_len = strlen(name);
        uint32_t parent = 0;
        if (slash) {
            char pbuf[O2N_ROMFS_PATH_MAX + 1];
            snprintf(pbuf, sizeof(pbuf), "%.*s", (int)(slash - path), path);
            uint32_t eo, par;
            uint64_t at, size;
            if (mods_find_entry(&tabs, pbuf, 0, &eo, &par, &at, &size)) {
                parent = eo;
            } else {
                for (uint32_t j = 0; j < k; j++) {
                    if (strcmp(newdirs[j].path, pbuf) == 0) {
                        parent = newdirs[j].eo;
                    }
                }
            }
        }
        uint32_t eo = (uint32_t)dt_used;
        newdirs[k].eo = eo;
        uint8_t *e = dt + eo;
        uint32_t b = o2n_romfs_hash(parent, name, name_len) % (uint32_t)tabs.hashn[0];
        o2n_wr32(e, parent);
        o2n_wr32(e + 4, o2n_rd32(dt + parent + 8)); /* sibling: parent's old first child */
        o2n_wr32(e + 8, O2N_ROMFS_EMPTY);
        o2n_wr32(e + 12, O2N_ROMFS_EMPTY);
        o2n_wr32(e + 16, o2n_rd32(dh + (uint64_t)b * 4));
        o2n_wr32(dh + (uint64_t)b * 4, eo);
        o2n_wr32(e + 20, (uint32_t)name_len);
        memcpy(e + 0x18, name, name_len);
        o2n_wr32(dt + parent + 8, eo);
        dt_used += 0x18 + align_up(name_len, 4);
        O2N_INFO("mods: new folder %s", path);
    }
    /* Mod file bytes appended past the image, 16-byte aligned. */
    uint64_t cursor = align_up(g_image_virt > g_image_size ? g_image_virt : g_image_size, 16); /* past upstream mod packs too */
    uint64_t appended = 0;
    for (uint32_t i = 0; i < sc.n; i++) {
        ModFile *m = &sc.v[i];
        m->at = cursor;
        cursor += align_up(m->size, 16);
        appended += m->size;
        m->lazy.lazy = 1;
        m->lazy.part = -1;
        m->lazy.name = m->lazy_name;
        uint32_t eo, par;
        uint64_t at, size;
        if (mods_find_entry(&tabs, m->rel, 1, &eo, &par, &at, &size)) {
            uint8_t *e = ft + eo;
            o2n_wr64(e + 8, m->at - tabs.data);
            o2n_wr64(e + 16, m->size);
            O2N_INFO("mods: %s overrides the image's file (mod %s, 0x%lx -> 0x%lx bytes)",
                     m->rel, m->mod, (unsigned long)size, (unsigned long)m->size);
        } else {
            const char *slash = strrchr(m->rel, '/');
            const char *name = slash ? slash + 1 : m->rel;
            size_t name_len = strlen(name);
            uint32_t parent = 0;
            if (slash) {
                char pbuf[O2N_ROMFS_PATH_MAX + 1];
                snprintf(pbuf, sizeof(pbuf), "%.*s", (int)(slash - m->rel), m->rel);
                uint32_t deo, dpar;
                uint64_t dat, dsize;
                if (mods_find_entry(&tabs, pbuf, 0, &deo, &dpar, &dat, &dsize)) {
                    parent = deo;
                } else {
                    for (uint32_t j = 0; j < nnewdirs; j++) {
                        if (strcmp(newdirs[j].path, pbuf) == 0) {
                            parent = newdirs[j].eo;
                        }
                    }
                }
            }
            uint32_t neo = (uint32_t)ft_used;
            uint8_t *e = ft + neo;
            uint32_t b = o2n_romfs_hash(parent, name, name_len) % (uint32_t)tabs.hashn[1];
            o2n_wr32(e, parent);
            o2n_wr32(e + 4, o2n_rd32(dt + parent + 12)); /* sibling: old first file */
            o2n_wr64(e + 8, m->at - tabs.data);
            o2n_wr64(e + 16, m->size);
            o2n_wr32(e + 24, o2n_rd32(fh + (uint64_t)b * 4));
            o2n_wr32(fh + (uint64_t)b * 4, neo);
            o2n_wr32(e + 28, (uint32_t)name_len);
            memcpy(e + 0x20, name, name_len);
            o2n_wr32(dt + parent + 12, neo);
            ft_used += 0x20 + align_up(name_len, 4);
            O2N_INFO("mods: %s is a new file (mod %s, 0x%lx bytes)", m->rel, m->mod,
                     (unsigned long)m->size);
        }
    }
    image_tabs_free(&tabs);
    for (uint32_t k = 0; k < nnewdirs; k++) {
        free(newdirs[k].path);
    }
    free(newdirs);
    for (uint32_t i = 0; i < sc.ndirs; i++) {
        free(sc.dirs[i]);
    }
    free(sc.dirs);
    /* Header pointing at the patched tables, past the appended bytes. */
    if (image_read_raw(0, (uint64_t)(uintptr_t)g_mods_header, sizeof(g_mods_header)) != 0) {
        O2N_ERR("mods: the image header is not readable; the original image is served");
        free(meta);
        goto fail;
    }
    uint64_t meta_at = align_up(cursor, 4);
    o2n_wr64(g_mods_header + 0x08, meta_at);
    o2n_wr64(g_mods_header + 0x10, dh_sz);
    o2n_wr64(g_mods_header + 0x18, meta_at + dh_sz);
    o2n_wr64(g_mods_header + 0x20, dt_used);
    o2n_wr64(g_mods_header + 0x28, meta_at + dh_sz + dt_alloc);
    o2n_wr64(g_mods_header + 0x30, fh_sz);
    o2n_wr64(g_mods_header + 0x38, meta_at + dh_sz + dt_alloc + fh_sz);
    o2n_wr64(g_mods_header + 0x40, ft_used);
    g_mods_meta = meta;
    g_mods_meta_at = meta_at;
    g_mods_meta_len = meta_len;
    g_mods_size = meta_at + meta_len;
    g_mod_files = sc.v;
    g_nmod_files = sc.n;
    g_mods_root = strdup(mods_dir + strlen(dev));
    if (!g_mods_root || sd->s.object_id == 0) {
        O2N_ERR("mods: the SD session is not a domain to open mod files from; the original "
                "image is served");
        goto fail;
    }
    o2n_romfs_mods_set_lazy(sd->s.session, sd->s.object_id, g_mods_root);
    g_storage.size = g_mods_size;
    g_storage.read = mods_storage_read;
    g_storage.ctx = NULL;
    o2n_ipc_set_rom_storage(&g_storage);
    O2N_INFO("mods: %u mod(s), %u file(s) served over the image (%u override, %u new, %u new "
             "folder(s), 0x%lx appended bytes, tables %lu KiB; indexed in %lu ms)",
             nmods, sc.n, nover, nnew, nnewdirs, (unsigned long)appended,
             (unsigned long)(meta_len >> 10),
             (unsigned long)(armTicksToNs(armGetSystemTick() - t0) / 1000000ull));
    return;
fail:
    for (uint32_t i = 0; i < sc.n; i++) {
        free(sc.v[i].rel);
        free(sc.v[i].lazy_name);
        free(sc.v[i].mod);
        free(sc.v[i].mem);
    }
    free(sc.v);
    for (uint32_t i = 0; i < sc.ndirs; i++) {
        free(sc.dirs[i]);
    }
    free(sc.dirs);
}

/* One mod's pack: its files placed from *virt on, two ranges each into ov
   (the file, and its offset and size in the image's file table, from
   words). Returns how many ranges, or -1 with err set. */
static int mod_open(const char *path, uint32_t src, const ImageTabs *tabs, uint64_t file_tab,
                    ImageOvl *ov, uint32_t nov, uint64_t *virt, uint64_t *bytes, char *err,
                    size_t errsz)
{
    static FsFile files[1u + O2N_MOD_MAX];
    const char *dev = "sdmc:";
    FsFileSystem *sd = fsdevGetDeviceFileSystem("sdmc");
    FsFile *f = &files[src];
    if (!sd || strncmp(path, dev, strlen(dev)) != 0 ||
        R_FAILED(fsFsOpenFile(sd, path + strlen(dev), FsOpenMode_Read, f))) {
        snprintf(err, errsz, "it is not there");
        return -1;
    }
    s64 size = 0;
    u64 got = 0;
    uint8_t head[O2N_ROVL_HEADER], *tab = NULL, *buf = NULL;
    uint64_t (*words)[2] = NULL;
    int n = -1;
    uint32_t count = 0;
    if (R_FAILED(fsFileGetSize(f, &size)) ||
        R_FAILED(fsFileRead(f, 0, head, sizeof(head), FsReadOption_None, &got)) ||
        got != sizeof(head) || memcmp(head, O2N_MODF_MAGIC, 8) != 0 ||
        o2n_rd32(head + 12) != O2N_MODF_ENTRY || !(count = o2n_rd32(head + 8)) ||
        count > O2N_MODF_FILES) {
        snprintf(err, errsz, "it is not a mod pack of this version");
        goto out;
    }
    const uint64_t tabn = (uint64_t)count * O2N_MODF_ENTRY;
    tab = malloc(tabn);
    buf = malloc(O2N_ROVL_CHECK);
    words = calloc(count, sizeof(*words)); /* kept: the ranges point into it */
    if (!tab || !buf || !words ||
        R_FAILED(fsFileRead(f, O2N_ROVL_HEADER, tab, tabn, FsReadOption_None, &got)) ||
        got != tabn) {
        snprintf(err, errsz, "its table cannot be read");
        goto out;
    }
    uint32_t r = 0;
    uint64_t v = *virt, sum = 0;
    for (uint32_t i = 0; i < count; i++) {
        uint8_t *e = tab + (size_t)i * O2N_MODF_ENTRY;
        e[0xFF] = 0;
        const char *name = (const char *)e;
        const uint64_t len = o2n_rd64(e + 0x100), at = o2n_rd64(e + 0x108),
                       was = o2n_rd64(e + 0x110), check = o2n_rd64(e + 0x118);
        uint64_t old_at = 0, old = 0;
        uint32_t eo = 0;
        if (!len || at > (uint64_t)size || len > (uint64_t)size - at) {
            snprintf(err, errsz, "file %u is outside the pack", i);
            goto out;
        }
        if (!image_find_entry(tabs, name, &old_at, &old, &eo)) {
            snprintf(err, errsz, "the game has no %.80s", name);
            goto out;
        }
        if (was) {
            const uint64_t c = was < O2N_ROVL_CHECK ? was : O2N_ROVL_CHECK;
            if (old != was || image_read_raw(old_at, (uint64_t)(uintptr_t)buf, c) != 0 ||
                o2n_fnv64(O2N_FNV64_INIT, buf, c) != check) {
                snprintf(err, errsz, "it was made for another version of %.80s", name);
                goto out;
            }
        }
        const uint64_t word_at = file_tab + eo + 8;
        bool twice = false;
        for (uint32_t k = 0; k < nov + r && !twice; k++) {
            twice = ov[k].src == IMAGE_SRC_MEM && ov[k].at == word_at;
        }
        if (twice) {
            continue;
        }
        words[i][0] = v - tabs->data;
        words[i][1] = len;
        ov[nov + r++] = (ImageOvl){word_at, 16, (uint64_t)(uintptr_t)words[i], IMAGE_SRC_MEM};
        ov[nov + r++] = (ImageOvl){v, len, at, src};
        v = (v + len + 0x3FFFu) & ~0x3FFFull;
        sum += len;
    }
    g_image_src[src] = (O2nRomfsHandle){.session = f->s.session, .object = f->s.object_id};
    *virt = v;
    *bytes += sum;
    n = (int)r;
out:
    free(tab);
    free(buf);
    if (n < 0) {
        free(words);
        fsFileClose(f);
    }
    return n;
}

void o2n_romfs_mods_start(const char *dir, const char *const *packs, uint32_t npacks)
{
    if (!npacks) {
        return;
    }
    if (!g_image_nparts) {
        O2N_ERR("mods: only a game served from its RomFS image takes them; none is used");
        return;
    }
    const u64 t0 = armGetSystemTick();
    ImageTabs tabs;
    char err[160] = "";
    if (!image_tabs_load(&tabs, err, sizeof(err))) {
        O2N_ERR("mods: %s; none is used", err);
        return;
    }
    uint8_t h[8];
    const uint32_t base = g_image_novl;
    ImageOvl *ov = calloc(base + 2u * O2N_MODF_FILES * O2N_MOD_MAX, sizeof(*ov));
    if (!ov || image_read_raw(0x38, (uint64_t)(uintptr_t)h, sizeof(h)) != 0) {
        O2N_ERR("mods: no memory for their files; none is used");
        free(ov);
        image_tabs_free(&tabs);
        return;
    }
    if (base) {
        memcpy(ov, g_image_ovl, base * sizeof(*ov));
    }
    uint32_t n = base;
    uint64_t virt = (g_image_size + 0x3FFFu) & ~0x3FFFull, bytes = 0;
    for (uint32_t i = 0; i < npacks && i < O2N_MOD_MAX; i++) {
        char path[O2N_PATH_MAX];
        if (snprintf(path, sizeof(path), "%s/mods/%s.pack", dir, packs[i]) >= (int)sizeof(path)) {
            continue;
        }
        const int got = mod_open(path, 1u + i, &tabs, o2n_rd64(h), ov, n, &virt, &bytes, err,
                                 sizeof(err));
        if (got < 0) {
            O2N_ERR("mods: %s is not used: %s", path, err);
            continue;
        }
        n += (uint32_t)got;
        O2N_INFO("mods: %s: %u files of the game replaced", path, (uint32_t)got / 2u);
    }
    image_tabs_free(&tabs);
    qsort(ov, n, sizeof(*ov), image_ovl_cmp);
    for (uint32_t i = 1; i < n; i++) {
        if (ov[i - 1].at + ov[i - 1].length > ov[i].at) {
            O2N_ERR("mods: two ranges overlap in the image; none is used");
            n = base;
        }
    }
    if (n == base) {
        free(ov);
        return;
    }
    ImageOvl *old = g_image_ovl; /* the game has not started: nobody reads it */
    g_image_novl = n;
    g_image_virt = virt;
    g_storage.size = virt;
    __atomic_store_n(&g_image_ovl, ov, __ATOMIC_RELEASE);
    free(old);
    O2N_INFO("mods: 0x%lx bytes served from their packs (%lu ms)", (unsigned long)bytes,
             (unsigned long)(armTicksToNs(armGetSystemTick() - t0) / 1000000ull));
}

void o2n_romfs_overlay_start(const char *path)
{
    if (g_image_nparts) {
        image_overlay_start(path);
        return;
    }
    const char *dev = "sdmc:";
    if (!g_handles || !g_names || strncmp(path, dev, strlen(dev)) != 0) {
        return;
    }
    FsFileSystem *sd = fsdevGetDeviceFileSystem("sdmc");
    struct stat st;
    if (!sd || stat(path, &st) != 0) {
        return; /* no pack: the game's own bytes */
    }
    s64 size = 0;
    Result rc = fsFsOpenFile(sd, path + strlen(dev), FsOpenMode_Read, &g_ovl_file);
    if (R_SUCCEEDED(rc)) {
        rc = fsFileGetSize(&g_ovl_file, &size);
    }
    if (R_FAILED(rc)) {
        O2N_ERR("romfs: open %s: 0x%x; the game's own bytes are served", path, rc);
        return;
    }
    size_t tab = O2N_ROVL_HEADER + (size_t)O2N_ROVL_MAX * O2N_ROVL_ENTRY;
    if ((uint64_t)size < tab) {
        tab = (size_t)size;
    }
    uint8_t *buf = (uint8_t *)malloc(tab > O2N_ROVL_CHECK ? tab : O2N_ROVL_CHECK);
    O2nRovlEntry *ents = (O2nRovlEntry *)calloc(O2N_ROVL_MAX, sizeof(O2nRovlEntry));
    g_ovl = (O2nRovl *)calloc(O2N_ROVL_MAX, sizeof(O2nRovl));
    u64 got = 0;
    char err[128] = "";
    int n = -1;
    if (buf && ents && g_ovl &&
        R_SUCCEEDED(fsFileRead(&g_ovl_file, 0, buf, tab, FsReadOption_None, &got)) &&
        got == tab) {
        n = o2n_rovl_parse(buf, tab, (uint64_t)size, ents, O2N_ROVL_MAX, err, sizeof(err));
    } else {
        snprintf(err, sizeof(err), "cannot read its entry table");
    }
    uint32_t kept = 0, files = 0, last = UINT32_MAX;
    uint64_t bytes = 0;
    for (int i = 0; i < n; i++) {
        uint32_t e = UINT32_MAX;
        for (uint32_t k = 0; k < g_img.file_count && e == UINT32_MAX; k++) {
            uint32_t ek = g_img.files[k].entry;
            if (g_names[ek] && strcmp(g_names[ek], ents[i].path) == 0) {
                e = ek;
            }
        }
        if (e == UINT32_MAX) {
            O2N_ERR("romfs: %s names %s, which the RomFS does not have; left out", O2N_ROVL_NAME,
                    ents[i].path);
            continue;
        }
        if (!overlay_check(&ents[i], e, buf)) {
            continue;
        }
        /* Sorted by entry, then offset (the pack sorts by path). */
        uint32_t at = kept;
        while (at && (g_ovl[at - 1].entry > e ||
                      (g_ovl[at - 1].entry == e && g_ovl[at - 1].offset > ents[i].offset))) {
            g_ovl[at] = g_ovl[at - 1];
            at--;
        }
        g_ovl[at] = (O2nRovl){e, ents[i].offset, ents[i].length, ents[i].data};
        kept++;
        files += e != last;
        last = e;
        bytes += ents[i].length;
    }
    free(ents);
    free(buf);
    if (n < 0) {
        O2N_ERR("romfs: %s: %s; the game's own bytes are served", path, err);
    }
    if (!kept) {
        fsFileClose(&g_ovl_file);
        free(g_ovl);
        g_ovl = NULL;
        return;
    }
    O2nRomfsHandle h = {.session = g_ovl_file.s.session, .object = g_ovl_file.s.object_id};
    o2n_romfs_io_set_overlay(g_ovl, kept, &h);
    O2N_INFO("romfs: %s: %u of %d ranges over %u file(s) are served from it (0x%lx bytes of "
             "the files)",
             O2N_ROVL_NAME, kept, n, files, (unsigned long)bytes);
}

/* --- DLC (o2n/dlc.h) ------------------------------------------------------
   Each DLC folder the rules let through becomes an image of its own, served
   for fsp-srv 202. Every file of it is opened when first read, from the
   slots the base game's files past its boot budget use, so the base game's
   open files stay as they are; the read check's file is closed again. */

_Static_assert(O2N_ROMFS_IMAGES == 1u + O2N_DLC_MAX, "an image for the base game and each DLC");

/* Memory the DLC images keep at most (their tables, names, handles and
   file states), so DLC cannot take the launcher heap the later boot steps
   need; a DLC past it is not served. */
#define DLC_KEEP_MAX (8u << 20)
/* The runtime heap the boot steps between the DLC and the graphics start
   take (lazy memory, RAM compression's bookkeeping), on top of the
   graphics start's own (o2n_gfx_start_heap) when o2n_gfx_keep_heap did
   not keep that. */
#define DLC_HEAP_MARGIN (4u << 20)
/* dlc/ entries with a DLC folder's name looked at at most. */
#define DLC_SCAN_MAX 256u

typedef struct {
    O2nRomfsServe serve;
    O2nRomfsImage img;
    O2nRomfsHandle *handles;      /* by entry */
    O2nRomfsHandle *part_handles; /* each file part, or each data part of a packed image */
    uint64_t *part_sizes;
    O2nRomfsLazy *lazy; /* each file on the card */
    const char **names; /* by entry, the walk's paths */
    char *root;         /* card path of the romfs folder or pack */
    O2nIpcRomStorage storage;
    uint32_t n; /* entries */
} Dlc;

static O2nDlcSet g_dlc_set;
static uint64_t g_dlc_kept; /* bytes the DLC served keep */

static void dlc_free(Dlc *d)
{
    if (!d) {
        return;
    }
    o2n_romfs_io_drop(&d->serve);
    for (uint32_t i = 0; d->names && i < d->n; i++) {
        free((void *)d->names[i]);
    }
    free(d->names);
    free(d->handles);
    free(d->part_handles);
    free(d->part_sizes);
    free(d->lazy);
    free(d->root);
    o2n_romfs_free(&d->img);
    free(d);
}

/* The first CHECK_BYTES of one file of d through its read path (the file
   opened at the read and closed after) against stdio. path: the card path
   of the romfs folder or pack ("sdmc:/..."). */
static bool dlc_check(Dlc *d, const char *path, bool packed, const Walk *w,
                      const uint64_t *bases, const O2nRomfsPackIndex *ix)
{
    for (uint32_t i = 0; i < w->n; i++) {
        char full[O2N_PATH_MAX + O2N_ROMFS_PATH_MAX + 128];
        uint64_t at = 0;
        if (w->e[i].dir || w->e[i].size < CHECK_BYTES || (!packed && w->nparts[i])) {
            continue;
        }
        if (packed) {
            uint32_t k;
            uint64_t left;
            if (!o2n_romfs_part_at(ix->sizes, ix->parts, bases[i], &k, &at, &left) ||
                left < CHECK_BYTES) {
                continue;
            }
            snprintf(full, sizeof(full), "%s/%u", path, k);
        } else {
            snprintf(full, sizeof(full), "%s/%s", path, d->names[i]);
        }
        uint8_t *raw = (uint8_t *)malloc(CHECK_BYTES), want[CHECK_BYTES];
        FILE *f = fopen(full, "rb");
        bool have = f && fseek(f, (long)at, SEEK_SET) == 0 &&
                    fread(want, 1, CHECK_BYTES, f) == CHECK_BYTES;
        if (f) {
            fclose(f);
        }
        uint32_t rc = raw ? o2n_romfs_io_read_entry(&d->serve, i, 0, (uint64_t)(uintptr_t)raw,
                                                    CHECK_BYTES)
                          : 1;
        bool same = have && rc == 0 && memcmp(raw, want, CHECK_BYTES) == 0;
        o2n_romfs_io_drop(&d->serve);
        O2N_INFO("dlc %016lx: read check on %s: result 0x%x, %s", (unsigned long)d->serve.id,
                 d->names[i], rc, same ? "same as stdio" : "DIFFERENT from stdio");
        free(raw);
        return same;
    }
    O2N_INFO("dlc %016lx: no file of %u bytes to check the read path with",
             (unsigned long)d->serve.id, CHECK_BYTES);
    return true;
}

/* The sizes of the np parts of a file stored in parts (path: its parts
   folder) into sizes; whether they add up to total. */
static bool dlc_part_sizes(const char *path, uint32_t np, uint64_t total, uint64_t *sizes)
{
    uint64_t sum = 0;
    for (uint32_t k = 0; k < np; k++) {
        char pp[O2N_PATH_MAX + O2N_ROMFS_PATH_MAX + 160];
        struct stat st;
        snprintf(pp, sizeof(pp), "%s/%u", path, k);
        if (stat(pp, &st) != 0 || !S_ISREG(st.st_mode)) {
            return false;
        }
        sizes[k] = (uint64_t)st.st_size;
        sum += sizes[k];
    }
    return sum == total;
}

/* Builds the image of DLC id from its folder dir ("sdmc:/.../dlc/<id>"),
   as image `image`. A DLC that only unlocks content in the game (a file of
   a few bytes) is served like any other. NULL when it is not served
   (logged): no romfs, a bad tree, past the memory DLC may keep, too little
   heap left, or a read check that fails. */
static Dlc *dlc_build(FsFileSystem *sd, const char *dir, uint64_t id, uint32_t image)
{
    const char *dev = "sdmc:";
    unsigned long lid = (unsigned long)id;
    uint32_t index = o2n_dlc_index(id);
    u64 t0 = armGetSystemTick();
    char romfs[O2N_PATH_MAX + 64], pack[O2N_PATH_MAX + 80], index_path[O2N_PATH_MAX + 96];
    snprintf(romfs, sizeof(romfs), "%s/romfs", dir);
    snprintf(pack, sizeof(pack), "%s%s", romfs, O2N_ROMFS_PACK_SUFFIX);
    snprintf(index_path, sizeof(index_path), "%s/%s", pack, O2N_ROMFS_PACK_INDEX);
    struct stat st;
    bool packed = stat(index_path, &st) == 0;
    if (!packed && (stat(romfs, &st) != 0 || !S_ISDIR(st.st_mode))) {
        O2N_ERR("dlc %016lx: no romfs folder and no romfs%s in its folder; not served", lid,
                O2N_ROMFS_PACK_SUFFIX);
        return NULL;
    }
    Walk w = {0};
    uint64_t *bases = NULL;
    O2nRomfsPackIndex ix = {0};
    Dlc *d = NULL;
    bool ok;
    if (packed) {
        ok = pack_read(index_path, &w, &bases, &ix);
        if (!ok) {
            O2N_ERR("dlc %016lx: its packed RomFS cannot be read; not served", lid);
        }
    } else {
        w.e = (O2nRomfsEntry *)calloc(ROMFS_MAX_ENTRIES, sizeof(O2nRomfsEntry));
        w.nparts = (uint8_t *)calloc(ROMFS_MAX_ENTRIES, 1);
        ok = w.e && w.nparts && walk(&w, romfs, "");
        if (!ok) {
            O2N_ERR("dlc %016lx: %s; not served", lid,
                    !w.e || !w.nparts ? "out of memory"
                    : w.full          ? "more than 32768 files and folders (a packed RomFS has "
                                        "no such limit)"
                                      : "its romfs folder cannot be read");
        }
    }
    uint64_t bytes = 0;
    uint32_t files = 0, nlazy = 0;
    uint64_t names = 0;
    for (uint32_t i = 0; ok && i < w.n; i++) {
        names += strlen(w.e[i].path) + 1;
        if (!w.e[i].dir) {
            bytes += w.e[i].size;
            files++;
            nlazy += !packed && w.nparts[i] ? w.nparts[i] : 1u;
        }
    }
    char err[160] = "";
    d = ok ? (Dlc *)calloc(1, sizeof(Dlc)) : NULL;
    if (ok && (!d || o2n_romfs_build(w.e, w.n, &d->img, err, sizeof(err)) != 0)) {
        O2N_ERR("dlc %016lx: %s; not served", lid, d ? err : "out of memory");
        ok = false;
    }
    /* What it keeps: the image's tables, the names, a handle per entry and
       per part, and a state per file on the card. */
    uint32_t nparts = packed ? ix.parts : w.parts;
    if (packed) {
        nlazy = ix.parts;
    }
    uint64_t cost = ok ? sizeof(Dlc) + d->img.meta_size +
                             (uint64_t)d->img.file_count * sizeof(O2nRomfsFile) + names +
                             (uint64_t)w.n * (sizeof(char *) + sizeof(O2nRomfsHandle)) +
                             (uint64_t)nparts * (sizeof(O2nRomfsHandle) + sizeof(uint64_t)) +
                             (uint64_t)nlazy * sizeof(O2nRomfsLazy)
                       : 0;
    if (ok && g_dlc_kept + cost > DLC_KEEP_MAX) {
        O2N_ERR("dlc %016lx: it needs %lu KiB of tables, and DLC may keep %u KiB in all (%lu KiB "
                "kept); not served",
                lid, (unsigned long)(cost >> 10), DLC_KEEP_MAX >> 10,
                (unsigned long)(g_dlc_kept >> 10));
        ok = false;
    }
    if (ok) {
        d->n = w.n;
        d->names = (const char **)calloc(w.n ? w.n : 1, sizeof(char *));
        d->handles = (O2nRomfsHandle *)calloc(w.n ? w.n : 1, sizeof(O2nRomfsHandle));
        d->part_handles = (O2nRomfsHandle *)calloc(nparts ? nparts : 1, sizeof(O2nRomfsHandle));
        d->part_sizes = (uint64_t *)calloc(nparts ? nparts : 1, sizeof(uint64_t));
        d->lazy = (O2nRomfsLazy *)calloc(nlazy ? nlazy : 1, sizeof(O2nRomfsLazy));
        d->root = strdup((packed ? pack : romfs) + strlen(dev));
        ok = d->names && d->handles && d->part_handles && d->part_sizes && d->lazy && d->root;
        if (!ok) {
            O2N_ERR("dlc %016lx: out of memory; not served", lid);
        }
    }
    /* The names take the walk's paths over. */
    for (uint32_t i = 0; ok && i < w.n; i++) {
        d->names[i] = w.e[i].path;
        w.e[i].path = NULL;
    }
    if (ok && packed) {
        for (uint32_t k = 0; k < ix.parts; k++) {
            char pp[O2N_PATH_MAX + 96];
            snprintf(pp, sizeof(pp), "%s/%u", pack, k);
            uint64_t have = stat(pp, &st) == 0 ? (uint64_t)st.st_size : 0;
            if (have != ix.sizes[k]) {
                O2N_ERR("dlc %016lx: data part %s is 0x%lx bytes, the index says 0x%lx; not "
                        "served",
                        lid, pp, (unsigned long)have, (unsigned long)ix.sizes[k]);
                ok = false;
                break;
            }
            d->lazy[k] = (O2nRomfsLazy){.lazy = 1, .part = (int16_t)k};
            d->part_handles[k].lazy = &d->lazy[k];
            d->part_sizes[k] = ix.sizes[k];
        }
        for (uint32_t i = 0; ok && i < w.n; i++) {
            if (!w.e[i].dir) {
                d->handles[i] = (O2nRomfsHandle){.nparts = ix.parts,
                                                 .parts = d->part_handles,
                                                 .part_sizes = d->part_sizes,
                                                 .base = bases[i]};
            }
        }
    } else if (ok) {
        uint32_t u = 0, p = 0;
        for (uint32_t i = 0; ok && i < w.n; i++) {
            if (w.e[i].dir) {
                continue;
            }
            if (!w.nparts[i]) {
                d->lazy[u] = (O2nRomfsLazy){.lazy = 1, .part = -1, .name = d->names[i]};
                d->handles[i].lazy = &d->lazy[u++];
                continue;
            }
            char pp[O2N_PATH_MAX + O2N_ROMFS_PATH_MAX + 96];
            snprintf(pp, sizeof(pp), "%s/%s%s", romfs, d->names[i], O2N_ROMFS_PARTS_SUFFIX);
            if (!dlc_part_sizes(pp, w.nparts[i], w.e[i].size, &d->part_sizes[p])) {
                O2N_ERR("dlc %016lx: the parts of %s changed since they were listed; not served",
                        lid, d->names[i]);
                ok = false;
                break;
            }
            for (uint32_t k = 0; k < w.nparts[i]; k++) {
                d->lazy[u] = (O2nRomfsLazy){.lazy = 1, .part = (int16_t)k, .name = d->names[i]};
                d->part_handles[p + k].lazy = &d->lazy[u++];
            }
            d->handles[i] = (O2nRomfsHandle){.nparts = w.nparts[i],
                                             .parts = &d->part_handles[p],
                                             .part_sizes = &d->part_sizes[p]};
            p += w.nparts[i];
        }
    }
    if (ok) {
        d->serve = (O2nRomfsServe){.img = &d->img,
                                   .handles = d->handles,
                                   .names = d->names,
                                   .fs_session = sd->s.session,
                                   .fs_object = sd->s.object_id,
                                   .root = d->root,
                                   .image = image,
                                   .id = id};
        ok = dlc_check(d, packed ? pack : romfs, packed, &w, bases, &ix);
        if (!ok) {
            O2N_ERR("dlc %016lx: the read path does not match stdio; not served", lid);
        }
    }
    free(bases);
    free_walk(&w);
    /* The graphics start later takes the GPU driver's memory and the
       framebuffers from the same heap: a DLC that leaves too little for
       them is not served, so the game starts without it. */
    uint64_t tmem, fb;
    o2n_gfx_start_heap(&tmem, &fb);
    if (o2n_gfx_heap_kept()) {
        tmem = fb = 0;
    }
    if (ok && !o2n_heap_room(tmem, fb, DLC_HEAP_MARGIN)) {
        char heap[192];
        o2n_heap_text(heap, sizeof(heap), true);
        O2N_ERR("dlc %016lx: the runtime heap left after it cannot hold the GPU driver's memory "
                "(%lu KiB, 0 when kept) and the framebuffers (%lu KiB) with %u KiB to spare; not "
                "served",
                lid, (unsigned long)(tmem >> 10), (unsigned long)(fb >> 10),
                DLC_HEAP_MARGIN >> 10);
        O2N_ERR("dlc %016lx: runtime heap: %s", lid, heap);
        ok = false;
    }
    if (!ok) {
        dlc_free(d);
        return NULL;
    }
    g_dlc_kept += cost;
    d->storage.size = d->img.size;
    d->storage.read = o2n_romfs_io_read;
    d->storage.ctx = &d->serve;
    O2N_INFO("dlc %016lx: index %u, %u file(s), %lu bytes, image 0x%lx bytes (%s), built in %lu "
             "ms; served",
             lid, index, files, (unsigned long)bytes, (unsigned long)d->img.size,
             packed ? "packed RomFS" : "romfs folder",
             (unsigned long)(armTicksToNs(armGetSystemTick() - t0) / 1000000));
    return d;
}

void o2n_dlc_start(const char *game_dir)
{
    char dir[O2N_PATH_MAX];
    snprintf(dir, sizeof(dir), "%s/%s", game_dir, O2N_DLC_DIR);
    DIR *dd = opendir(dir);
    if (!dd) {
        O2N_INFO("dlc: no %s folder in the game's folder; aoc:u and fsp-srv 202 go to the system",
                 O2N_DLC_DIR);
        return;
    }
    /* The DLC folders' IDs and names as the card writes them. */
    typedef struct {
        uint64_t id;
        char name[17];
    } Found;
    Found *found = (Found *)calloc(DLC_SCAN_MAX, sizeof(Found));
    uint64_t *ids = (uint64_t *)calloc(DLC_SCAN_MAX, sizeof(uint64_t));
    uint32_t n = 0, more = 0;
    struct dirent *de;
    while (found && ids && (de = readdir(dd)) != NULL) {
        uint64_t id;
        if (!o2n_dlc_parse_name(de->d_name, &id)) {
            continue;
        }
        if (n < DLC_SCAN_MAX) {
            found[n].id = id;
            memcpy(found[n].name, de->d_name, 16);
            ids[n++] = id;
        } else {
            more++;
        }
    }
    closedir(dd);
    if (!found || !ids) {
        O2N_ERR("dlc: out of memory; none served");
        free(found);
        free(ids);
        return;
    }
    if (more) {
        O2N_ERR("dlc: %u more DLC folders past the first %u are not looked at", more, DLC_SCAN_MAX);
    }
    /* By ascending ID: the card lists a folder in no set order, and which
       base is served first and which DLC the cap leaves out must not
       depend on it. Each DLC then joins the set at its end, so its image
       number is its slot + 1. */
    o2n_dlc_sort(ids, n);
    FsFileSystem *sd = fsdevGetDeviceFileSystem("sdmc");
    if (n && (!sd || sd->s.object_id == 0)) {
        O2N_ERR("dlc: the SD card's session is not a domain to open DLC files on; none served");
        n = 0;
    }
    /* The graphics start's blocks, before the DLC's tables split the free
       space. */
    if (n && !o2n_gfx_keep_heap()) {
        O2N_ERR("memory: the runtime heap cannot keep the GPU driver's memory and the "
                "framebuffers now; the graphics start takes them later");
    }
    uint32_t full = 0;
    for (uint32_t i = 0; i < n; i++) {
        unsigned long lid = (unsigned long)ids[i];
        const char *name = NULL;
        for (uint32_t j = 0; j < n && !name; j++) {
            name = found[j].id == ids[i] ? found[j].name : NULL;
        }
        O2nDlcVerdict v = o2n_dlc_check(&g_dlc_set, ids[i]);
        char sub[O2N_PATH_MAX + 32];
        struct stat st;
        snprintf(sub, sizeof(sub), "%s/%s", dir, name);
        if (v == O2N_DLC_INDEX_ZERO) {
            O2N_ERR("dlc %016lx: index 0 (DLC indices start at 1); not served", lid);
        } else if (v == O2N_DLC_OTHER_BASE) {
            O2N_ERR("dlc %016lx: base %016lx, not the base %016lx of the DLC served first; not "
                    "served",
                    lid, (unsigned long)o2n_dlc_base(ids[i]), (unsigned long)g_dlc_set.base);
        } else if (v == O2N_DLC_SAME_INDEX) {
            O2N_ERR("dlc %016lx: served already from another folder; not served again", lid);
        } else if (v == O2N_DLC_FULL) {
            full++;
        } else if (stat(sub, &st) != 0 || !S_ISDIR(st.st_mode)) {
            O2N_ERR("dlc %016lx: not a folder; not served", lid);
        } else {
            Dlc *d = dlc_build(sd, sub, ids[i], g_dlc_set.count + 1);
            if (d && o2n_dlc_add(&g_dlc_set, ids[i], &d->storage)) {
                o2n_romfs_io_add(&d->serve);
            } else {
                dlc_free(d);
            }
        }
    }
    free(found);
    free(ids);
    if (full) {
        O2N_ERR("dlc: %u more DLC not served: at most %u are", full, O2N_DLC_MAX);
    }
    if (!g_dlc_set.count) {
        O2N_INFO("dlc: none served; aoc:u and fsp-srv 202 go to the system");
        return;
    }
    /* The indices, as many as keep the line within one log line. */
    char list[128];
    size_t used = 0;
    list[0] = 0;
    for (uint32_t i = 0; i < g_dlc_set.count; i++) {
        if (used + 12 >= sizeof(list)) {
            snprintf(list + used, sizeof(list) - used, ", ...");
            break;
        }
        used += (size_t)snprintf(list + used, sizeof(list) - used, "%s%u", i ? ", " : "",
                                 o2n_dlc_index(g_dlc_set.items[i].id));
    }
    o2n_ipc_set_dlc(&g_dlc_set);
    O2N_INFO("dlc: %u served, base %016lx, indices %s; aoc:u and fsp-srv 202 answered for them",
             g_dlc_set.count, (unsigned long)g_dlc_set.base, list);
    char heap[192];
    o2n_heap_text(heap, sizeof(heap), false);
    O2N_INFO("memory: runtime heap after the DLC%s: %s",
             o2n_gfx_heap_kept() ? " (the graphics start's blocks kept)" : "", heap);
}

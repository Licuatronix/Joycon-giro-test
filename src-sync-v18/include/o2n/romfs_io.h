#pragma once

/*
 * Serving RomFS images (o2n/romfs.h) to the game: the game's own (image 0,
 * fsp-srv command 200) and, with DLC, one per DLC (fsp-srv 202, o2n/dlc.h).
 *
 * romfs_boot.c (launcher thread, before game entry): walks the dump's romfs
 * folder, builds the image, opens up to O2N_ROMFS_OPEN_AT_BOOT files on the
 * runtime's own fsp-srv session (it stays open after the runtime's sm
 * session closes), checks one read against stdio, then registers the image
 * with ipc.c for fsp-srv command 200. The console refuses open files past
 * about 500 (FS 2-5024), so the files past that budget are opened when
 * first read: at most O2N_ROMFS_LAZY_OPEN of them at once, the least
 * recently read one closed for another. Every file of a DLC's image is
 * opened that way, from the same O2N_ROMFS_LAZY_OPEN slots, so the base
 * game's budget stays as it is.
 *
 * romfs_io.c (game threads, GAME_THREAD_OBJS): a Read of the game's IStorage
 * copies metadata and padding from memory and reads file data with raw
 * IFile::Read requests on those file objects, straight into the game's
 * buffer; a file opened when first read is opened and closed with raw
 * IFileSystem::OpenFile and domain Close requests. No libnx or libc call is
 * made there.
 */

#include <stdbool.h>
#include <stdint.h>

#include "o2n/romfs.h"

struct O2nRomfsLazy;

typedef struct O2nRomfsHandle {
    uint32_t session; /* the fsp-srv session the file object lives on */
    uint32_t object;  /* its domain object ID, 0 if the session is not a domain */
    /* A file stored in parts (o2n/romfs.h): nparts file objects in parts and
       their sizes; session and object are then part 0's. 0 for one file. */
    uint32_t nparts;
    const struct O2nRomfsHandle *parts;
    const uint64_t *part_sizes;
    /* Where the file's data starts in the file (or the run of parts): a
       packed RomFS (o2n/romfs.h) keeps every file in its data parts. */
    uint64_t base;
    /* A file (or part) opened when first read: its state, and session and
       object are not used. NULL: opened at boot. */
    struct O2nRomfsLazy *lazy;
} O2nRomfsHandle;

/* Files open from boot, and files opened when first read open at once. */
#define O2N_ROMFS_OPEN_AT_BOOT 256u
#define O2N_ROMFS_LAZY_OPEN 128u

/* A file opened when first read: whether it is one (the base game's
   per-entry table marks its entries), then its file object (0 while
   closed), the reads using that object now, whether it was read since the
   sweep for a file to close last passed it, and where it lies on the card,
   relative to its image's root: name (part < 0), the part `part` of the
   file name stored in parts (name.o2n-parts/part), or a packed RomFS's data
   part `part` (name NULL). */
typedef struct O2nRomfsLazy {
    uint32_t object;
    uint32_t refs;
    uint8_t lazy;
    uint8_t used;
    int16_t part;
    const char *name;
} O2nRomfsLazy;

/* What the game read of one file (romfs_io.c counts, any thread reads). */
typedef struct {
    uint64_t reads, bytes;
    uint32_t seen; /* its first read was logged */
} O2nRomfsFileStat;

/* One image as the game reads it: the base game's (image 0, o2n_romfs_io_base)
   or a DLC's (image 1 + its slot, made by romfs_boot.c). Its read function
   is o2n_romfs_io_read with the image as context. */
#define O2N_ROMFS_IMAGES 33u /* the base game's and O2N_DLC_MAX DLC */
typedef struct O2nRomfsServe {
    const O2nRomfsImage *img;
    const O2nRomfsHandle *handles; /* by entry (O2nRomfsEntry) */
    const char *const *names;      /* by entry: path relative to the romfs folder, or NULL */
    O2nRomfsFileStat *stats;       /* by entry, or NULL: reads counted per image only */
    /* The SD card's IFileSystem (domain object fs_object on session) and
       the card path its files opened when first read lie under. */
    uint32_t fs_session, fs_object;
    const char *root;
    uint32_t image;
    uint64_t id;           /* a DLC's title ID; 0 for the base game */
    uint64_t reads, bytes; /* reads served from it (any thread) */
} O2nRomfsServe;

/* romfs_io.c. The base game's image: names and stats are indexed like
   handles (by O2nRomfsEntry): each file's path relative to the romfs
   folder, and its counters. */
O2nRomfsServe *o2n_romfs_io_base(void);
void o2n_romfs_io_set(const O2nRomfsImage *img, const O2nRomfsHandle *handles,
                      const char *const *names, O2nRomfsFileStat *stats);
/* Lists image s (1 <= s->image < O2N_ROMFS_IMAGES, filled in) for the
   recent-read log and the read report. Launcher thread, before game
   entry; s stays. */
void o2n_romfs_io_add(O2nRomfsServe *s);
/* Closes the files of image s that are open since their first read (their
   next read opens them again), and frees their slots. */
void o2n_romfs_io_drop(const O2nRomfsServe *s);
/* Ranges of files served from an overlay pack's file object instead
   (o2n/romfs.h): ov[n] sorted by entry, then offset, kept by the caller.
   Launcher thread, before game entry. */
void o2n_romfs_io_set_overlay(const O2nRovl *ov, uint32_t n, const O2nRomfsHandle *pack);
/* The base game's files opened when first read: lazy[e] for every entry
   (NULL: none; the files of a failed start are closed); the SD card's
   IFileSystem, domain object fs_object on session; root, the card path of
   the romfs folder, which the names of the lazy records are relative to.
   Launcher thread, before game entry. */
void o2n_romfs_io_set_lazy(O2nRomfsLazy *lazy, uint32_t session, uint32_t fs_object,
                           const char *root);
/* Closes the base game's file entry's object if it is one opened when first
   read (its next read opens it again). */
void o2n_romfs_io_lazy_close(uint32_t entry);
/* Files opened at their first read so far, and closed (for others, or by
   o2n_romfs_io_lazy_close). Any thread. */
void o2n_romfs_io_lazy_counts(uint32_t *opens, uint32_t *closes);
/* size bytes of file entry's own data at off into addr (no overlay): of the
   base game's image, or of image s. */
uint32_t o2n_romfs_io_read_file(uint32_t entry, uint64_t off, uint64_t addr, uint64_t size);
uint32_t o2n_romfs_io_read_entry(const O2nRomfsServe *s, uint32_t entry, uint64_t off,
                                 uint64_t addr, uint64_t size);
/* One IFile::Read of size bytes at off into addr. *got is the byte count. */
uint32_t o2n_romfs_file_read(const O2nRomfsHandle *h, uint64_t off, uint64_t addr, uint64_t size,
                             uint64_t *got);
/* The O2nIpcRomStorage read: [off, off + size) of image ctx (an
   O2nRomfsServe) into addr. */
uint32_t o2n_romfs_io_read(void *ctx, uint64_t off, uint64_t addr, uint64_t size);
/* Reads served so far and their bytes (successful reads only, every image).
   Any thread. */
void o2n_romfs_io_stats(uint64_t *reads, uint64_t *bytes);
/* Files of the base game's image the game has read from so far, of how
   many. Any thread. */
void o2n_romfs_io_files(uint32_t *read, uint32_t *total);
/* Ticks spent in o2n_romfs_io_read so far (successful reads). */
uint64_t o2n_romfs_io_ticks(void);
/* The longest read since the last call, in ticks; resets it. */
uint64_t o2n_romfs_io_take_max(void);
/* Logs each file of the base game read so far with its reads and bytes,
   and each DLC image's reads. Any thread. */
void o2n_romfs_io_report(void);
/* The last O2N_ROMFS_RECENT reads are kept (destination, image offset,
   size). Logs, newest first, at most max of those whose destination range
   overlaps [lo, hi), then the newest `latest` reads of any destination, each
   with its file and file offset (and its image when it is a DLC's). Any
   thread. */
#define O2N_ROMFS_RECENT 16384u
void o2n_romfs_io_log_recent(uint64_t lo, uint64_t hi, uint32_t max, uint32_t latest);

/* romfs_boot.c. dir is the dump's romfs folder ("sdmc:/..."), or empty.
   hide: nhide paths relative to it (files or directories) left out of the
   image, each logged (game.ini romfs_hide). Returns whether the RomFS is
   served; logs why not. */
bool o2n_romfs_start(const char *dir, const char *const *hide, uint32_t nhide);
/* After o2n_romfs_start: serves the overlay pack at path (o2n/romfs.h) if
   it is there; each range is checked against the file's size and original
   bytes and left out with a log line when they differ. */
void o2n_romfs_overlay_start(const char *path);
/* RomFS mods over an o2n-image (romfs_boot.c): mods_dir is
   "sdmc:/.../games/<game>/mods"; each <mod>/romfs/<path> in it replaces or
   adds that RomFS path (alphabetical mod order, last wins; a mod folder
   starting with '.' is disabled). Call after o2n_romfs_overlay_start.
   Any failure leaves the original image served, with a log line. */
void o2n_romfs_mods_folders_start(const char *mods_dir);
/* romfs_io.c: the SD session/root mod files are opened lazily from, and a
   read of one mod file (its lazy record) at off into addr. */
void o2n_romfs_mods_set_lazy(uint32_t session, uint32_t fs_object, const char *root);
uint32_t o2n_romfs_mods_read(O2nRomfsLazy *z, uint64_t off, uint64_t addr, uint64_t size);
/* The files of dir/mods/<packs[i]>.pack in place of the image's (o2n/romfs.h
   O2N_MODF_MAGIC), after the overlay and before the game starts. */
void o2n_romfs_mods_start(const char *dir, const char *const *packs, uint32_t npacks);
/* After those: serves the DLC in game_dir's dlc folder (o2n/dlc.h), each
   as an image of its own whose files are opened when first read, and
   hands the set to ipc.c (o2n_ipc_set_dlc). Logs each DLC served or
   refused, and why. */
void o2n_dlc_start(const char *game_dir);

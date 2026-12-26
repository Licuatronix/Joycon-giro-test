/* The game's resource size table (System/Resource/ResourceSizeTable.*.rsizetable.zs,
   decompressed: "RESTBL") and the small pieces the RomFS mods layer needs to
   keep it true when a mod file is bigger than the file it replaces.

   The game reserves memory for a resource from this table, keyed by the
   file's RomFS path without a trailing ".zs" (or, for a file inside a .pack,
   by its path inside the pack): by name for the few name entries, else by
   the path's CRC-32. A mod file that unpacks bigger than its entry makes the
   game reserve too little and the load fails or overruns, however freely the
   RomFS layer itself serves the bigger bytes. Mods that work on the real
   console ship their own grown table ("RSTB configured"); mods that do not
   are the ones that silently do nothing. So the mods layer grows the entries
   itself: an existing entry grows by however much the file grew past the
   image's file (keeping the game's margin, as the randomizer and the romfs
   prep tool do), and a file with no entry gets one. Entries never shrink.

   Pure byte work, no allocation and no platform calls: the caller owns the
   buffers. src/runtime/romfs_boot.c does the reading, the zstd work and the
   logging; tests/test_rstb_mods.py drives this file on the host. */
#ifndef O2N_RSTB_H
#define O2N_RSTB_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* CRC-32 (zlib's), the table's key for paths without a name entry. */
uint32_t o2n_rstb_crc32(const char *s);

/* The unpacked size a zstd frame header declares, from its first bytes
   (18 always enough). False when the bytes are not a zstd frame or the frame
   declares no content size (then only decompressing tells). Skippable frames
   are not walked: the game's .zs files are single frames. */
bool o2n_rstb_zstd_content_size(const uint8_t *head, size_t len, uint64_t *size);

/* One file whose entry may need to grow. key is the table key (path without
   ".zs"); new_size its unpacked size; orig_size the unpacked size of the
   file it replaces in the image (or inside the original pack), when known.
   is_new: the file is not in the image (or not in the original pack), so a
   CRC entry already present cannot be assumed to be its own. */
typedef struct {
    const char *key;
    uint64_t new_size;
    uint64_t orig_size;
    bool orig_known;
    bool is_new;
} O2nRstbGrow;

typedef struct {
    uint32_t grown;     /* existing entries raised */
    uint32_t added;     /* entries the table did not have, now added */
    uint32_t unchanged; /* already big enough */
    uint32_t skipped;   /* no usable size, or a name too long for the table */
} O2nRstbStats;

/* Called for each entry raised or added (added: it was not in the table). */
typedef void (*O2nRstbLog)(void *ctx, const char *key, uint32_t was, uint32_t now, bool added);

/* Grows table (a decompressed RESTBL of len bytes) for grows[0..n), writing
   the result to out (cap bytes; len + 24*n + 16 always enough) and its length to
   *out_len. The result keeps the table's shape: CRC entries sorted by CRC
   (the game binary-searches them), then the name entries as they were.
   Returns false, writing nothing the caller may use, when table is not a
   well-formed RESTBL or out is too small. When nothing needs to grow the
   result is the table itself, byte for byte. */
bool o2n_rstb_grow(const uint8_t *table, size_t len, const O2nRstbGrow *grows, size_t n,
                   uint8_t *out, size_t cap, size_t *out_len, O2nRstbStats *stats,
                   O2nRstbLog log, void *log_ctx);

/* Wraps data in a zstd frame of raw (stored) blocks with a content size and
   no checksum: a valid .zs any zstd decoder reads, made without a
   compressor. The patched table is served this way (about its decompressed
   size; it lives in RAM and is read once at boot). Returns the frame length,
   or 0 when cap is too small (len + len/65535*3 + 32 always enough). */
size_t o2n_rstb_zstd_store(const uint8_t *data, size_t len, uint8_t *out, size_t cap);

/* One named file of a SARC archive (.pack): its name and size, pointing into
   the archive bytes. */
typedef struct {
    const char *name;
    uint32_t size;
} O2nSarcEntry;

/* Lists a SARC archive's named files into entries[0..cap). Returns their
   count, or -1 when the archive is malformed or holds more than cap named
   files. Names point into data and are NUL-terminated there. */
int o2n_sarc_list(const uint8_t *data, size_t len, O2nSarcEntry *entries, size_t cap);

#endif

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
   itself: an existing entry grows to a fair reservation (below), and a
   file with no entry gets one. Entries never shrink, and repeated grows
   for one key keep the maximum, never compounding.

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

/* True when name[0..len) is the table's own file name: the prefix
   "ResourceSizeTable" and the exact suffix ".rsizetable.zs" (14 bytes;
   checking 13 was the v1.5 bug that never found the table). name is a
   basename, not a path, and need not be NUL-terminated. */
bool o2n_rstb_is_table_name(const char *name, size_t len);

/* The table key for a RomFS-relative path: rel with trailing ".zs" and
   ".mc" suffixes stripped repeatedly, in any order ("Model/X.bfres.mc.zs"
   -> "Model/X.bfres"). Written to out, always NUL-terminated when cap > 0
   and truncated to fit when it must be. */
void o2n_rstb_key(const char *rel, char *out, size_t cap);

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

/* Called for each entry raised or added, was -> now for a file of
   file_size unpacked bytes (0 when merging a mod's own table: no file is
   known; added: it was not in the base table; a duplicate raising a
   pending addition logs again). */
typedef void (*O2nRstbLog)(void *ctx, const char *key, uint32_t was, uint32_t now,
                           uint64_t file_size, bool added);

/* Grows table (a decompressed RESTBL of len bytes) for grows[0..n), writing
   the result to out (cap bytes; len + 24*n + 16 always enough) and its length to
   *out_len. The result keeps the table's shape: CRC entries sorted by CRC
   (the game binary-searches them), then the name entries as they were.
   Returns false, writing nothing the caller may use, when table is not a
   well-formed RESTBL or out is too small. When nothing needs to grow the
   result is the table itself, byte for byte.

   The size a grown entry gets (v1.7, fair/author style): the unpacked
   size plus a small capped margin by type -- .bntx and .pack get +280
   bytes, as a mod author's own table sets them (that table loads); a
   .bfres gets the vanilla margin (old - orig) kept absolute, never
   scaled with the file, capped at 0x40000 and at least 280; anything
   else the same capped at 0x4000. A new entry or an unknown original
   has no vanilla margin to keep: +280 for .bntx/.pack, +0x4000 for the
   rest. Scaling the margin (v1.6: old * new / orig, new + new/4) over-
   reserved megabytes on textures grown many times over and starved the
   resource pool. A file that did not grow past its original, or already
   fits its entry with no original known, leaves the entry at old; no
   entry ever shrinks. Repeated grows for one key keep the maximum
   candidate, computed from the table's original entry so duplicates
   never compound; log fires on every raise and every addition,
   including a duplicate that raises a pending addition. */
bool o2n_rstb_grow(const uint8_t *table, size_t len, const O2nRstbGrow *grows, size_t n,
                   uint8_t *out, size_t cap, size_t *out_len, O2nRstbStats *stats,
                   O2nRstbLog log, void *log_ctx);

/* Merges two decompressed RESTBLs taking the maximum per entry: every CRC
   and name entry of other raises base's entry when bigger, entries base
   lacks are added, nothing ever lowers, and CRC entries stay sorted. This
   is how a mod's own shipped table ("RSTB configured") is honoured without
   letting it shrink the game's entries. Duplicate entries inside one table
   collapse to their maximum. out must not overlap base or other; cap of
   0x16 + (base_crc + other_crc)*8 +
   (base_names + other_names)*(max(base_name_field, other_name_field) + 4)
   always enough (base_len + other_len when the name fields match, as the
   game's and a mod's do). Stats count other's entries: grown (raised
   base's), added (base lacked it), unchanged (base already at least as
   big). Log fires per raise/addition; for a CRC entry the key is the
   synthetic "crc:%08x" (no path is known), for a name entry the name. */
bool o2n_rstb_merge_max(const uint8_t *base, size_t base_len, const uint8_t *other,
                        size_t other_len, uint8_t *out, size_t cap, size_t *out_len,
                        O2nRstbStats *stats, O2nRstbLog log, void *log_ctx);

/* Wraps data in a zstd frame of raw (stored) blocks with a content size and
   no checksum: a valid .zs any zstd decoder reads, made without a
   compressor. The patched table is served this way (about its decompressed
   size; it lives in RAM and is read once at boot). Returns the frame length,
   or 0 when cap is too small (len + len/65535*3 + 32 always enough). */
size_t o2n_rstb_zstd_store(const uint8_t *data, size_t len, uint8_t *out, size_t cap);

/* One named file of a SARC archive (.pack): its name, size and bytes, all
   pointing into the archive. */
typedef struct {
    const char *name;
    uint32_t size;
    const uint8_t *data;
} O2nSarcEntry;

/* Lists a SARC archive's named files into entries[0..cap). Returns their
   count, or -1 when the archive is malformed or holds more than cap named
   files. Names point into data and are NUL-terminated there. */
int o2n_sarc_list(const uint8_t *data, size_t len, O2nSarcEntry *entries, size_t cap);

#endif

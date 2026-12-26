/* See o2n/rstb.h. The table layout, from the game's own file (version 1,
   name field 160, some 220k CRC entries and a handful of names on 1.1.1) and
   the tools that already rewrite it (tools/romfs-prep's rstb step lowers the
   same entries for the texture/model diet):
     "RESTBL", u32 version, u32 name field size, u32 CRC count, u32 name
     count, then CRC entries {u32 crc, u32 size} sorted by CRC, then name
     entries {char name[name field size], u32 size}. All little-endian. */

#include "o2n/rstb.h"

#include <string.h>

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

uint32_t o2n_rstb_crc32(const char *s)
{
    uint32_t crc = 0xFFFFFFFFu;
    for (const uint8_t *p = (const uint8_t *)s; *p; p++) {
        crc ^= *p;
        for (int k = 0; k < 8; k++) {
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)-(int32_t)(crc & 1));
        }
    }
    return crc ^ 0xFFFFFFFFu;
}

bool o2n_rstb_zstd_content_size(const uint8_t *head, size_t len, uint64_t *size)
{
    if (len < 6 || rd32(head) != 0xFD2FB528u) {
        return false;
    }
    uint8_t desc = head[4];
    unsigned fcs_flag = desc >> 6;
    bool single_segment = (desc >> 5) & 1;
    unsigned dict_flag = desc & 3;
    size_t at = 5;
    if (!single_segment) {
        at += 1; /* window descriptor */
    }
    at += dict_flag == 1 ? 1 : dict_flag == 2 ? 2 : dict_flag == 3 ? 4 : 0;
    unsigned fcs_len = fcs_flag == 0 ? (single_segment ? 1 : 0)
                       : fcs_flag == 1 ? 2
                       : fcs_flag == 2 ? 4
                                       : 8;
    if (!fcs_len || at + fcs_len > len) {
        return false;
    }
    uint64_t v = 0;
    for (unsigned i = 0; i < fcs_len; i++) {
        v |= (uint64_t)head[at + i] << (8 * i);
    }
    if (fcs_len == 2) {
        v += 256;
    }
    *size = v;
    return true;
}

#define RSTB_HEADER 0x16u

/* The entry size a grown file needs: the old entry plus however much the
   file grew past the original (the game's margin stays), and never less
   than the file itself. A new file has no margin to keep: its size plus a
   small one (the prep tool finds up to 0x4000 of margin on textures; models
   carry more, but a new model file is normally a copy whose entry the mod's
   own table already holds). */
static uint32_t want_size(const O2nRstbGrow *g, uint32_t old, bool have_old)
{
    uint64_t want;
    if (have_old && g->orig_known && g->new_size > g->orig_size) {
        want = (uint64_t)old + (g->new_size - g->orig_size);
    } else if (have_old) {
        want = old;
    } else {
        want = g->new_size + 0x4000;
    }
    if (want < g->new_size) {
        want = g->new_size;
    }
    return want > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)want;
}

bool o2n_rstb_grow(const uint8_t *table, size_t len, const O2nRstbGrow *grows, size_t n,
                   uint8_t *out, size_t cap, size_t *out_len, O2nRstbStats *stats,
                   O2nRstbLog log, void *log_ctx)
{
    O2nRstbStats st = {0, 0, 0, 0};
    if (len < RSTB_HEADER || memcmp(table, "RESTBL", 6) != 0) {
        return false;
    }
    uint32_t name_size = rd32(table + 10);
    uint32_t ncrc = rd32(table + 14);
    uint32_t nname = rd32(table + 18);
    uint64_t crc_bytes = (uint64_t)ncrc * 8;
    uint64_t name_bytes = (uint64_t)nname * ((uint64_t)name_size + 4);
    if (RSTB_HEADER + crc_bytes + name_bytes > len || name_size > 0x1000) {
        return false;
    }
    const uint8_t *crc_tab = table + RSTB_HEADER;
    size_t table_len = RSTB_HEADER + (size_t)crc_bytes + (size_t)name_bytes;
    if (cap < table_len) {
        return false;
    }
    /* The name entries go out as they are, raised in place where a grow names
       one; the CRC section is merged below. Work on the output copy. */
    memcpy(out, table, table_len);
    uint8_t *out_names = out + RSTB_HEADER + crc_bytes;

    /* Each grow binary-searches the table; additions (files with no entry)
       are collected in scratch past the table and merged in sorted. */
    typedef struct {
        uint32_t crc;
        uint32_t size;
        const char *key;
    } Add;
    /* Additions are written straight into the output past the name section
       as scratch, then merged; cap >= len + 8*n is the caller's promise,
       checked here against what is actually needed. */
    size_t scratch_at = (table_len + 7) & ~(size_t)7;
    if (cap < scratch_at + sizeof(Add) * n) {
        return false;
    }
    Add *adds = (Add *)(void *)(out + scratch_at);
    size_t nadds = 0;

    for (size_t i = 0; i < n; i++) {
        const O2nRstbGrow *g = &grows[i];
        if (!g->key || !g->key[0] || g->new_size == 0) {
            st.skipped++;
            continue;
        }
        /* A name entry first, as the game looks it up. */
        bool named = false;
        for (uint32_t k = 0; k < nname; k++) {
            uint8_t *e = out_names + (size_t)k * (name_size + 4);
            size_t kl = strlen(g->key);
            if (kl <= name_size && memcmp(e, g->key, kl) == 0 && e[kl] == 0) {
                uint32_t old = rd32(e + name_size);
                uint32_t want = want_size(g, old, true);
                if (want > old) {
                    wr32(e + name_size, want);
                    st.grown++;
                    if (log) {
                        log(log_ctx, g->key, old, want, false);
                    }
                } else {
                    st.unchanged++;
                }
                named = true;
                break;
            }
        }
        if (named) {
            continue;
        }
        uint32_t crc = o2n_rstb_crc32(g->key);
        /* Binary search the sorted CRC section of the input table. */
        uint32_t lo = 0, hi = ncrc;
        while (lo < hi) {
            uint32_t mid = lo + (hi - lo) / 2;
            if (rd32(crc_tab + (size_t)mid * 8) < crc) {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }
        if (lo < ncrc && rd32(crc_tab + (size_t)lo * 8) == crc) {
            uint32_t old = rd32(crc_tab + (size_t)lo * 8 + 4);
            /* A new file whose CRC is taken: the entry may be another
               file's (a collision) or one the mod's own table already made
               for it. Either way it must not shrink, and raising it to at
               least this file's size can only over-reserve for the other
               file; growing it by a delta against an original it may not
               belong to would compound on every boot's table. */
            uint32_t want = want_size(g, old, true);
            if (g->is_new && want > old && (uint64_t)want > g->new_size + 0x4000) {
                want = (uint32_t)(g->new_size + 0x4000 > 0xFFFFFFFFull
                                       ? 0xFFFFFFFFull
                                       : g->new_size + 0x4000);
                if (want < old) {
                    want = old;
                }
            }
            if (want > old) {
                wr32(out + RSTB_HEADER + (size_t)lo * 8 + 4, want);
                st.grown++;
                if (log) {
                    log(log_ctx, g->key, old, want, false);
                }
            } else {
                st.unchanged++;
            }
            continue;
        }
        /* No entry: add one, unless another grow already added this CRC
           (the same inner path in two packs, say): keep the larger. */
        uint32_t want = want_size(g, 0, false);
        size_t k;
        for (k = 0; k < nadds; k++) {
            if (adds[k].crc == crc) {
                break;
            }
        }
        if (k < nadds) {
            if (want > adds[k].size) {
                adds[k].size = want;
                adds[k].key = g->key;
            }
            st.unchanged++;
        } else {
            adds[nadds++] = (Add){crc, want, g->key};
        }
    }

    if (nadds) {
        /* Insertion-sort the additions by CRC, then merge them into the CRC
           section, shifting the name section up. The additions scratch sits
           past the name section; copy it aside first (it is at most the
           caller's n, and the merge writes over where it was). */
        for (size_t i = 1; i < nadds; i++) {
            Add a = adds[i];
            size_t j = i;
            while (j && adds[j - 1].crc > a.crc) {
                adds[j] = adds[j - 1];
                j--;
            }
            adds[j] = a;
        }
        /* Move the name section to its new home, then merge CRC entries
           from the back so nothing is overwritten before it is read. The
           additions scratch is past the old name section, which the move
           may cover: it was sorted in place there, so read it into the
           merge from a second scratch past the new end first. */
        size_t new_len = table_len + nadds * 8;
        size_t sorted_at = (new_len + 7) & ~(size_t)7;
        if (cap < sorted_at + nadds * sizeof(Add)) {
            return false;
        }
        Add *sorted = (Add *)(void *)(out + sorted_at);
        memmove(sorted, adds, nadds * sizeof(Add));
        memmove(out + RSTB_HEADER + crc_bytes + nadds * 8, out_names, (size_t)name_bytes);
        size_t src = ncrc, add = nadds, dst = ncrc + nadds;
        while (add) {
            uint32_t add_crc = sorted[add - 1].crc;
            if (src && rd32(out + RSTB_HEADER + (src - 1) * 8) > add_crc) {
                memmove(out + RSTB_HEADER + (dst - 1) * 8,
                        out + RSTB_HEADER + (src - 1) * 8, 8);
                src--;
            } else {
                wr32(out + RSTB_HEADER + (dst - 1) * 8, add_crc);
                wr32(out + RSTB_HEADER + (dst - 1) * 8 + 4, sorted[add - 1].size);
                if (log) {
                    log(log_ctx, sorted[add - 1].key, 0, sorted[add - 1].size, true);
                }
                add--;
            }
            dst--;
        }
        wr32(out + 14, ncrc + (uint32_t)nadds);
        st.added = (uint32_t)nadds;
        *out_len = new_len;
    } else {
        *out_len = table_len;
    }
    if (stats) {
        *stats = st;
    }
    return true;
}

size_t o2n_rstb_zstd_store(const uint8_t *data, size_t len, uint8_t *out, size_t cap)
{
    /* Frame header: magic, descriptor (8-byte content size, single segment,
       no dictionary, no checksum), the size. Then raw blocks of at most
       128 KiB (the zstd block maximum is the smaller of the window and
       128 KiB; single segment makes the window the content, so a frame
       under 128 KiB is one block and bigger frames use 128 KiB blocks),
       each: u24 little-endian (last | type raw << 1 | size << 3). */
    size_t blocks = len ? (len + 0x1FFFF) / 0x20000 : 1;
    size_t need = 4 + 1 + 8 + blocks * 3 + len;
    if (cap < need) {
        return 0;
    }
    uint8_t *p = out;
    wr32(p, 0xFD2FB528u);
    p += 4;
    *p++ = (uint8_t)((3 << 6) | (1 << 5)); /* FCS field 8 bytes, single segment */
    for (int i = 0; i < 8; i++) {
        *p++ = (uint8_t)((uint64_t)len >> (8 * i));
    }
    size_t at = 0;
    for (;;) {
        size_t chunk = len - at > 0x20000 ? 0x20000 : len - at;
        bool last = at + chunk >= len;
        uint32_t head = (uint32_t)(last ? 1 : 0) | (uint32_t)chunk << 3;
        *p++ = (uint8_t)head;
        *p++ = (uint8_t)(head >> 8);
        *p++ = (uint8_t)(head >> 16);
        memcpy(p, data + at, chunk);
        p += chunk;
        at += chunk;
        if (last) {
            break;
        }
    }
    return (size_t)(p - out);
}

static uint16_t sarc_rd16(const uint8_t *p, bool be)
{
    return be ? (uint16_t)(p[0] << 8 | p[1]) : (uint16_t)(p[0] | p[1] << 8);
}

static uint32_t sarc_rd32(const uint8_t *p, bool be)
{
    return be ? (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]
              : rd32(p);
}

int o2n_sarc_list(const uint8_t *data, size_t len, O2nSarcEntry *entries, size_t cap)
{
    if (len < 0x14 || memcmp(data, "SARC", 4) != 0) {
        return -1;
    }
    bool be = !(data[6] == 0xFF && data[7] == 0xFE);
    size_t header_len = sarc_rd16(data + 4, be);
    uint32_t data_offset = sarc_rd32(data + 0xC, be);
    if (header_len < 0x14 || header_len + 0xC > len ||
        memcmp(data + header_len, "SFAT", 4) != 0) {
        return -1;
    }
    uint32_t nodes = sarc_rd16(data + header_len + 6, be);
    size_t names_at = header_len + 0xC + (size_t)nodes * 16 + 8;
    if (names_at > len || data_offset > len) {
        return -1;
    }
    size_t count = 0;
    for (uint32_t i = 0; i < nodes; i++) {
        const uint8_t *node = data + header_len + 0xC + (size_t)i * 16;
        uint32_t attr = sarc_rd32(node + 4, be);
        uint32_t start = sarc_rd32(node + 8, be);
        uint32_t end = sarc_rd32(node + 12, be);
        if (!(attr & 0x01000000u)) {
            continue; /* unnamed: nothing in the game reads one */
        }
        size_t name_at = names_at + (size_t)(attr & 0xFFFF) * 4;
        if (name_at >= len || end < start || (uint64_t)data_offset + end > len) {
            return -1;
        }
        const char *name = (const char *)data + name_at;
        size_t max = len - name_at;
        size_t nl = 0;
        while (nl < max && name[nl]) {
            nl++;
        }
        if (nl == max || nl == 0) {
            return -1;
        }
        if (count >= cap) {
            return -1;
        }
        entries[count++] = (O2nSarcEntry){name, end - start};
    }
    return (int)count;
}

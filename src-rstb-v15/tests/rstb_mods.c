/* Host test for o2n/rstb.h: a synthetic RESTBL, grown the way the mods layer
   grows the game's, then stored as a .zs and read back with the vendored
   zstd decoder (the same subset the runtime links). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "o2n/rstb.h"
#include "zstd.h"

static int fails;
#define CHECK(cond)                                                                            \
    do {                                                                                       \
        if (!(cond)) {                                                                         \
            printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #cond);                              \
            fails++;                                                                           \
        }                                                                                      \
    } while (0)

static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = v;
    p[1] = v >> 8;
    p[2] = v >> 16;
    p[3] = v >> 24;
}

static uint32_t rd32(const uint8_t *p)
{
    return p[0] | p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* Table with CRC entries for two paths and one name entry, sorted. */
static size_t make_table(uint8_t *t, const char *a, uint32_t asz, const char *b, uint32_t bsz,
                         const char *name, uint32_t nsz)
{
    memcpy(t, "RESTBL", 6);
    wr32(t + 6, 1);
    wr32(t + 10, 160);
    wr32(t + 14, 2);
    wr32(t + 18, 1);
    uint32_t ca = o2n_rstb_crc32(a), cb = o2n_rstb_crc32(b);
    uint8_t *e = t + 0x16;
    if (ca < cb) {
        wr32(e, ca);
        wr32(e + 4, asz);
        wr32(e + 8, cb);
        wr32(e + 12, bsz);
    } else {
        wr32(e, cb);
        wr32(e + 4, bsz);
        wr32(e + 8, ca);
        wr32(e + 12, asz);
    }
    uint8_t *ne = e + 16;
    memset(ne, 0, 164);
    memcpy(ne, name, strlen(name));
    wr32(ne + 160, nsz);
    return 0x16 + 16 + 164;
}

static uint32_t lookup(const uint8_t *t, const char *key)
{
    uint32_t ncrc = rd32(t + 14), nname = rd32(t + 18);
    const uint8_t *names = t + 0x16 + ncrc * 8;
    for (uint32_t i = 0; i < nname; i++) {
        if (strcmp((const char *)names + i * 164, key) == 0) {
            return rd32(names + i * 164 + 160);
        }
    }
    uint32_t crc = o2n_rstb_crc32(key);
    for (uint32_t i = 0; i < ncrc; i++) {
        if (rd32(t + 0x16 + i * 8) == crc) {
            return rd32(t + 0x16 + i * 8 + 4);
        }
    }
    return 0;
}

static int sorted(const uint8_t *t)
{
    uint32_t ncrc = rd32(t + 14);
    for (uint32_t i = 1; i < ncrc; i++) {
        if (rd32(t + 0x16 + (i - 1) * 8) >= rd32(t + 0x16 + i * 8)) {
            return 0;
        }
    }
    return 1;
}

int main(void)
{
    /* CRC-32 is zlib's. */
    CHECK(o2n_rstb_crc32("123456789") == 0xCBF43926u);

    uint8_t table[512];
    size_t len = make_table(table, "Model/Link.bfres", 1000 + 200, "Tex/Link.bntx", 5000,
                            "System/Resource/Big.pack", 777);
    uint8_t out[4096];
    size_t out_len = 0;
    O2nRstbStats st;

    /* A mod model that grew 1000 -> 3000: entry 1200 -> 3200 (margin kept).
       A texture that shrank: entry stays. The name entry grows by delta.
       A new pack file gets an entry. An inner-pack file gets one too. */
    O2nRstbGrow grows[] = {
        {"Model/Link.bfres", 3000, 1000, 1, 0},
        {"Tex/Link.bntx", 4000, 5000, 1, 0},
        {"System/Resource/Big.pack", 1000, 700, 1, 0},
        {"Pack/NewActor.pack", 20000, 0, 0, 1},
        {"Component/ModelInfo/New.bgyml", 600, 500, 1, 0},
    };
    CHECK(o2n_rstb_grow(table, len, grows, 5, out, sizeof(out), &out_len, &st, NULL, NULL));
    CHECK(st.grown == 2 && st.added == 2 && st.unchanged == 1);
    CHECK(lookup(out, "Model/Link.bfres") == 3200);
    CHECK(lookup(out, "Tex/Link.bntx") == 5000);
    CHECK(lookup(out, "System/Resource/Big.pack") == 1077);
    CHECK(lookup(out, "Pack/NewActor.pack") == 20000 + 0x4000);
    CHECK(lookup(out, "Component/ModelInfo/New.bgyml") == 600 + 0x4000);
    CHECK(sorted(out));
    CHECK(out_len == len + 16);

    /* Nothing to grow: byte-identical. */
    O2nRstbGrow none[] = {{"Model/Link.bfres", 900, 1000, 1, 0}};
    CHECK(o2n_rstb_grow(table, len, none, 1, out, sizeof(out), &out_len, &st, NULL, NULL));
    CHECK(out_len == len && memcmp(out, table, len) == 0 && st.unchanged == 1);

    /* Unknown original: entry at least the new size, never below the old. */
    O2nRstbGrow unk[] = {{"Model/Link.bfres", 5000, 0, 0, 0}};
    CHECK(o2n_rstb_grow(table, len, unk, 1, out, sizeof(out), &out_len, &st, NULL, NULL));
    CHECK(lookup(out, "Model/Link.bfres") == 5000);

    /* Malformed tables are refused. */
    uint8_t bad[512];
    memcpy(bad, table, len);
    bad[0] = 'X';
    CHECK(!o2n_rstb_grow(bad, len, grows, 5, out, sizeof(out), &out_len, &st, NULL, NULL));
    CHECK(!o2n_rstb_grow(table, 10, grows, 5, out, sizeof(out), &out_len, &st, NULL, NULL));

    /* The stored .zs frame: content size parses, zstd decompresses it back,
       across the 128 KiB block boundary too. */
    static uint8_t big[300000], frame[310000], back[300000];
    for (size_t i = 0; i < sizeof(big); i++) {
        big[i] = (uint8_t)(i * 31 + (i >> 8));
    }
    size_t flen = o2n_rstb_zstd_store(big, sizeof(big), frame, sizeof(frame));
    CHECK(flen > sizeof(big) && flen < sizeof(big) + 64);
    uint64_t csize = 0;
    CHECK(o2n_rstb_zstd_content_size(frame, 18, &csize) && csize == sizeof(big));
    size_t got = ZSTD_decompress(back, sizeof(back), frame, flen);
    CHECK(!ZSTD_isError(got) && got == sizeof(big) && memcmp(back, big, sizeof(big)) == 0);
    CHECK(ZSTD_getFrameContentSize(frame, flen) == sizeof(big));

    /* Content-size parsing of the shapes the game writes: dictionary frames
       with 2/4/8-byte sizes, and a frame without one. */
    uint8_t head[18] = {0x28, 0xB5, 0x2F, 0xFD, 0, 0};
    head[4] = (1 << 6) | 1; /* FCS 2 bytes, dict id 1 byte, window byte */
    head[7] = 0x2C;
    head[8] = 0x01; /* 0x12C + 256 = 556 */
    CHECK(o2n_rstb_zstd_content_size(head, sizeof(head), &csize) && csize == 556);
    head[4] = 0; /* no FCS, not single segment */
    CHECK(!o2n_rstb_zstd_content_size(head, sizeof(head), &csize));
    head[4] = (3 << 6) | (1 << 5);
    memset(head + 5, 0, 8);
    head[5] = 42;
    CHECK(o2n_rstb_zstd_content_size(head, sizeof(head), &csize) && csize == 42);

    /* SARC listing: two named files, one unnamed. */
    uint8_t sarc[1024];
    memset(sarc, 0, sizeof(sarc));
    memcpy(sarc, "SARC", 4);
    sarc[4] = 0x14;
    sarc[6] = 0xFF;
    sarc[7] = 0xFE;
    wr32(sarc + 8, 0);       /* file size, unused here */
    wr32(sarc + 0xC, 0x100); /* data offset */
    uint8_t *sfat = sarc + 0x14;
    memcpy(sfat, "SFAT", 4);
    sfat[4] = 0xC;
    sfat[6] = 3; /* nodes */
    wr32(sfat + 8, 0x65);
    const char *names[] = {"Model/A.bfres", "Component/B.bgyml"};
    size_t name_at = 0x14 + 0xC + 3 * 16 + 8;
    size_t noff = 0;
    for (int i = 0; i < 3; i++) {
        uint8_t *node = sfat + 0xC + i * 16;
        if (i < 2) {
            wr32(node + 4, 0x01000000u | (uint32_t)(noff / 4));
            memcpy(sarc + name_at + noff, names[i], strlen(names[i]) + 1);
            noff += (strlen(names[i]) + 4) & ~3u;
        }
        wr32(node + 8, i * 100);
        wr32(node + 12, i * 100 + 40 + i);
    }
    O2nSarcEntry entries[8];
    int count = o2n_sarc_list(sarc, sizeof(sarc), entries, 8);
    CHECK(count == 2);
    CHECK(count == 2 && strcmp(entries[0].name, "Model/A.bfres") == 0 && entries[0].size == 40);
    CHECK(count == 2 && strcmp(entries[1].name, "Component/B.bgyml") == 0 &&
          entries[1].size == 41);
    sarc[0] = 'X';
    CHECK(o2n_sarc_list(sarc, sizeof(sarc), entries, 8) == -1);

    printf(fails ? "rstb_mods FAILED (%d)\n" : "rstb_mods passed\n", fails);
    return fails != 0;
}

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

typedef struct {
    char key[24][192];
    uint32_t was[24], now[24];
    uint64_t file[24];
    int added[24];
    int count;
} LogCap;

static void cap_log(void *ctx, const char *key, uint32_t was, uint32_t now, uint64_t file_size,
                    bool added)
{
    LogCap *c = ctx;
    if (c->count < 24) {
        snprintf(c->key[c->count], sizeof(c->key[0]), "%s", key);
        c->was[c->count] = was;
        c->now[c->count] = now;
        c->file[c->count] = file_size;
        c->added[c->count] = added;
    }
    c->count++;
}

/* The v1.6 want, kept here only to measure what v1.7 saves: the vanilla
   margin scaled with the file, and a quarter over it. */
static uint64_t v16_want(uint32_t old, uint64_t orig, uint64_t new_size)
{
    uint64_t want = old;
    uint64_t delta = (uint64_t)old + (new_size - orig);
    uint64_t scaled = (old * new_size + orig - 1) / orig;
    uint64_t quarter = new_size + new_size / 4;
    if (delta > want) want = delta;
    if (scaled > want) want = scaled;
    if (quarter > want) want = quarter;
    return want;
}

typedef struct {
    const char *key;
    uint32_t size;
} Ent;

/* RESTBL with the given CRC keys (sorted here) and name entries, field 160. */
static size_t make_rstb_n(uint8_t *t, const Ent *crcs, int ncrc, const Ent *names, int nname)
{
    memcpy(t, "RESTBL", 6);
    wr32(t + 6, 1);
    wr32(t + 10, 160);
    wr32(t + 14, ncrc);
    wr32(t + 18, nname);
    Ent sorted_crcs[16];
    memcpy(sorted_crcs, crcs, ncrc * sizeof(Ent));
    for (int i = 1; i < ncrc; i++) {
        Ent e = sorted_crcs[i];
        int j = i;
        while (j && o2n_rstb_crc32(sorted_crcs[j - 1].key) > o2n_rstb_crc32(e.key)) {
            sorted_crcs[j] = sorted_crcs[j - 1];
            j--;
        }
        sorted_crcs[j] = e;
    }
    uint8_t *e = t + 0x16;
    for (int i = 0; i < ncrc; i++, e += 8) {
        wr32(e, o2n_rstb_crc32(sorted_crcs[i].key));
        wr32(e + 4, sorted_crcs[i].size);
    }
    for (int i = 0; i < nname; i++, e += 164) {
        memset(e, 0, 164);
        memcpy(e, names[i].key, strlen(names[i].key));
        wr32(e + 160, names[i].size);
    }
    return 0x16 + ncrc * 8 + nname * 164;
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

    /* v1.7 fair reservation by type. A mod model that grew 1000 -> 3000:
       vanilla margin 200 kept absolute, floored at the author's 280, so
       entry 1200 -> 3280 (v1.6 reserved 3750). A texture that shrank:
       entry stays. The name entry is a .pack: 1000 + 280. A new pack
       file gets new + 280, and an inner-pack file with no entry (other
       type, no vanilla margin known) new + 0x4000. */
    O2nRstbGrow grows[] = {
        {"Model/Link.bfres", 3000, 1000, 1, 0},
        {"Tex/Link.bntx", 4000, 5000, 1, 0},
        {"System/Resource/Big.pack", 1000, 700, 1, 0},
        {"Pack/NewActor.pack", 20000, 0, 0, 1},
        {"Component/ModelInfo/New.bgyml", 600, 500, 1, 0},
    };
    CHECK(o2n_rstb_grow(table, len, grows, 5, out, sizeof(out), &out_len, &st, NULL, NULL));
    CHECK(st.grown == 2 && st.added == 2 && st.unchanged == 1);
    CHECK(lookup(out, "Model/Link.bfres") == 3280);
    CHECK(lookup(out, "Tex/Link.bntx") == 5000);
    CHECK(lookup(out, "System/Resource/Big.pack") == 1280);
    CHECK(lookup(out, "Pack/NewActor.pack") == 20000 + 280);
    CHECK(lookup(out, "Component/ModelInfo/New.bgyml") == 600 + 0x4000);
    CHECK(sorted(out));
    CHECK(out_len == len + 16);

    /* Nothing to grow: byte-identical. */
    O2nRstbGrow none[] = {{"Model/Link.bfres", 900, 1000, 1, 0}};
    CHECK(o2n_rstb_grow(table, len, none, 1, out, sizeof(out), &out_len, &st, NULL, NULL));
    CHECK(out_len == len && memcmp(out, table, len) == 0 && st.unchanged == 1);

    /* Unknown original: no vanilla margin to keep, a model gets
       new + 0x4000. */
    O2nRstbGrow unk[] = {{"Model/Link.bfres", 5000, 0, 0, 0}};
    CHECK(o2n_rstb_grow(table, len, unk, 1, out, sizeof(out), &out_len, &st, NULL, NULL));
    CHECK(lookup(out, "Model/Link.bfres") == 5000 + 0x4000);

    /* The vanilla margin is kept absolute, never scaled: old 1500 on
       orig 1000, new 3000 -> 3000 + 500 = 3500 (v1.6: 4500 scaled). A
       big new model gets the flat bounded allowance, new + 0x4000
       (v1.6: new + new/4). Logs carry old, want and the file size. */
    uint8_t saria[512];
    size_t slen = make_table(saria, "Model/Saria.bfres", 1500, "Tex/Saria.bntx", 5000,
                             "System/Resource/Big.pack", 777);
    LogCap cap = {0};
    O2nRstbGrow scale[] = {
        {"Model/Saria.bfres", 3000, 1000, 1, 0},
        {"Model/SariaHair.bfres", 200000, 0, 0, 1},
    };
    CHECK(o2n_rstb_grow(saria, slen, scale, 2, out, sizeof(out), &out_len, &st, cap_log, &cap));
    CHECK(lookup(out, "Model/Saria.bfres") == 3500);
    CHECK(lookup(out, "Model/SariaHair.bfres") == 200000 + 0x4000);
    CHECK(st.grown == 1 && st.added == 1 && cap.count == 2);
    CHECK(cap.was[0] == 1500 && cap.now[0] == 3500 && cap.file[0] == 3000 && !cap.added[0]);
    CHECK(cap.was[1] == 0 && cap.now[1] == 200000 + 0x4000 && cap.file[1] == 200000 &&
          cap.added[1]);

    /* Duplicates keep the maximum, grande -> chico: the chico candidate
       (2500) neither lowers the 3500 nor logs, and does not compound off
       the grown entry. Chico -> grande raises and logs the second time.
       Same for the name entry and for pending additions. */
    O2nRstbGrow dup[] = {
        {"Model/Saria.bfres", 3000, 1000, 1, 0},
        {"Model/Saria.bfres", 2000, 1000, 1, 0},
        {"Model/Saria.bfres", 3000, 1000, 1, 0},
    };
    cap = (LogCap){0};
    CHECK(o2n_rstb_grow(saria, slen, dup, 3, out, sizeof(out), &out_len, &st, cap_log, &cap));
    CHECK(lookup(out, "Model/Saria.bfres") == 3500);
    CHECK(st.grown == 1 && st.unchanged == 2 && cap.count == 1);

    O2nRstbGrow dup2[] = {
        {"Model/Saria.bfres", 2000, 1000, 1, 0},
        {"Model/Saria.bfres", 3000, 1000, 1, 0},
        {"System/Resource/Big.pack", 2000, 700, 1, 0},
        {"System/Resource/Big.pack", 1000, 700, 1, 0},
    };
    cap = (LogCap){0};
    CHECK(o2n_rstb_grow(saria, slen, dup2, 4, out, sizeof(out), &out_len, &st, cap_log, &cap));
    CHECK(lookup(out, "Model/Saria.bfres") == 3500);
    /* Name (.pack): 2000 + 280 author margin. */
    CHECK(lookup(out, "System/Resource/Big.pack") == 2280);
    CHECK(st.grown == 3 && st.unchanged == 1 && cap.count == 3);
    CHECK(cap.was[1] == 2500 && cap.now[1] == 3500 && cap.file[1] == 3000);

    O2nRstbGrow dupadd[] = {
        {"Model/New.bfres", 100000, 0, 0, 1},
        {"Model/New.bfres", 200000, 0, 0, 1},
        {"Model/New.bfres", 50000, 0, 0, 1},
    };
    cap = (LogCap){0};
    CHECK(o2n_rstb_grow(saria, slen, dupadd, 3, out, sizeof(out), &out_len, &st, cap_log, &cap));
    CHECK(lookup(out, "Model/New.bfres") == 200000 + 0x4000);
    CHECK(st.added == 1 && st.grown == 1 && st.unchanged == 1 && cap.count == 2);
    CHECK(cap.was[0] == 0 && cap.now[0] == 100000 + 0x4000 && cap.added[0]);
    CHECK(cap.was[1] == 100000 + 0x4000 && cap.now[1] == 200000 + 0x4000 && cap.added[1]);
    CHECK(sorted(out));

    /* Fair by type, caps binding: a texture gets the author's +280 even
       with a fat vanilla margin; a model's vanilla margin is capped at
       0x40000; another type's at 0x4000. None scales with the file. */
    Ent fair_crc[] = {
        {"Tex/Fat.bntx", 100000}, {"Model/Big.bfres", 2000000}, {"Component/X.bgyml", 20000}};
    uint8_t fair_t[1024];
    size_t fair_len = make_rstb_n(fair_t, fair_crc, 3, NULL, 0);
    O2nRstbGrow fair[] = {
        {"Tex/Fat.bntx", 500000, 90000, 1, 0},
        {"Model/Big.bfres", 3000000, 1000000, 1, 0},
        {"Component/X.bgyml", 50000, 1000, 1, 0},
    };
    CHECK(o2n_rstb_grow(fair_t, fair_len, fair, 3, out, sizeof(out), &out_len, &st, NULL, NULL));
    CHECK(lookup(out, "Tex/Fat.bntx") == 500000 + 280);
    CHECK(lookup(out, "Model/Big.bfres") == 3000000 + 0x40000);
    CHECK(lookup(out, "Component/X.bgyml") == 50000 + 0x4000);

    /* The three tunic variants from hardware: textures unpacking to
       4.7/8.5/7.1 MB over vanilla entries of 0.2/3.2/0.5 MB (originals
       just under their entries, synthetic). v1.6 over-reserved the pool
       by ~5.1 MB and the third variant never fit; v1.7 reserves the
       files plus the author's 280 each. Merge-maximum and the grow logs
       above are unchanged. */
    Ent var_crc[] = {
        {"Tex/VariantA.bntx", 200000}, {"Tex/VariantB.bntx", 3200000}, {"Tex/VariantC.bntx", 500000}};
    uint8_t var_t[1024];
    size_t var_len = make_rstb_n(var_t, var_crc, 3, NULL, 0);
    O2nRstbGrow var[] = {
        {"Tex/VariantA.bntx", 4700000, 190000, 1, 0},
        {"Tex/VariantB.bntx", 8500000, 3100000, 1, 0},
        {"Tex/VariantC.bntx", 7100000, 450000, 1, 0},
    };
    cap = (LogCap){0};
    CHECK(o2n_rstb_grow(var_t, var_len, var, 3, out, sizeof(out), &out_len, &st, cap_log, &cap));
    uint64_t sum17 = 0, sum16 = 0;
    for (int i = 0; i < 3; i++) {
        sum17 += lookup(out, var[i].key);
        sum16 += v16_want(var_crc[i].size, var[i].orig_size, var[i].new_size);
        CHECK(lookup(out, var[i].key) == var[i].new_size + 280);
    }
    printf("tres variantes: v1.6 reserva %llu, v1.7 reserva %llu, ahorro %llu bytes\n",
           (unsigned long long)sum16, (unsigned long long)sum17,
           (unsigned long long)(sum16 - sum17));
    CHECK(sum17 == 4700000ull + 8500000 + 7100000 + 3 * 280);
    CHECK(sum16 == 25375000ull);
    CHECK(sum16 - sum17 > 5000000ull);
    CHECK(st.grown == 3 && cap.count == 3 && cap.file[2] == 7100000);

    /* The table's own name: exact prefix and 14-byte suffix (the v1.5
       13-byte check never matched). */
    const char *real = "ResourceSizeTable.Product.100.rsizetable.zs";
    CHECK(o2n_rstb_is_table_name(real, strlen(real)));
    CHECK(o2n_rstb_is_table_name(real, strlen(real) - 1) == false);
    const char *variants[] = {
        "ResourceSizeTable.Product.100.rsizetable.z",
        "ResourceSizeTable.Product.100.rsizetable.zs.bak",
        "ResourceSizeTable.Product.100.zs",
        "ResourceSizeTable.Product.100.rsizetable.mc",
        "XResourceSizeTable.Product.100.rsizetable.zs",
        "resourcesizetable.Product.100.rsizetable.zs",
        "ResourceSizeTable.Product.100.RSIZETABLE.ZS",
        "System/Resource/ResourceSizeTable.Product.100.rsizetable.zs",
        ".rsizetable.zs",
        "",
    };
    for (size_t i = 0; i < sizeof(variants) / sizeof(variants[0]); i++) {
        CHECK(!o2n_rstb_is_table_name(variants[i], strlen(variants[i])));
    }
    CHECK(!o2n_rstb_is_table_name(NULL, 0));

    /* Keys strip .zs/.mc repeatedly, either order, nothing else. */
    char key[128];
    o2n_rstb_key("Model/Saria.bfres.mc.zs", key, sizeof(key));
    CHECK(strcmp(key, "Model/Saria.bfres") == 0);
    o2n_rstb_key("Model/Saria.bfres.zs", key, sizeof(key));
    CHECK(strcmp(key, "Model/Saria.bfres") == 0);
    o2n_rstb_key("Model/Saria.bfres.mc", key, sizeof(key));
    CHECK(strcmp(key, "Model/Saria.bfres") == 0);
    o2n_rstb_key("Tex/Saria.bntx.zs.mc.zs", key, sizeof(key));
    CHECK(strcmp(key, "Tex/Saria.bntx") == 0);
    o2n_rstb_key("Model/Saria.bfres", key, sizeof(key));
    CHECK(strcmp(key, "Model/Saria.bfres") == 0);
    o2n_rstb_key("Model/zs.mcfile", key, sizeof(key));
    CHECK(strcmp(key, "Model/zs.mcfile") == 0);
    o2n_rstb_key("Model/Saria.bfres.mc.zs", key, 6);
    CHECK(strcmp(key, "Model") == 0);

    /* Merge a mod's own table into the game's: maximum per entry, missing
       entries added (CRC and name), nothing lowered, CRCs sorted. */
    Ent base_crc[] = {{"Model/Link.bfres", 1200}, {"Tex/Link.bntx", 5000}};
    Ent base_name[] = {{"System/Resource/Big.pack", 777}};
    uint8_t base_t[1024], other_t[1024], merged[4096];
    size_t base_len = make_rstb_n(base_t, base_crc, 2, base_name, 1);
    Ent other_crc[] = {
        {"Model/Link.bfres", 9000},      /* raises */
        {"Tex/Link.bntx", 4000},         /* lower: base stands */
        {"Model/Saria.bfres", 250000},   /* added */
        {"Model/Saria.bfres", 300000},   /* duplicate: maximum wins */
    };
    Ent other_name[] = {
        {"System/Resource/Big.pack", 1000},
        {"System/Resource/Saria.pack", 999},
    };
    size_t other_len = make_rstb_n(other_t, other_crc, 4, other_name, 2);
    cap = (LogCap){0};
    CHECK(o2n_rstb_merge_max(base_t, base_len, other_t, other_len, merged, sizeof(merged),
                             &out_len, &st, cap_log, &cap));
    CHECK(lookup(merged, "Model/Link.bfres") == 9000);
    CHECK(lookup(merged, "Tex/Link.bntx") == 5000);
    CHECK(lookup(merged, "Model/Saria.bfres") == 300000);
    CHECK(lookup(merged, "System/Resource/Big.pack") == 1000);
    CHECK(lookup(merged, "System/Resource/Saria.pack") == 999);
    CHECK(sorted(merged));
    CHECK(out_len == 0x16 + 3 * 8 + 2 * 164);
    CHECK(st.grown == 2 && st.added == 2 && st.unchanged == 1 && st.skipped == 0);
    CHECK(cap.count == 4);
    /* Name logs carry the name; a CRC log the synthetic crc key. */
    int saw_name_log = 0, saw_crc_log = 0;
    for (int i = 0; i < cap.count; i++) {
        if (strcmp(cap.key[i], "System/Resource/Saria.pack") == 0 && cap.added[i] &&
            cap.was[i] == 0 && cap.now[i] == 999) {
            saw_name_log = 1;
        }
        if (strncmp(cap.key[i], "crc:", 4) == 0 && cap.added[i] && cap.now[i] == 300000) {
            saw_crc_log = 1;
        }
    }
    CHECK(saw_name_log && saw_crc_log);

    /* Merging back the other way never lowers the mod's bigger entries. */
    CHECK(o2n_rstb_merge_max(other_t, other_len, base_t, base_len, merged, sizeof(merged),
                             &out_len, &st, NULL, NULL));
    CHECK(lookup(merged, "Model/Link.bfres") == 9000);
    CHECK(lookup(merged, "Tex/Link.bntx") == 5000);
    CHECK(lookup(merged, "Model/Saria.bfres") == 300000);
    CHECK(sorted(merged));

    /* Merge refuses malformed input and a too-small output, logging
       nothing on the way. */
    uint8_t bad_other[1024];
    memcpy(bad_other, other_t, other_len);
    bad_other[0] = 'X';
    cap = (LogCap){0};
    CHECK(!o2n_rstb_merge_max(base_t, base_len, bad_other, other_len, merged, sizeof(merged),
                              &out_len, &st, cap_log, &cap));
    CHECK(!o2n_rstb_merge_max(base_t, base_len, other_t, other_len, merged, 64, &out_len, &st,
                              cap_log, &cap));
    CHECK(cap.count == 0);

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
    memcpy(sarc + 0x100, "SariaModelBytes", 15);
    memcpy(sarc + 0x100 + 100, "SariaInfoBytes", 14);
    O2nSarcEntry entries[8];
    int count = o2n_sarc_list(sarc, sizeof(sarc), entries, 8);
    CHECK(count == 2);
    CHECK(count == 2 && strcmp(entries[0].name, "Model/A.bfres") == 0 && entries[0].size == 40);
    CHECK(count == 2 && strcmp(entries[1].name, "Component/B.bgyml") == 0 &&
          entries[1].size == 41);
    /* data points at the file's bytes inside the archive. */
    CHECK(count == 2 && entries[0].data == sarc + 0x100 &&
          memcmp(entries[0].data, "SariaModelBytes", 15) == 0);
    CHECK(count == 2 && entries[1].data == sarc + 0x100 + 100 &&
          memcmp(entries[1].data, "SariaInfoBytes", 14) == 0);
    sarc[0] = 'X';
    CHECK(o2n_sarc_list(sarc, sizeof(sarc), entries, 8) == -1);

    printf(fails ? "rstb_mods FAILED (%d)\n" : "rstb_mods passed\n", fails);
    return fails != 0;
}

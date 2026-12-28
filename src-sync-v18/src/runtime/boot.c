#include "o2n/boot.h"
#include "o2n/mp.h"

#include <switch.h>

#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "o2n/arena.h"
#include "o2n/cardq.h"
#include "o2n/modeplan.h"
#include "o2n/modeprof.h"
#include "o2n/commit.h"
#include "o2n/commit_boot.h"
#include "o2n/diagfile.h"
#include "o2n/fpsblock.h"
#include "o2n/reclaim.h"
#include "o2n/zram.h"
#include "o2n/zalias_probe.h"
#include "o2n/pinfault.h"
#include "o2n/dump.h"
#include "o2n/gate.h"
#include "o2n/gamelog.h"
#include "o2n/gfx.h"
#include "o2n/hook.h"
#include "o2n/heapfree.h"
#include "o2n/zerofill.h"
#include "o2n/freedrop.h"
#include "o2n/ipc.h"
#include "o2n/layout.h"
#include "o2n/loader.h"
#include "o2n/lockspin.h"
#include "o2n/nvn_cmd.h"
#include "o2n/nvn_fmt.h"
#include "o2n/log.h"
#include "o2n/logflush.h"
#include "o2n/movie.h"
#include "o2n/vdec.h"
#include "o2n/npdm.h"
#include "o2n/nso.h"
#include "o2n/rewrite.h"
#include "o2n/pack.h"
#include "o2n/packcard.h"
#include "o2n/s2only.h"
#include "o2n/spinsleep.h"
#include "o2n/nro.h"
#include "o2n/pgate.h"
#include "o2n/upscale.h"
#include "o2n/romfs_io.h"
#include "o2n/stall.h"
#include "o2n/util.h"
#include "o2n/version.h"

/* The log names the runtime's build by its linker build ID (the module ID
   of its NSO), not by a commit: no git name in the runtime, so a commit that
   leaves its code alone leaves its bytes alone, and the desktop app asks for
   no title rebuild. app/Makefile records each build ID with its commit.
   switch.ld puts the GNU build-id note last in rodata, before the
   page-aligned __relro_start (make check-build checks this). */
extern const u8 __relro_start[] __attribute__((visibility("hidden")));

#define BUILD_ID_SHOWN 8 /* bytes of the 20 in the log */

static void own_build_id(char *hex, size_t hexsz)
{
    static const u8 head[16] = { 4, 0, 0, 0, 20, 0, 0, 0, 3, 0, 0, 0, 'G', 'N', 'U', 0 };
    static const char digits[] = "0123456789abcdef";
    // As a number: the search reads before the symbol, in the rodata.
    uintptr_t end = (uintptr_t)__relro_start;
    o2n_snprintf(hex, hexsz, "unknown");
    for (uintptr_t at = end - 36; at >= end - 0x1000 - 36; at -= 4) {
        const u8 *p = (const u8 *)at;
        size_t k = 0;
        while (k < sizeof(head) && p[k] == head[k]) {
            k++;
        }
        if (k == sizeof(head) && hexsz > 2 * BUILD_ID_SHOWN) {
            for (k = 0; k < BUILD_ID_SHOWN; k++) {
                hex[2 * k]     = digits[p[16 + k] >> 4];
                hex[2 * k + 1] = digits[p[16 + k] & 15];
            }
            hex[2 * BUILD_ID_SHOWN] = 0;
            return;
        }
    }
}

#define STACK_GUARD 0x4000
#define CODE_GUARD 0x10000
#define SUPERVISOR_PRIORITY 24
#define STATUS_EVERY_NS 5000000000ULL

/* Where the profile's patches find code: the boot modules (g_b.lay at
   g_b.dst) and the code cave. */
typedef struct {
    uint64_t cave_addr;
    uint32_t cave_bytes;
} BootText;

typedef struct {
    O2nDump dump;
    O2nNpdm npdm;
    O2nArenaLayout lay;
    O2nRewriteOptions opt;
    uint64_t src, dst;
    uint64_t stack_src, stack_dst, stack_size;
    uint64_t extra;
    uint64_t record; /* video recording buffer (O2N_VIDEO_CAPTURE_BYTES), 0 if none */
    uint64_t cave, cave_size; /* the profile's code cave (o2n/patch.h), 0 if none */
    BootText text;
    /* Profile patches of modules loaded at run time (ldr:ro applies them). */
    const O2nPatch *nro_patches;
    uint32_t nro_patch_count;
    bool heap, code_mapped, stack_mapped;
} Boot;

static Boot g_b;

/* Room for the debug cheats' mailbox (upstream tools/cheat-generators): they
   keep it in the last 0x400 bytes of the runtime's last page, and .bss ended
   0x18 bytes before that page's end. Common: the linker puts it last, past
   the page-aligned blocks that would take its place up. */
uint8_t g_cheat_room[0x100] __attribute__((common));
/* The probe veneers' entries: game.ini's probes, then its present gate at
   g_gate_slot, its scene GPU time hook at g_load_slot, its environment
   map hook at g_cube_slot and its frame steps hook at g_steps_slot
   (O2N_PROBE_SLOTS: none). */
static O2nPatch g_probes[O2N_PROBE_SLOTS];
static uint32_t g_probe_n, g_gate_slot = O2N_PROBE_SLOTS, g_load_slot = O2N_PROBE_SLOTS;
static uint32_t g_cube_slot = O2N_PROBE_SLOTS;
static uint32_t g_steps_slot = O2N_PROBE_SLOTS;
/* Runtime address of the SDK's vibration "Nx compatible" flag, 0 if none. */
static uint64_t g_vib_flag;
static O2nGameBoot g_game_boot;

static const char *const k_stop_names[] = {"none",       "exit",    "break",
                                           "crash",      "bad svc", "returned",
                                           "retry loop", "unimplemented", "out of memory",
                                           "GPU driver out of memory"};

static uint8_t *read_file(const char *path, size_t *len, size_t limit)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        return NULL;
    }
    /* Unbuffered, so the fread below is one read of the SD card: newlib's
       FILE buffer is 1 KiB here (libnx's fstat gives no block size), and a
       buffered fread would ask the card for each KiB on its own. */
    setvbuf(f, NULL, _IONBF, 0);
    struct stat sb;
    if (fstat(fileno(f), &sb) != 0 || sb.st_size <= 0) {
        fclose(f);
        return NULL;
    }
    size_t want = (size_t)sb.st_size;
    if (limit && want > limit) {
        want = limit;
    }
    uint8_t *buf = malloc(want);
    if (buf && fread(buf, 1, want, f) != want) {
        free(buf);
        buf = NULL;
    }
    fclose(f);
    *len = (size_t)sb.st_size; /* full size, even when only a prefix was read */
    return buf;
}

static void cleanup(void)
{
    uint32_t rc;
    if (g_b.stack_mapped) {
        rc = svcUnmapMemory((void *)(uintptr_t)g_b.stack_dst, (void *)(uintptr_t)g_b.stack_src,
                            g_b.stack_size);
        if (R_FAILED(rc)) {
            O2N_ERR("cleanup: unmap stack: 0x%x", rc);
            g_b.heap = false;
        }
        g_b.stack_mapped = false;
    }
    if (g_b.code_mapped) {
        for (uint32_t m = 0; m < g_b.lay.count; m++) {
            const O2nModuleLayout *ml = &g_b.lay.mod[m];
            rc = o2n_loader_unmap_module(g_b.dst + ml->offset, g_b.src + ml->offset, &ml->hdr,
                                         ml->size);
            if (R_FAILED(rc)) {
                O2N_ERR("cleanup: unmap %s: 0x%x", ml->name, rc);
                g_b.heap = false;
            }
        }
        uint32_t self_rc;
        Handle self = o2n_loader_self(&self_rc);
        rc = svcUnmapProcessCodeMemory(self, g_b.dst + g_b.lay.patch_offset,
                                       g_b.src + g_b.lay.patch_offset, g_b.lay.patch_size);
        if (R_FAILED(rc)) {
            O2N_ERR("cleanup: unmap patch area: 0x%x", rc);
            g_b.heap = false;
        }
        g_b.code_mapped = false;
    }
    if (g_b.heap) {
        rc = o2n_heap_set_extra(0, NULL);
        if (R_FAILED(rc)) {
            O2N_ERR("cleanup: shrink heap: 0x%x", rc);
        }
        g_b.heap = false;
    }
    o2n_gate_reset();
}

/* One game.ini entry hook (game_log, probe) at g's module offset, as veneer
   `index` to target: the module must exist, the offset be in its text and
   the word there (as rewritten) be g's. Returns 0, or -1 with err set. */
/* The runtime address of a module's text, or of the profile's code cave
   (cave_addr), and its size in bytes; 0 if there is no such module. */
static uint64_t module_text(const char *name, uint64_t cave_addr, uint32_t cave_bytes,
                            uint32_t *size)
{
    if (strcmp(name, O2N_PATCH_CAVE) == 0) {
        if (size) {
            *size = cave_addr ? cave_bytes : 0;
        }
        return cave_addr;
    }
    for (uint32_t m = 0; m < g_b.lay.count; m++) {
        const O2nModuleLayout *ml = &g_b.lay.mod[m];
        if (strcmp(ml->name, name) == 0) {
            if (size) {
                *size = ml->hdr.seg[0].size;
            }
            return g_b.dst + ml->offset;
        }
    }
    return 0;
}

static uint64_t boot_text(void *ctx, const char *name, uint32_t *size)
{
    const BootText *bt = ctx;
    return module_text(name, bt->cave_addr, bt->cave_bytes, size);
}

/* Profile patch words a probe sits on (patch_under): written into the image
   before the probe, so its veneer runs the patched instruction, and left out
   when the profile's patches are applied (drop_prewritten). */
#define PREWRITTEN_MAX 4
static const O2nPatch *g_prewritten[PREWRITTEN_MAX];
static uint32_t g_nprewritten;

/* The profile patch, always on and not a branch, that turns the word have at
   g's place into the word g names (a present gate needs a register the game
   does not hold there, e.g. a gate that stores a bit the game's patches
   take out of a word). NULL when there is none. */
static const O2nPatch *patch_under(const O2nGameInfo *gi, const O2nPatch *g, uint32_t have)
{
    for (uint32_t i = 0; gi && i < gi->patch_count; i++) {
        const O2nPatch *p = &gi->patch[i];
        if (!p->option && !p->branch && p->offset == g->offset && p->old_word == have &&
            p->new_word == g->old_word && strcmp(p->module, g->module) == 0) {
            return p;
        }
    }
    return NULL;
}

/* Leaves the patches written for probes (g_prewritten) out of use. */
static uint32_t drop_prewritten(O2nPatch *use, uint32_t n)
{
    uint32_t k = 0;
    for (uint32_t i = 0; i < n; i++) {
        bool done = false;
        for (uint32_t j = 0; j < g_nprewritten; j++) {
            const O2nPatch *p = g_prewritten[j];
            done |= use[i].offset == p->offset && use[i].old_word == p->old_word &&
                    use[i].new_word == p->new_word && strcmp(use[i].module, p->module) == 0;
        }
        if (!done) {
            use[k++] = use[i];
        }
    }
    return k;
}

/* The module g names, and its image in *img, when g's place lies in its text;
   NULL with err set if not. */
static const O2nModuleLayout *hook_place(const char *what, const O2nPatch *g, uint8_t **img,
                                         char *err, size_t errsz)
{
    const O2nModuleLayout *ml = NULL;
    for (uint32_t m = 0; m < g_b.lay.count; m++) {
        if (strcmp(g_b.lay.mod[m].name, g->module) == 0) {
            ml = &g_b.lay.mod[m];
        }
    }
    if (!ml) {
        o2n_snprintf(err, errsz, "%s %s+0x%x: the game has no module %s", what, g->module,
                     g->offset, g->module);
        return NULL;
    }
    if (g->offset >= ml->hdr.seg[0].size) {
        o2n_snprintf(err, errsz, "%s %s+0x%x: not in its text", what, g->module, g->offset);
        return NULL;
    }
    *img = (uint8_t *)(uintptr_t)(g_b.src + ml->offset);
    return ml;
}

static int install_at_entry(const char *what, const O2nPatch *g, uint32_t index, uint64_t target,
                            bool probe, const O2nGameInfo *gi, O2nRewriteTarget *t, char *err,
                            size_t errsz)
{
    uint8_t *img;
    const O2nModuleLayout *ml = hook_place(what, g, &img, err, errsz);
    if (!ml) {
        return -1;
    }
    uint64_t text = ml->hdr.seg[0].size;
    uint32_t have = o2n_rd32(img + g->offset);
    if (have != g->old_word) {
        const O2nPatch *p = probe ? patch_under(gi, g, have) : NULL;
        if (!p || g_nprewritten == PREWRITTEN_MAX) {
            o2n_snprintf(err, errsz, "%s %s+0x%x: the word there is 0x%08x, not 0x%08x", what,
                         g->module, g->offset, have, g->old_word);
            return -1;
        }
        o2n_wr32(img + g->offset, p->new_word);
        g_prewritten[g_nprewritten++] = p;
        O2N_INFO("%s %s+0x%x: on the word of the profile's patch (0x%08x -> 0x%08x), written "
                 "first",
                 what, g->module, g->offset, p->old_word, p->new_word);
    }
    char why[112];
    bool ok = probe ? o2n_hook_install_probe_at(img, text, g_b.dst + ml->offset, t, g->offset,
                                                index, target, why, sizeof(why))
                    : o2n_hook_install_at(img, text, g_b.dst + ml->offset, t, g->offset, index,
                                          target, why, sizeof(why));
    if (!ok) {
        o2n_snprintf(err, errsz, "%s %s+0x%x: %s", what, g->module, g->offset, why);
        return -1;
    }
    return 0;
}

/* Hooks the function of the game's heap library at g (o2n/heapfree.h): what
   the game's heaps free is given back once lazy memory runs (commit_boot.c). */
static int install_heap_free(const O2nPatch *g, O2nRewriteTarget *t, char *err, size_t errsz)
{
    uint8_t *img;
    const O2nModuleLayout *ml = hook_place("heap_free", g, &img, err, errsz);
    if (!ml) {
        return -1;
    }
    uint32_t have = o2n_rd32(img + g->offset);
    if (have != g->old_word) {
        o2n_snprintf(err, errsz, "heap_free %s+0x%x: the word there is 0x%08x, not 0x%08x",
                     g->module, g->offset, have, g->old_word);
        return -1;
    }
    char why[112];
    if (!o2n_hook_install_wrap_at(img, ml->hdr.seg[0].size, g_b.dst + ml->offset, t, g->offset,
                                  (uint64_t)(uintptr_t)o2n_heap_free_entry, &g_o2n_heap_free.body,
                                  why, sizeof(why))) {
        o2n_snprintf(err, errsz, "heap_free %s+0x%x: %s", g->module, g->offset, why);
        return -1;
    }
    O2N_INFO("heap_free %s+0x%x: what the game's heaps free goes through the runtime (%s)",
             g->module, g->offset, g->note[0] ? g->note : "no note");
    return 0;
}

/* The movie decoder's hooks (movie.c), installed only when every
   movie::Decoder method and every SDK function it calls is found: the game
   must never mix the SDK's decoder with the runtime's. Returns the number
   installed, 0 when the game has no movie decoder (or not all of it), -1
   with err set when a patch failed. */
static int install_movie(O2nRewriteTarget *t, char *err, size_t errsz)
{
    uint32_t found = 0;
    const char *missing = NULL;
    for (uint32_t i = 0; i < g_o2n_movie_hook_count; i++) {
        bool any = false;
        for (uint32_t m = 0; m < g_b.lay.count && !any; m++) {
            const O2nModuleLayout *ml = &g_b.lay.mod[m];
            any = o2n_hook_find((const uint8_t *)(uintptr_t)(g_b.src + ml->offset), ml->size,
                                &ml->hdr, g_o2n_movie_hooks[i].name) != 0;
        }
        found += any;
        if (!any && !missing) {
            missing = g_o2n_movie_hooks[i].name;
        }
    }
    if (!found) {
        O2N_INFO("movie: the game has no movie::Decoder");
        return 0;
    }
    if (missing) {
        O2N_ERR("movie: %u of %u movie::Decoder functions found (no %s); the SDK's decoder "
                "stays, and it needs the Switch 2's video decoder",
                found, g_o2n_movie_hook_count, missing);
        return 0;
    }
    O2nMovieSdk sdk;
    memset(&sdk, 0, sizeof(sdk));
    for (uint32_t i = 0; i < g_o2n_movie_sym_count; i++) {
        const O2nMovieSym *y = &g_o2n_movie_syms[i];
        uint64_t addr = 0;
        for (uint32_t m = 0; m < g_b.lay.count && !addr; m++) {
            const O2nModuleLayout *ml = &g_b.lay.mod[m];
            const uint8_t *img = (const uint8_t *)(uintptr_t)(g_b.src + ml->offset);
            uint64_t off = y->object ? o2n_hook_find_object(img, ml->size, &ml->hdr, y->name)
                                     : o2n_hook_find(img, ml->size, &ml->hdr, y->name);
            addr = off ? g_b.dst + ml->offset + off : 0;
        }
        if (!addr && !y->optional) {
            O2N_ERR("movie: the game does not define %s, which the runtime's decoder calls; the "
                    "SDK's decoder stays, and it needs the Switch 2's video decoder",
                    y->name);
            return 0;
        }
        if (!addr) {
            O2N_INFO("movie: optional SDK function %s not found", y->name);
        }
        memcpy((uint8_t *)&sdk + y->off, &addr, sizeof(addr));
    }
    o2n_movie_set_sdk(&sdk);
    bool hooked[32] = {false};
    if (g_o2n_movie_hook_count > sizeof(hooked) / sizeof(hooked[0])) {
        snprintf(err, errsz, "movie: %u hooks, flags for %u", g_o2n_movie_hook_count,
                 (unsigned)(sizeof(hooked) / sizeof(hooked[0])));
        return -1;
    }
    int total = 0;
    for (uint32_t m = 0; m < g_b.lay.count; m++) {
        const O2nModuleLayout *ml = &g_b.lay.mod[m];
        int n = o2n_hook_install((uint8_t *)(uintptr_t)(g_b.src + ml->offset), ml->size,
                                 &ml->hdr, g_b.dst + ml->offset, t, g_o2n_movie_hooks,
                                 g_o2n_movie_hook_count, hooked, err, errsz);
        if (n < 0) {
            char tmp[160];
            snprintf(tmp, sizeof(tmp), "%s: %s", ml->name, err);
            snprintf(err, errsz, "%s", tmp);
            return -1;
        }
        if (n > 0) {
            O2N_INFO("%-8s %d movie decoder hook(s) installed", ml->name, n);
        }
        total += n;
    }
    return total;
}

/* An SDK symbol's runtime address in any module, or 0. */
static uint64_t find_sym(const char *name, bool object)
{
    for (uint32_t m = 0; m < g_b.lay.count; m++) {
        const O2nModuleLayout *ml = &g_b.lay.mod[m];
        const uint8_t *img = (const uint8_t *)(uintptr_t)(g_b.src + ml->offset);
        uint64_t off = object ? o2n_hook_find_object(img, ml->size, &ml->hdr, name)
                              : o2n_hook_find(img, ml->size, &ml->hdr, name);
        if (off) {
            return g_b.dst + ml->offset + off;
        }
    }
    return 0;
}

/* The nn::codec video decoder (vdec.c): whether the game defines every
   required entry point and every SDK function the decoder calls. With log,
   says what is missing. */
static bool vdec_complete(bool log)
{
    uint32_t found = 0, required = 0;
    const char *missing = NULL;
    for (uint32_t i = 0; i < g_o2n_vdec_hook_count; i++) {
        if (g_o2n_vdec_hook_optional[i]) {
            continue;
        }
        required++;
        if (find_sym(g_o2n_vdec_hooks[i].name, false)) {
            found++;
        } else if (!missing) {
            missing = g_o2n_vdec_hooks[i].name;
        }
    }
    if (!found) {
        if (log) {
            O2N_INFO("vdec: the game has no nn::codec video decoder");
        }
        return false;
    }
    for (uint32_t g = 0; g < g_o2n_vdec_need_one_count && !missing; g++) {
        bool any = false;
        for (uint32_t k = 0; k < 4 && !any; k++) {
            const char *n = g_o2n_vdec_need_one[g][k];
            any = n[0] && find_sym(n, false);
        }
        if (!any) {
            missing = g_o2n_vdec_need_one[g][0];
        }
    }
    if (missing) {
        if (log) {
            O2N_ERR("vdec: %u of %u nn::codec decoder functions found (no %s); the SDK's "
                    "decoder stays, and it needs the Switch 2's decoder service",
                    found, required, missing);
        }
        return false;
    }
    for (uint32_t i = 0; i < g_o2n_vdec_sym_count; i++) {
        if (!find_sym(g_o2n_vdec_syms[i].name, g_o2n_vdec_syms[i].object) &&
            !g_o2n_vdec_syms[i].optional) {
            if (log) {
                O2N_ERR("vdec: the game does not define %s, which the runtime's decoder calls; "
                        "the SDK's decoder stays",
                        g_o2n_vdec_syms[i].name);
            }
            return false;
        }
    }
    return true;
}

/* The nn::codec video decoder's hooks: all of them or none (vdec_complete).
   Returns the number installed, 0 when not installed, -1 with err set when
   a patch failed. */
static int install_vdec(O2nRewriteTarget *t, char *err, size_t errsz)
{
    if (!vdec_complete(true)) {
        return 0;
    }
    O2nVdecSdk sdk;
    memset(&sdk, 0, sizeof(sdk));
    for (uint32_t i = 0; i < g_o2n_vdec_sym_count; i++) {
        const O2nHookSym *y = &g_o2n_vdec_syms[i];
        uint64_t addr = find_sym(y->name, y->object);
        memcpy((uint8_t *)&sdk + y->off, &addr, sizeof(addr));
    }
    o2n_vdec_set_sdk(&sdk);
    bool hooked[128] = {false};
    if (g_o2n_vdec_hook_count > sizeof(hooked) / sizeof(hooked[0])) {
        snprintf(err, errsz, "vdec: %u hooks, flags for %u", g_o2n_vdec_hook_count,
                 (unsigned)(sizeof(hooked) / sizeof(hooked[0])));
        return -1;
    }
    int total = 0;
    for (uint32_t m = 0; m < g_b.lay.count; m++) {
        const O2nModuleLayout *ml = &g_b.lay.mod[m];
        int n = o2n_hook_install((uint8_t *)(uintptr_t)(g_b.src + ml->offset), ml->size,
                                 &ml->hdr, g_b.dst + ml->offset, t, g_o2n_vdec_hooks,
                                 g_o2n_vdec_hook_count, hooked, err, errsz);
        if (n < 0) {
            char tmp[160];
            snprintf(tmp, sizeof(tmp), "%s: %s", ml->name, err);
            snprintf(err, errsz, "%s", tmp);
            return -1;
        }
        if (n > 0) {
            O2N_INFO("%-8s %d nn::codec decoder hook(s) installed", ml->name, n);
        }
        total += n;
    }
    return total;
}

#define FAIL(...)                                                                                  \
    do {                                                                                           \
        snprintf(err, errsz, __VA_ARGS__);                                                         \
        O2N_ERR("boot failed: %s", err);                                                           \
        goto fail;                                                                                 \
    } while (0)

static void log_memory(const char *when)
{
    u64 total = 0, used = 0;
    svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
    O2N_INFO("memory %s: total %lu MiB, used %lu MiB, free %lu MiB", when,
             (unsigned long)(total >> 20), (unsigned long)(used >> 20),
             (unsigned long)((total - used) >> 20));
}

/* Resource limits of the application group. pm gives applications 96
   threads, 0 events, 32 transfer memories and 1 session; the launcher and
   the game share them. */
static void log_limits(const char *when)
{
    u64 h = 0;
    if (R_FAILED(svcGetInfo(&h, InfoType_ResourceLimit, INVALID_HANDLE, 0)) || !h) {
        O2N_INFO("limits %s: unavailable", when);
        return;
    }
    static const char *const names[] = {"memory", "threads", "events", "tmem", "sessions"};
    char line[160];
    size_t len = 0;
    for (int r = LimitableResource_Threads; r <= LimitableResource_Sessions; r++) {
        s64 cur = -1, max = -1;
        svcGetResourceLimitCurrentValue(&cur, (Handle)h, (LimitableResource)r);
        svcGetResourceLimitLimitValue(&max, (Handle)h, (LimitableResource)r);
        len += (size_t)snprintf(line + len, sizeof(line) - len, " %s %ld/%ld", names[r],
                                (long)cur, (long)max);
    }
    svcCloseHandle((Handle)h);
    O2N_INFO("limits %s (used/max):%s", when, line);
}

/* A Switch 1 application has 96 threads (pm's application resource limit);
   Zelda: Ocarina of Time alone wants 93 by the time it opens its first
   movie, and the runtime holds a few. pm:shell BoostApplicationThreadResourceLimit
   (11.0.0+, the call the system makes for some applications) raises the
   limit of the running application. Logged with the limit before and after. */
static void boost_threads(void)
{
    s64 before = -1, after = -1;
    u64 h = 0;
    bool have = R_SUCCEEDED(svcGetInfo(&h, InfoType_ResourceLimit, INVALID_HANDLE, 0)) && h;
    if (have) {
        svcGetResourceLimitLimitValue(&before, (Handle)h, LimitableResource_Threads);
    }
    Result rc = pmshellInitialize();
    if (R_SUCCEEDED(rc)) {
        rc = pmshellBoostApplicationThreadResourceLimit();
        pmshellExit();
    }
    if (have) {
        svcGetResourceLimitLimitValue(&after, (Handle)h, LimitableResource_Threads);
        svcCloseHandle((Handle)h);
    }
    if (R_SUCCEEDED(rc)) {
        O2N_INFO("threads: pm:shell BoostApplicationThreadResourceLimit: limit %ld -> %ld",
                 (long)before, (long)after);
    } else {
        O2N_ERR("threads: pm:shell BoostApplicationThreadResourceLimit: 0x%x; the limit stays "
                "%ld",
                rc, (long)before);
    }
}

/* libnx: 0 = for an NSO, keep the applet open until process exit and leave
   through ISelfController Exit; 2 = close it when appletExit is called. */
extern u32 __nx_applet_exit_mode;

/* Sends ISelfController Exit; am then ends the process. Returns only if it
   could not be sent, or if the process is still alive 5 s later. */
static Result send_exit(Service *self, const char *via)
{
    O2N_INFO("sending ISelfController Exit (%s)", via);
    o2n_logfile_pump();
    Result rc = serviceDispatch(self, 0);
    O2N_INFO("ISelfController Exit -> 0x%x; waiting for am to end the process", rc);
    o2n_logfile_pump();
    if (R_SUCCEEDED(rc)) {
        for (int i = 0; i < 50; i++) {
            svcSleepThread(100000000ULL);
        }
        O2N_ERR("am did not end the process within 5 s of Exit");
    }
    return rc;
}

/* am's ISelfController through a new appletOE session, opened by hand.
   libnx's appletInitialize is not used: it waits for a focus message, which
   never comes when the game has already received it. */
static Result exit_through_new_session(void)
{
    Service ao, proxy, self;
    Result rc = 0;
    int tries;
    /* am frees appletOE's single session once it has seen the game's close. */
    for (tries = 1; tries <= 40; tries++) {
        rc = smGetService(&ao, "appletOE");
        if (R_SUCCEEDED(rc)) {
            break;
        }
        svcSleepThread(25000000ULL);
    }
    if (R_FAILED(rc)) {
        O2N_ERR("appletOE: no session (0x%x after %d tries)", rc, tries);
        return rc;
    }
    /* OpenApplicationProxy: reserved u64 0, pid, process handle. am answers
       0x19280 while it is not ready; official code retries. */
    u64 reserved = 0;
    for (tries = 1; tries <= 40; tries++) {
        rc = serviceDispatchIn(&ao, 0, reserved, .in_send_pid = true, .in_num_handles = 1,
                               .in_handles = {CUR_PROCESS_HANDLE}, .out_num_objects = 1,
                               .out_objects = &proxy);
        if ((rc & 0x3FFFFF) != 0x19280) {
            break;
        }
        svcSleepThread(25000000ULL);
    }
    if (R_FAILED(rc)) {
        O2N_ERR("appletOE OpenApplicationProxy: 0x%x (%d tries)", rc, tries);
        return rc;
    }
    rc = serviceDispatch(&proxy, 1, .out_num_objects = 1, .out_objects = &self);
    if (R_FAILED(rc)) {
        O2N_ERR("IApplicationProxy GetSelfController: 0x%x", rc);
        return rc;
    }
    return send_exit(&self, "new appletOE session");
}

/* Leave the way an application normally does: through am's ISelfController
   Exit. A bare svcExitProcess makes the system show "The software was closed
   because an error occurred" (so does pm:shell TerminateProcess).
   First choice: the game's own ISelfController, which the IPC trace follows;
   no new session is needed (the application may create only one, its sm:
   connection, which the game holds). If that session is gone (am closes a
   session on an unknown command), close the game's sessions, reconnect to
   sm and open appletOE by hand. */
static void NX_NORETURN leave(void)
{
    o2n_mp_stop();
    uint32_t h = 0, id = 0;
    if (o2n_ipc_find_object(O2N_IF_AM_SELF, &h, &id)) {
        Service self = {.session = h, .own_handle = 0, .object_id = id, .pointer_buffer_size = 0};
        char via[64];
        o2n_snprintf(via, sizeof(via), "the game's session 0x%x, object %u", h, id);
        send_exit(&self, via);
    } else {
        O2N_INFO("the game holds no ISelfController");
    }
    uint32_t hs[512];
    uint32_t n = o2n_ipc_take_all(hs, 512);
    for (uint32_t k = 0; k < n; k++) {
        svcCloseHandle(hs[k]);
    }
    O2N_INFO("closed %u game sessions; reconnecting to sm to exit through a new am session", n);
    o2n_logfile_pump();
    Result rc = o2n_sm_reopen();
    if (R_SUCCEEDED(rc)) {
        rc = exit_through_new_session();
    }
    O2N_ERR("exit through am failed (0x%x); exiting directly", rc);
    o2n_logfile_close();
    svcExitProcess();
    __builtin_unreachable();
}

/* Boot watchdog, from the end of the self-tests to the game thread's start.
   Log lines reach the card only when the launcher's main thread writes them
   (o2n_logfile_pump), so a stop of that thread in these steps would leave
   no trace of where it stopped. If the main thread has not started the
   game 5 s after the self-tests, this thread logs the step it is in, its
   registers and call chain (paused only to copy them) and writes the
   log. It changes nothing else. */
static const char *volatile g_boot_step = "the self-tests";
static volatile bool g_boot_started;
static Thread g_boot_wd;
static bool g_boot_wd_on;

static void boot_step(const char *what)
{
    g_boot_step = what;
    o2n_logfile_pump();
}

static void boot_wd_main(void *arg)
{
    (void)arg;
    for (int i = 0; i < 50 && !g_boot_started; i++) {
        svcSleepThread(100000000LL);
    }
    if (g_boot_started) {
        return;
    }
    Handle h = envGetMainThreadHandle();
    ThreadContext ctx;
    Result rc = svcSetThreadActivity(h, ThreadActivity_Paused);
    if (R_SUCCEEDED(rc)) {
        rc = svcGetThreadContext3(&ctx, h);
        if (R_SUCCEEDED(rc)) {
            char pc[48], lr[48];
            o2n_gate_describe(ctx.pc.x, pc, sizeof(pc));
            o2n_gate_describe(ctx.lr, lr, sizeof(lr));
            O2N_ERR("boot: the launcher's main thread is still at \"%s\" 5 s after the "
                    "self-tests: pc %s, lr %s, call chain:",
                    g_boot_step, pc, lr);
            o2n_gate_log_backtrace(O2N_LOG_ERROR, ctx.fp);
        }
        svcSetThreadActivity(h, ThreadActivity_Runnable);
    }
    if (R_FAILED(rc)) {
        O2N_ERR("boot: the launcher's main thread is still at \"%s\" 5 s after the "
                "self-tests (its registers could not be read: 0x%x)",
                g_boot_step, rc);
    }
    o2n_logfile_pump();
}

static void boot_wd_start(void)
{
    g_boot_wd_on = R_SUCCEEDED(threadCreate(&g_boot_wd, boot_wd_main, NULL, NULL, 0x4000, 0x2C,
                                            -2)) &&
                   R_SUCCEEDED(threadStart(&g_boot_wd));
}

static void boot_wd_stop(void)
{
    g_boot_started = true;
    if (g_boot_wd_on) {
        threadWaitForExit(&g_boot_wd);
        threadClose(&g_boot_wd);
        g_boot_wd_on = false;
    }
}

/* After the launcher's applet is closed: check, and log, that appletOE has a
   free session again before the game asks for one. */
static void probe_applet_free(void)
{
    Result rc = 0;
    int tries;
    for (tries = 1; tries <= 40; tries++) {
        Service s;
        rc = smGetService(&s, "appletOE");
        if (R_SUCCEEDED(rc)) {
            serviceClose(&s);
            break;
        }
        svcSleepThread(25000000ULL);
    }
    O2N_INFO("appletOE after closing the launcher's applet: 0x%x (try %d)", rc,
             tries > 40 ? 40 : tries);
    svcSleepThread(50000000ULL); /* let am see the probe's close too */
}

static void log_block(const char *what, uint64_t addr)
{
    MemoryInfo mi;
    u32 pi;
    Result rc = svcQueryMemory(&mi, &pi, addr);
    O2N_INFO("  %-14s 0x%lx: block 0x%lx+0x%lx type 0x%x perm %x attr %x (0x%x)", what,
             (unsigned long)addr, (unsigned long)mi.addr, (unsigned long)mi.size, mi.type,
             mi.perm, mi.attr, rc);
}

/* Where the heap really is, from every source, right before the game runs. */
static void log_heap_layout(uint64_t reserve)
{
    u64 start = 0, size = 0;
    svcGetInfo(&start, InfoType_HeapRegionAddress, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&size, InfoType_HeapRegionSize, CUR_PROCESS_HANDLE, 0);
    uint64_t base = o2n_heap_base();
    O2N_INFO("heap: launcher base 0x%lx, kernel region 0x%lx+0x%lx, reserve 0x%lx",
             (unsigned long)base, (unsigned long)start, (unsigned long)size,
             (unsigned long)reserve);
    log_block("region start", start);
    log_block("launcher base", base);
    log_block("arena source", g_b.src);
    log_block("stack source", g_b.stack_src);
    log_block("reserve end-1", base + reserve - 1);
    log_block("reserve end", base + reserve);
}

static void log_header(const O2nConfig *cfg, const char *game)
{
    u32 hos = hosversionGet();
    char build[2 * BUILD_ID_SHOWN + 1];
    own_build_id(build, sizeof(build));
    O2N_INFO("Ounce2NX %s runtime (build %s)", O2N_VERSION, build);
    O2N_INFO("firmware %u.%u.%u%s, game folder \"%s\"", HOSVER_MAJOR(hos), HOSVER_MINOR(hos),
             HOSVER_MICRO(hos), hosversionIsAtmosphere() ? " (Atmosphere)" : "", game);
    O2N_INFO_LONG("settings: log_level %s, svc_trace %s, ipc_trace %s, boot_stop %s, retry_stop %u, "
             "overlay %s, video_capture %s, render %ux%u, upscaling %s, dynamic %s, "
             "dynamic_floor %ux%u, texture_size %u, docked_output %u, fps_limit %u, "
             "fourth_core %s, console_mode %s, language %s, performance_profile 0x%08x, "
             "diagnostics %s, draw_timing %s, draw_dump_sticks %s",
             o2n_level_name(cfg->log_level), o2n_trace_name(cfg->svc_trace),
             o2n_trace_name(cfg->ipc_trace), o2n_stop_name(cfg->boot_stop), cfg->retry_stop,
             cfg->overlay ? "on" : "off", cfg->video_capture ? "on" : "off", cfg->render_w,
             cfg->render_h, cfg->upscaling[0] ? cfg->upscaling : "none",
             cfg->dynamic ? "on" : "off", cfg->floor_w, cfg->floor_h, cfg->texture_size,
             cfg->docked_output, cfg->fps_limit,
             cfg->fourth_core == 1   ? "on"
             : cfg->fourth_core == 2 ? "service"
                                     : "off",
             cfg->console_mode == O2N_CONSOLE_HANDHELD ? "handheld"
             : cfg->console_mode == O2N_CONSOLE_DOCKED ? "docked"
                                                       : "auto",
             cfg->language[0] ? cfg->language : "game", cfg->perf_profile, cfg->diagnostics ? "on" : "off", cfg->draw_timing ? "on" : "off",
             cfg->draw_dump_sticks ? "on" : "off");
    O2N_INFO("launcher image o2n at 0x%lx..0x%lx, heap base 0x%lx",
             (unsigned long)g_o2n_self_start, (unsigned long)g_o2n_self_end,
             (unsigned long)o2n_heap_base());
    log_memory("at start");
    log_limits("at start");
}

/* A supervisor step that held the loop for long (run 32: no status line
   for half a minute while the intro played, memory reclaim included). */
#define SUP_SLOW_NS 1000000000ULL
static uint32_t g_sup_slow_told;
uint64_t g_o2n_sup_log_ticks, g_o2n_sup_reclaim_ticks;
static u64 g_sup_step_t0; /* the tick the step in g_sup_step began at */

static void sup_step_done(const char *what, u64 t0)
{
    const u64 took = armGetSystemTick() - t0;
    if (strcmp(what, "log write") == 0) {
        __atomic_add_fetch(&g_o2n_sup_log_ticks, took, __ATOMIC_RELAXED);
    } else if (strcmp(what, "memory reclaim") == 0) {
        __atomic_add_fetch(&g_o2n_sup_reclaim_ticks, took, __ATOMIC_RELAXED);
    }
    uint64_t ns = armTicksToNs(took);
    if (ns >= SUP_SLOW_NS && g_sup_slow_told < 64) {
        g_sup_slow_told++;
        O2N_INFO("supervisor: %s took %lu ms (frame %u)", what, (unsigned long)(ns / 1000000ULL),
                 __atomic_load_n(&g_o2n_gfx.frames, __ATOMIC_RELAXED));
    }
}
static const char *volatile g_sup_step = "start";
static uint64_t g_sup_beat;

/* For the frame pacing lines (graphics service thread): the two may be one
   step apart. */
const char *o2n_sup_step_now(uint64_t *since)
{
    *since = __atomic_load_n(&g_sup_step_t0, __ATOMIC_RELAXED);
    return g_sup_step;
}
/* After the console sleeps (a gap of WAKE_GAP_NS or more between two steps of
   the supervisor, or one step that long): for WAKE_TRACE_NS each step is
   logged before it runs, with the frames presented, and the log is written at
   once, so a stop after the wake shows the step it stopped in (a run froze
   after a sleep with no trace of where). */
#define WAKE_GAP_NS (10ull * 1000000000ull)
#define WAKE_TRACE_NS (30ull * 1000000000ull)
static u64 g_wake_last, g_wake_until;
static void sup_wake_step(const char *what, u64 now)
{
    if (g_wake_last && armTicksToNs(now - g_wake_last) >= WAKE_GAP_NS) {
        O2N_INFO("supervisor: woke after %lu s (frame %u, before \"%s\")",
                 (unsigned long)(armTicksToNs(now - g_wake_last) / 1000000000ull),
                 __atomic_load_n(&g_o2n_gfx.frames, __ATOMIC_RELAXED), what);
        g_wake_until = now + armNsToTicks(WAKE_TRACE_NS);
    }
    g_wake_last = now;
    if (g_wake_until && now < g_wake_until && strcmp(what, "log write") != 0) {
        O2N_INFO("after wake: %s (frame %u)", what,
                 __atomic_load_n(&g_o2n_gfx.frames, __ATOMIC_RELAXED));
        o2n_logfile_pump();
    }
}

#define SUP_STEP(what, call)                                                                   \
    do {                                                                                       \
        u64 sup_t0_ = armGetSystemTick();                                                      \
        sup_wake_step(what, sup_t0_);                                                          \
        __atomic_store_n(&g_sup_step_t0, sup_t0_, __ATOMIC_RELAXED);                           \
        g_sup_step = what;                                                                     \
        g_o2n_step = what; /* the run watchdog's heartbeat */                                  \
        call;                                                                                  \
        sup_step_done(what, sup_t0_);                                                          \
        g_wake_last = armGetSystemTick();                                                      \
        if (armTicksToNs(g_wake_last - sup_t0_) >= WAKE_GAP_NS) {                              \
            O2N_INFO("supervisor: woke in \"%s\" (frame %u)", what,                            \
                     __atomic_load_n(&g_o2n_gfx.frames, __ATOMIC_RELAXED));                    \
            g_wake_until = g_wake_last + armNsToTicks(WAKE_TRACE_NS);                          \
        }                                                                                      \
    } while (0)

/* --- supervisor watchdog ------------------------------------------------------
 * The supervisor logs a status line every 5 s and writes the log file; when
 * it stops (runs 35, 36 and 39 froze with no trace of where), this thread
 * says where it, the graphics service thread and every game thread are, and
 * writes the log file itself. */
#define SUP_WD_AFTER_S 15u
static Thread g_sup_wd;

static void sup_wd_thread(Handle h, const char *who, bool chain)
{
    char pc[48], lr[48];
    ThreadContext ctx;
    u64 tid = 0;
    svcGetThreadId(&tid, h);
    Result prc = svcSetThreadActivity(h, ThreadActivity_Paused);
    Result rc = svcGetThreadContext3(&ctx, h);
    if (R_SUCCEEDED(rc)) {
        o2n_gate_describe(ctx.pc.x, pc, sizeof(pc));
        o2n_gate_describe(ctx.lr, lr, sizeof(lr));
        /* In o2n_svc_invoke x19 points at the game's SVC registers, and the
           game's x30 sits above the trampoline's frame (stall.c snap). */
        char args[128] = "";
        uint64_t inv = (uint64_t)(uintptr_t)&o2n_svc_invoke;
        uint64_t x19 = ctx.cpu_gprs[19].x;
        if (ctx.pc.x >= inv && ctx.pc.x < inv + 0x40 + 0x80 * 8 && o2n_gate_readable(x19, 32)) {
            const volatile uint64_t *a = (const volatile uint64_t *)(uintptr_t)x19;
            char glr[48] = "?";
            if (o2n_gate_readable(x19 + sizeof(O2nGateFrame) + 8, 8)) {
                o2n_gate_describe(*(const volatile uint64_t *)(uintptr_t)(x19 + sizeof(O2nGateFrame) + 8),
                                  glr, sizeof(glr));
            }
            snprintf(args, sizeof(args), "; svc args 0x%lx 0x%lx 0x%lx 0x%lx, game lr %s",
                     (unsigned long)a[0], (unsigned long)a[1], (unsigned long)a[2],
                     (unsigned long)a[3], glr);
        }
        O2N_ERR("watchdog:   %s thread %lu: pc %s, lr %s, sp 0x%lx%s%s", who, (unsigned long)tid,
                pc, lr, (unsigned long)ctx.sp,
                R_SUCCEEDED(prc) ? "" : " (it was paused already)", args);
        if (chain || !strncmp(pc, "o2n", 3) || !strncmp(lr, "o2n", 3)) {
            o2n_gate_log_backtrace(O2N_LOG_ERROR, ctx.fp);
        }
    } else {
        O2N_ERR("watchdog:   %s thread %lu: registers not read (pause 0x%x, context 0x%x)", who,
                (unsigned long)tid, prc, rc);
    }
    if (R_SUCCEEDED(prc)) {
        svcSetThreadActivity(h, ThreadActivity_Runnable);
    }
}

static void sup_wd_main(void *arg)
{
    (void)arg;
    uint64_t seen = ~0ull;
    uint32_t still = 0, told = 0, census = 0;
    while (__atomic_load_n(&g_o2n_stop.reason, __ATOMIC_ACQUIRE) == O2N_STOP_NONE) {
        svcSleepThread(1000000000ull);
        /* Every 10 s, where every game thread is (run 45: the game's logic
           stopped in the menu while frames and sound went on, with nothing
           in the log to say which thread waited on what). */
        if (++census >= 30 && __atomic_load_n(&g_o2n_gfx.frames, __ATOMIC_RELAXED) &&
            !o2n_pause_lock_taken()) {
            census = 0;
            o2n_pause_lock();
            uint32_t handles[O2N_GATE_MAX_THREADS];
            uint32_t n = o2n_gate_threads(handles, O2N_GATE_MAX_THREADS);
            O2N_INFO("census: %u game threads at frame %u:", n,
                     __atomic_load_n(&g_o2n_gfx.frames, __ATOMIC_RELAXED));
            for (uint32_t i = 0; i < n; i++) {
                sup_wd_thread(handles[i], "census", false);
            }
            o2n_pause_unlock();
        }
        uint64_t b = __atomic_load_n(&g_sup_beat, __ATOMIC_ACQUIRE);
        if (b != seen) {
            seen = b;
            still = 0;
            continue;
        }
        still++;
        /* At 15 s, 45 s and 105 s of one stop. */
        static const uint32_t at[3] = {SUP_WD_AFTER_S, 3 * SUP_WD_AFTER_S, 7 * SUP_WD_AFTER_S};
        if (told >= 3 || still != at[told]) {
            continue;
        }
        told++;
        uint32_t pl, pausing, droppers;
        o2n_pack_locks(&pl, &pausing, &droppers);
        const char *step = g_sup_step;
        O2N_ERR("watchdog: the supervisor has not come round for %u s (in \"%s\", frame %u); "
                "pause lock %s, pack lock %u, pack pausing %u, shader drops %u; threads:",
                still, step, __atomic_load_n(&g_o2n_gfx.frames, __ATOMIC_RELAXED),
                o2n_pause_lock_taken() ? "taken" : "free", pl, pausing, droppers);
        sup_wd_thread(envGetMainThreadHandle(), "supervisor", true);
        uint32_t svc = o2n_gfx_service_handle();
        if (svc) {
            sup_wd_thread(svc, "graphics service", true);
        }
        uint32_t handles[O2N_GATE_MAX_THREADS];
        uint32_t n = o2n_gate_threads(handles, O2N_GATE_MAX_THREADS);
        for (uint32_t i = 0; i < n; i++) {
            sup_wd_thread(handles[i], "game", false);
        }
        if (strcmp(step, "log write") != 0) {
            o2n_logfile_pump();
        }
    }
}

/* Every 30 s, where every game thread is (run 45: the game's logic stopped
   in the menu while frames and sound went on). From the supervisor: the
   process has 96 threads and the game uses them all (run 47: a watchdog
   thread of the runtime's own left the video decoder's worker none). */
static void sup_census(void)
{
    static u64 last;
    u64 now = armGetSystemTick();
    if ((last && armTicksToNs(now - last) < 10000000000ull) ||
        !__atomic_load_n(&g_o2n_gfx.frames, __ATOMIC_RELAXED)) {
        return;
    }
    last = now;
    o2n_pause_lock();
    uint32_t handles[O2N_GATE_MAX_THREADS];
    uint32_t n = o2n_gate_threads(handles, O2N_GATE_MAX_THREADS);
    O2N_INFO("census: %u game threads at frame %u:", n,
             __atomic_load_n(&g_o2n_gfx.frames, __ATOMIC_RELAXED));
    uint32_t svc = o2n_gfx_service_handle();
    if (svc) {
        sup_wd_thread(svc, "census graphics service", false);
    }
    for (uint32_t i = 0; i < n; i++) {
        sup_wd_thread(handles[i], "census", false);
    }
    o2n_pause_unlock();
    /* The Switch 2 NVN calls that do nothing here, with their counts so far:
       the frame pacing report that also lists them comes too seldom to show
       a scene's (EVT67: once, at frame 164). */
    extern void o2n_nvn_s2_report(void);
    o2n_nvn_s2_report();
    extern void o2n_nvn_clocks_log(void);
    o2n_nvn_clocks_log();
}

/* The SD card's traffic, every status round with some (STATUS_EVERY_NS): what
   the runtime wrote in the window (the log, the shader lists, the pack store)
   and how long the card's reads took by what they began near (o2n/cardq.h);
   the run's totals every 30 s and at the end. A run then shows what the card
   was asked to write, and whether its slow reads follow the writes. */
static void sd_status(bool final)
{
    static O2nLogFileStats lw;
    static O2nPackCardStats pw;
    static uint64_t list_bytes0, list_writes0, list_ticks0, pieces0, piece_ticks0;
    static uint64_t reads0[O2N_CARDQ_NEARS], ticks0[O2N_CARDQ_NEARS];
    static u64 t_last;
    static uint32_t rounds;
    O2nCardQ *q = &g_o2n_cardq;
    O2nLogFileStats l;
    O2nPackCardStats p;
    uint64_t list_bytes, list_writes, list_ticks;
    o2n_logfile_stats(&l);
    o2n_pack_card_stats(&p);
    o2n_nvn_lists_stats(&list_bytes, &list_writes, &list_ticks);
    const uint64_t pieces = __atomic_load_n(&q->pieces, __ATOMIC_RELAXED);
    const uint64_t piece_ticks = __atomic_load_n(&q->piece_ticks, __ATOMIC_RELAXED);
    uint64_t reads[O2N_CARDQ_NEARS], ticks[O2N_CARDQ_NEARS], most[O2N_CARDQ_NEARS];
    uint64_t nreads = 0, nticks = 0;
    for (uint32_t c = 0; c < O2N_CARDQ_NEARS; c++) {
        reads[c] = __atomic_load_n(&q->near_reads[c], __ATOMIC_RELAXED);
        ticks[c] = __atomic_load_n(&q->near_ticks[c], __ATOMIC_RELAXED);
        most[c] = __atomic_exchange_n(&q->near_max[c], 0, __ATOMIC_RELAXED);
        nreads += reads[c] - reads0[c];
        nticks += ticks[c] - ticks0[c];
    }
    const u64 now = armGetSystemTick();
#define SD_MS(t) ((unsigned long)(armTicksToNs(t) / 1000000ull))
    if (nreads || l.writes != lw.writes || l.syncs != lw.syncs || p.writes != pw.writes ||
        list_writes != list_writes0) {
        O2N_INFO_LONG(
            "SD card: in %lu ms the log wrote %lu KiB in %lu writes and %lu fsyncs (%lu ms, %lu ms "
            "of them in the fsyncs), the shader lists %lu KiB in %lu writes (%lu ms), the pack "
            "store %lu KiB in %lu writes of %lu pieces (%lu ms); %lu reads took %lu ms; the "
            "longest read behind a store piece %lu ms (%lu reads), behind a log or list write "
            "%lu ms (%lu), in the second after a store piece %lu ms (%lu), in the second after a "
            "log or list write %lu ms (%lu), with no write near %lu ms (%lu)",
            t_last ? SD_MS(now - t_last) : 0ul, (unsigned long)((l.bytes - lw.bytes) >> 10),
            (unsigned long)(l.writes - lw.writes), (unsigned long)(l.syncs - lw.syncs),
            SD_MS(l.write_ticks - lw.write_ticks + l.sync_ticks - lw.sync_ticks),
            SD_MS(l.sync_ticks - lw.sync_ticks),
            (unsigned long)((list_bytes - list_bytes0) >> 10),
            (unsigned long)(list_writes - list_writes0), SD_MS(list_ticks - list_ticks0),
            (unsigned long)((p.wrote - pw.wrote) >> 10), (unsigned long)(p.writes - pw.writes),
            (unsigned long)(pieces - pieces0), SD_MS(piece_ticks - piece_ticks0),
            (unsigned long)nreads, SD_MS(nticks), SD_MS(most[O2N_CARDQ_NEAR_STORE]),
            (unsigned long)(reads[O2N_CARDQ_NEAR_STORE] - reads0[O2N_CARDQ_NEAR_STORE]),
            SD_MS(most[O2N_CARDQ_NEAR_FILE]),
            (unsigned long)(reads[O2N_CARDQ_NEAR_FILE] - reads0[O2N_CARDQ_NEAR_FILE]),
            SD_MS(most[O2N_CARDQ_NEAR_AFTER_STORE]),
            (unsigned long)(reads[O2N_CARDQ_NEAR_AFTER_STORE] -
                            reads0[O2N_CARDQ_NEAR_AFTER_STORE]),
            SD_MS(most[O2N_CARDQ_NEAR_AFTER_FILE]),
            (unsigned long)(reads[O2N_CARDQ_NEAR_AFTER_FILE] - reads0[O2N_CARDQ_NEAR_AFTER_FILE]),
            SD_MS(most[O2N_CARDQ_NEAR_CLEAR]),
            (unsigned long)(reads[O2N_CARDQ_NEAR_CLEAR] - reads0[O2N_CARDQ_NEAR_CLEAR]));
    }
    if (final || ++rounds % 6 == 0) {
        O2N_INFO_LONG(
            "SD card since the start: the log %lu KiB in %lu writes (%lu ms, the longest %lu ms) "
            "and %lu fsyncs (%lu ms, the longest %lu ms), %lu of those rounds written at once "
            "(a stop, a crash, HOME, a watchdog), %lu writes failed; the shader lists %lu KiB in "
            "%lu writes (%lu ms); the pack store %lu MiB in %lu writes (%lu ms, the longest %lu "
            "ms; %lu MiB of it ahead of need, the rest with memory short), %lu MiB read back in %lu reads (%lu ms); of the packed bytes freed since the "
            "start %lu MiB were on the card only, %lu MiB had a copy there never read (their page "
            "was still in memory), %lu MiB were in memory only; %lu store pages written gave "
            "their copy up and took chunks again",
            (unsigned long)(l.bytes >> 10), (unsigned long)l.writes, SD_MS(l.write_ticks),
            SD_MS(l.write_max), (unsigned long)l.syncs, SD_MS(l.sync_ticks), SD_MS(l.sync_max),
            (unsigned long)l.forced, (unsigned long)l.failed, (unsigned long)(list_bytes >> 10),
            (unsigned long)list_writes, SD_MS(list_ticks), (unsigned long)(p.wrote >> 20),
            (unsigned long)p.writes, SD_MS(p.write_ticks), SD_MS(p.write_max),
            (unsigned long)(p.wrote_ahead >> 20), (unsigned long)(p.read_bytes >> 20), (unsigned long)p.reads, SD_MS(p.read_ticks),
            (unsigned long)(p.freed_card >> 20), (unsigned long)(p.freed_both >> 20),
            (unsigned long)(p.freed_ram >> 20), (unsigned long)p.reopened);
    }
#undef SD_MS
    lw = l;
    pw = p;
    list_bytes0 = list_bytes;
    list_writes0 = list_writes;
    list_ticks0 = list_ticks;
    pieces0 = pieces;
    piece_ticks0 = piece_ticks;
    for (uint32_t c = 0; c < O2N_CARDQ_NEARS; c++) {
        reads0[c] = reads[c];
        ticks0[c] = ticks[c];
    }
    t_last = now;
}

static void __attribute__((unused)) sup_wd_start(void)
{
    /* The supervisor's priority: the game's NPDM may refuse a higher one (run
       45's watchdog never ran at 0x10). */
    Result rc = threadCreate(&g_sup_wd, sup_wd_main, NULL, NULL, 0x4000, SUPERVISOR_PRIORITY, -2);
    if (R_SUCCEEDED(rc)) {
        rc = threadStart(&g_sup_wd);
    }
    if (R_FAILED(rc)) {
        O2N_ERR("watchdog: its thread could not start (0x%x)", rc);
    } else {
        O2N_INFO("watchdog: on (census of game threads every 30 s)");
    }
}

/* A status step, after the pass a thread waits for (o2n/commit.h oom_want). In
   EVT158, 160, 162, 166 and 167 the memory status took 4 to 22 s just when the
   game ran out of memory: it read unmapped pages, so it needed the exception
   slot that the waiting thread held, and that thread waited for the pass only
   this loop runs. It reads no such page any more (nvn_dk.c), and the waiting
   thread holds no slot with memory_oom_wait or memory_pack_card. */
#define SUP_STATUS(what, call)                                                                 \
    do {                                                                                       \
        if (__atomic_load_n(&g_o2n_commit.oom_want, __ATOMIC_ACQUIRE)) {                       \
            SUP_STEP("memory reclaim", o2n_reclaim_tick());                                    \
        }                                                                                      \
        SUP_STEP(what, call);                                                                  \
    } while (0)

/* Run watchdog, from the game thread's start. Log lines reach the card only
   when the supervisor writes them, so a stuck supervisor leaves no trace in
   the log. With Diagnostics, every 500 ms this thread writes one line to
   heartbeat.txt next to the log, through its own file handle and flushed:
   the uptime, the supervisor's rounds and step (g_o2n_step), the memory
   reclaim step (g_o2n_reclaim_step), the frames, free memory, each queue's
   newest list the GPU passed and, with gpu_marks, the last mark it
   passed. The file has 64 lines of 512 bytes, written in a
   ring (the newest has the largest uptime), so its size never changes. If
   no supervisor round ends for 5 s, or the GPU passes no sent list for 5 s
   (o2n_nvn_gpu_stall_ticks), it also writes the supervisor's and the
   graphics service thread's pc and lr there, then logs their call chains
   and the GPU's progress and channel error states (o2n_nvn_hang_report).
   If the GPU still passed nothing, or no supervisor round ended, after 15 s,
   it ends the game process. Without Diagnostics it only gives a supervisor
   starved by a background reclaim pass its priority back (looked at every
   100 ms). It runs above the supervisor's priority on any of the three
   cores. */
#define WD_LOOK_NS 100000000LL /* the starved supervisor check */
#define WD_LOOKS_A_TICK 5u      /* the rest every 500 ms */
const char *volatile g_o2n_step = "starting";
const char *volatile g_o2n_reclaim_step = "none";
static volatile uint64_t g_sup_rounds;
static Thread g_run_wd;
static int g_hb_fd = -1;
static uint32_t g_hb_n;
#define HB_LINES 64
#define HB_LEN 512

static void hb_line(const char *fmt, ...)
{
    if (g_hb_fd < 0) {
        return;
    }
    char rec[HB_LEN];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(rec, sizeof(rec), fmt, ap);
    va_end(ap);
    n = n < 0 ? 0 : n > HB_LEN - 1 ? HB_LEN - 1 : n;
    memset(rec + n, ' ', (size_t)(HB_LEN - n));
    rec[HB_LEN - 1] = '\n';
    lseek(g_hb_fd, (off_t)(g_hb_n++ % HB_LINES) * HB_LEN, SEEK_SET);
    write(g_hb_fd, rec, HB_LEN);
    fsync(g_hb_fd);
}

static void hb_open(void)
{
    char path[O2N_PATH_MAX];
    snprintf(path, sizeof(path), "%s/heartbeat.txt", o2n_log_dir());
    g_hb_fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0666);
    for (int i = 0; i < HB_LINES; i++) {
        hb_line("");
    }
    g_hb_n = 0;
    u64 t0 = armGetSystemTick();
    hb_line("heartbeat.txt: the newest line has the largest uptime");
    O2N_INFO("watchdog: %s: %s, one line written and flushed in %lu us", path,
             g_hb_fd >= 0 ? "open" : "not opened",
             (unsigned long)(armTicksToNs(armGetSystemTick() - t0) / 1000));
}

static void wd_chain(const char *who, Handle h, char *brief, size_t bsz)
{
    ThreadContext ctx;
    Result rc = svcSetThreadActivity(h, ThreadActivity_Paused);
    if (R_SUCCEEDED(rc)) {
        rc = svcGetThreadContext3(&ctx, h);
        if (R_SUCCEEDED(rc)) {
            char pc[48], lr[48];
            o2n_gate_describe(ctx.pc.x, pc, sizeof(pc));
            o2n_gate_describe(ctx.lr, lr, sizeof(lr));
            snprintf(brief, bsz, "pc %s lr %s", pc, lr);
            O2N_ERR("watchdog: %s: pc %s, lr %s, call chain:", who, pc, lr);
            o2n_gate_log_backtrace(O2N_LOG_ERROR, ctx.fp);
        }
        svcSetThreadActivity(h, ThreadActivity_Runnable);
    }
    if (R_FAILED(rc)) {
        snprintf(brief, bsz, "not readable (0x%x)", rc);
        O2N_ERR("watchdog: %s: its registers could not be read (0x%x)", who, rc);
    }
}

static void stall_probe_main(void *arg)
{
    (void)arg;
    o2n_nvn_stall_probe();
    o2n_logfile_pump();
}

static void run_wd_main(void *arg)
{
    (void)arg;
    bool diag = g_o2n_gfx.diagnostics;
    if (diag) {
        hb_open();
    }
    uint64_t seen = g_sup_rounds;
    uint32_t still = 0;   /* 500 ms ticks in a row without a supervisor round */
    uint32_t starved = 0; /* looks in a row of a background pass without CPU */
    uint32_t look = 0;
    u64 sup_cpu = 0;
    bool told = false, probed = false;
    uint32_t told_frame = 0;
    for (;;) {
        svcSleepThread(WD_LOOK_NS);
        if (__atomic_load_n(&g_o2n_stop.reason, __ATOMIC_ACQUIRE) != O2N_STOP_NONE) {
            return; /* the supervisor is ending the run */
        }
        /* A background reclaim pass puts the supervisor below every game
           thread, where busy game threads can starve it for many seconds
           and the game waits on it. With under 0.2 ms of CPU in each of two
           looks 100 ms apart it gets its priority back, and later passes
           keep it. The check is quick because below the game's threads the
           supervisor cannot pause threads that keep their cores (stall.c,
           relief_tick). */
        u64 cpu = 0;
        bool ran = R_FAILED(svcGetInfo(&cpu, InfoType_ThreadTickCount, envGetMainThreadHandle(),
                                       UINT64_MAX)) ||
                   cpu - sup_cpu >= armNsToTicks(200000);
        sup_cpu = cpu;
        starved = !ran && __atomic_load_n(&g_o2n_reclaim_low, __ATOMIC_ACQUIRE) == 1
                      ? starved + 1
                      : 0;
        uint32_t low = 1;
        if (starved >= 2 && __atomic_compare_exchange_n(&g_o2n_reclaim_low, &low, 2, false,
                                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            Result prc = svcSetThreadPriority(envGetMainThreadHandle(), SUPERVISOR_PRIORITY);
            O2N_ERR("watchdog: the supervisor got under 0.2 ms of CPU a look for %u ms below the "
                    "game's threads (a background reclaim pass); back to priority %d (0x%x), and "
                    "passes keep it",
                    starved * (unsigned)(WD_LOOK_NS / 1000000), SUPERVISOR_PRIORITY, prc);
        }
        if (++look % WD_LOOKS_A_TICK) {
            continue;
        }
        uint64_t r = g_sup_rounds;
        still = r == seen ? still + 1 : 0;
        seen = r;
        if (!diag) {
            continue;
        }
        uint32_t gpu = o2n_nvn_gpu_stall_ticks();
        if (g_hb_fd >= 0) {
            char gq[384];
            u64 used = 0, total = 0;
            svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
            svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
            o2n_nvn_gpu_brief(gq, sizeof(gq));
            hb_line("%lu ms: round %lu (%s; reclaim: %s), frame %u, %lu MiB free; %s",
                    (unsigned long)(armTicksToNs(armGetSystemTick()) / 1000000), (unsigned long)r,
                    g_o2n_step, g_o2n_reclaim_step,
                    __atomic_load_n(&g_o2n_gfx.frames, __ATOMIC_RELAXED),
                    (unsigned long)((total > used ? total - used : 0) >> 20), gq);
        }
        if (still < 10 && gpu < 10) {
            told = false;
            continue;
        }
        if (told) {
            /* A GPU that passed nothing for 15 s will not: the game process
               ends, so its channels close and the console may get back to
               the HOME menu without a forced reboot. The same for a
               supervisor that ended no round for 15 s with no frame
               presented since: nothing it does (stall reports, memory for
               the game) runs any more. */
            bool frozen = __atomic_load_n(&g_o2n_gfx.frames, __ATOMIC_RELAXED) == told_frame;
            if (gpu >= 30 || (still >= 30 && frozen)) {
                const char *who = gpu >= 30 ? "the GPU passed no sent list"
                                            : "the supervisor ended no round";
                char ch[96];
                o2n_nvn_channel_brief(ch, sizeof(ch));
                hb_line("stuck for 15 s (%s): channels %s; ending the game process", who, ch);
                O2N_ERR("watchdog: %s for 15 s (channels: %s); ending the game process", who,
                        ch);
                o2n_logfile_pump();
                svcSleepThread(1000000000LL);
                svcExitProcess();
            }
            continue;
        }
        told = true;
        told_frame = __atomic_load_n(&g_o2n_gfx.frames, __ATOMIC_RELAXED);
        hb_line("stuck: no supervisor round for %u ms (step: %s; reclaim: %s), no GPU progress "
                "for %u ms",
                still * 500, g_o2n_step, g_o2n_reclaim_step, gpu * 500);
        O2N_ERR("watchdog: the supervisor ended no round for %u ms (step: %s); the GPU passed no "
                "sent list for %u ms",
                still * 500, g_o2n_step, gpu * 500);
        char sup[112] = "", svc[112] = "";
        wd_chain("the supervisor (the launcher's main thread)", envGetMainThreadHandle(), sup,
                 sizeof(sup));
        Handle sv = o2n_gfx_service_handle();
        if (sv) {
            wd_chain("the graphics service thread", sv, svc, sizeof(svc));
        }
        hb_line("stuck: supervisor %s; graphics service thread %s", sup, svc);
        char ch[96];
        o2n_nvn_channel_brief(ch, sizeof(ch));
        hb_line("stuck: GPU channel errors (1 page fault, 2 method error, 4 timeout; notification "
                "8 idle timeout, 31 MMU fault, 32 PBDMA error): %s",
                ch);
        o2n_nvn_hang_report();
        o2n_logfile_pump();
        if (gpu >= 10 && !probed) {
            /* On a thread of its own: a deko3d error there must not stop
               this one, which ends the game after 15 s. */
            static Thread probe;
            s32 prio = SUPERVISOR_PRIORITY;
            probed = true;
            svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
            Result rc = threadCreate(&probe, stall_probe_main, NULL, NULL, 0x8000, prio, -2);
            if (R_SUCCEEDED(rc)) {
                svcSetThreadCoreMask(probe.handle, -3, 0x7); /* any core, as this thread */
                rc = threadStart(&probe);
            }
            if (R_FAILED(rc)) {
                O2N_ERR("watchdog: the stall probe's thread did not start (0x%x)", rc);
            }
        }
    }
}

static void run_wd_start(void)
{
    /* Above the supervisor if the title's priority range allows it. */
    int prio = SUPERVISOR_PRIORITY - 4;
    Result rc = threadCreate(&g_run_wd, run_wd_main, NULL, NULL, 0x4000, prio, -2);
    if (R_FAILED(rc)) {
        prio = SUPERVISOR_PRIORITY;
        rc = threadCreate(&g_run_wd, run_wd_main, NULL, NULL, 0x4000, prio, -2);
    }
    if (R_FAILED(rc)) {
        O2N_ERR("watchdog: not started (0x%x)", rc);
        return;
    }
    Result mrc = svcSetThreadCoreMask(g_run_wd.handle, -3, 0x7); /* any core; ideal kept */
    threadStart(&g_run_wd);
    o2n_gate_note_own_thread("watchdog", g_run_wd.handle);
    O2N_INFO("watchdog: started at priority %d, core mask 0x7 (0x%x); %s", prio, mrc,
             g_o2n_gfx.diagnostics ? "heartbeat.txt every 500 ms" : "no heartbeat.txt");
}

/* Set at the lazy memory's start with the fork's memory paths on (Zelda):
   the game uses every one of the process's 96 threads (EVT47: a watchdog
   thread of the runtime's own left the video decoder's worker none), so
   the run watchdog, the stall relief thread and the critical-section fault
   helpers are not started. */
static bool g_no_new_threads;

/* With memory_wait_wake: how long the supervisor sleeps while a game thread
   waits for memory but the next pass for it must wait (o2n_reclaim_oom_ready). */
#define SUPERVISE_OOM_NS 2000000ull

/* While a thread waits for memory the supervisor comes round every 5 ms
   (O2N_COMMIT_OOM_WAIT_NS), and each round wrote the log and flushed it to
   the card. EVT210's three log writes of 1 to 2.6 s (frames 922, 1220 and
   1579) all fell in such times, inside its "a map found no memory" spans,
   with the card busy reading and writing packed memory; the supervisor ran
   no reclaim pass for the waiting threads meanwhile. Then the log is
   written once every SUP_LOG_OOM_NS, or at once with SUP_LOG_OOM_LINES lines
   waiting (the ring holds 8192); otherwise every round, as before. The stop
   path and the watchdogs write it as before. */
#define SUP_LOG_OOM_NS 500000000ull
#define SUP_LOG_OOM_LINES 2048u
static uint64_t g_sup_log_put_off;

/* The log, by its rule (o2n/logflush.h: every log_write_ms, an fsync every
   log_sync_ms), then the shader lists the graphics service thread handed over:
   with the log's writes, or before their rings fill. */
static void sup_log_write(void)
{
    o2n_nvn_lists_write(o2n_logfile_tick());
}

/* Everything written and flushed now (the stop). */
static void sup_log_flush(void)
{
    o2n_logfile_pump();
    o2n_nvn_lists_write(true);
}

static bool sup_log_due(void)
{
    static u64 last;
    const u64 now = armGetSystemTick();
    if (__atomic_load_n(&g_o2n_commit.oom_want, __ATOMIC_ACQUIRE) && last &&
        armTicksToNs(now - last) < SUP_LOG_OOM_NS && o2n_log_backlog() < SUP_LOG_OOM_LINES) {
        g_sup_log_put_off++;
        return false;
    }
    last = now;
    return true;
}

static void supervise(Handle game_thread)
{
    svcSetThreadPriority(CUR_THREAD_HANDLE, SUPERVISOR_PRIORITY);
    o2n_gate_note_own_thread("supervisor", envGetMainThreadHandle());
    if (g_no_new_threads) {
        /* The supervisor's own census (sup_census) stands in for the run
           watchdog; a background reclaim pass lowers the supervisor with no
           watchdog to give its priority back, as in the fork's runs. */
        O2N_INFO("watchdog: not started, nor the stall relief thread: the fork's memory paths "
                 "are on, and the runtime adds no thread to a game that uses all 96 (EVT47)");
    } else {
        run_wd_start();
        /* Above the supervisor, as the run watchdog: the relief must not
           wait for a reclaim pass or a stall report. */
        o2n_stall_relief_start(SUPERVISOR_PRIORITY - 2);
    }
    /* Applications cannot create kernel events (pm's EventCountMax is 0), so
       the stop reason is polled; the stopping thread parks, so 100 ms of
       latency costs nothing. */
    bool main_alive = true;
    u64 last = armGetSystemTick();
    for (;;) {
        __atomic_add_fetch(&g_sup_beat, 1, __ATOMIC_RELEASE);
        __atomic_store_n(&g_sup_step_t0, armGetSystemTick(), __ATOMIC_RELAXED);
        g_sup_step = "wait";
        if (__atomic_load_n(&g_o2n_stop.reason, __ATOMIC_ACQUIRE) != O2N_STOP_NONE) {
            o2n_nvn_clocks_focus(3); /* the clocks back before the end */
            break;
        }
        o2n_nvn_clocks_keep();
        /* A thread still waits for memory: no long rest before the next pass. */
        uint64_t wait = __atomic_load_n(&g_o2n_commit.oom_want, __ATOMIC_ACQUIRE)
                            ? O2N_COMMIT_OOM_WAIT_NS
                            : o2n_stall_wait_ns();
        if (!o2n_commit_oom_wake()) {
            if (main_alive) {
                s32 idx = -1;
                if (R_SUCCEEDED(svcWaitSynchronization(&idx, &game_thread, 1, (s64)wait))) {
                    O2N_INFO("game main thread exited; other game threads keep running");
                    main_alive = false;
                }
            } else {
                svcSleepThread((s64)wait);
            }
        } else {
            /* memory_wait_wake: the supervisor sleeps on oom_want, which a
               game thread whose map failed for want of memory sets and
               signals (o2n/commit.h), so that thread gets its reclaim pass
               at once, not at the next 100 ms round. It runs on the game
               main thread's core, so it does not wake in between. While the
               next pass for a waiting thread must wait
               (o2n_reclaim_oom_ready), it sleeps in slices of
               SUPERVISE_OOM_NS. The main thread's end is looked at once a
               round. */
            if (main_alive) {
                s32 idx = -1;
                if (R_SUCCEEDED(svcWaitSynchronization(&idx, &game_thread, 1, 0))) {
                    O2N_INFO("game main thread exited; other game threads keep running");
                    main_alive = false;
                }
            }
            const u64 w0 = armGetSystemTick();
            for (;;) {
                uint64_t el = armTicksToNs(armGetSystemTick() - w0);
                if (el >= wait ||
                    __atomic_load_n(&g_o2n_stop.reason, __ATOMIC_ACQUIRE) != O2N_STOP_NONE) {
                    break;
                }
                uint64_t left = wait - el;
                if (__atomic_load_n(&g_o2n_commit.oom_want, __ATOMIC_ACQUIRE)) {
                    if (o2n_reclaim_oom_ready()) {
                        break;
                    }
                    svcSleepThread((s64)(left < SUPERVISE_OOM_NS ? left : SUPERVISE_OOM_NS));
                } else {
                    /* Ends at the signal, at once if oom_want is set by now
                       (InvalidState), or after the rest of the round. */
                    svcWaitForAddress(&g_o2n_commit.oom_want, ArbitrationType_WaitIfEqual, 0,
                                      (s64)left);
                }
            }
        }
        g_sup_rounds++;
        SUP_STEP("mp", o2n_mp_supervisor_tick());
        SUP_STEP("memory reclaim", o2n_reclaim_tick());
        SUP_STEP("vdec", o2n_vdec_tick());
        SUP_STEP("frame gap check", o2n_stall_gap_tick());
        /* one write of a diagnostic file, if one is queued */
        SUP_STEP("diagnostic file", o2n_diagfile_tick());
        /* The charger, for the mode profiles (a psm call once a second). */
        SUP_STEP("charger", o2n_modeprof_charger_tick());
        SUP_STEP("menu choices", o2n_menu_save_tick());
        g_o2n_step = "status";
        if (armTicksToNs(armGetSystemTick() - last) >= STATUS_EVERY_NS) {
            last = armGetSystemTick();
            uint32_t keys;
            uint64_t calls, fails;
            o2n_ipc_stats(&keys, &calls, &fails);
            O2N_INFO("status: %lu svc calls, %lu ipc calls (%lu failed, %u distinct), %lu "
                     "threads created",
                     (unsigned long)g_o2n_gate_stats.svc_calls, (unsigned long)calls,
                     (unsigned long)fails, keys,
                     (unsigned long)g_o2n_gate_stats.threads_created);
            o2n_ipc_log_busiest();
            {
                static char last_census[512];
                char census[512];
                uint32_t open;
                o2n_ipc_session_census(census, sizeof(census), &open);
                if (strcmp(census, last_census) != 0) {
                    o2n_strlcpy(last_census, census, sizeof(last_census));
                    O2N_INFO("status: game sessions: %u open: %s", open, census);
                }
            }
            {
                static uint64_t last_fs;
                uint64_t fs_sent, fs_waited;
                uint32_t fs_longest;
                o2n_ipc_fs_stats(&fs_sent, &fs_waited, &fs_longest);
                if (fs_sent != last_fs) {
                    last_fs = fs_sent;
                    O2N_INFO("status: game fsp-srv: %lu requests on its one session, %lu sent "
                             "while another was in flight (longest of those %u us since the "
                             "last line)",
                             (unsigned long)fs_sent, (unsigned long)fs_waited, fs_longest);
                }
            }
            {
                static uint64_t last_reads, last_bytes, last_ticks;
                uint64_t reads, bytes, ticks = o2n_romfs_io_ticks();
                o2n_romfs_io_stats(&reads, &bytes);
                uint64_t longest = o2n_romfs_io_take_max();
                if (reads != last_reads) {
                    uint32_t fread, ftotal;
                    o2n_romfs_io_files(&fread, &ftotal);
                    O2N_INFO("romfs: %lu reads, %lu KiB since the last status line (%lu KiB "
                             "each on average) in %lu ms, the longest %lu ms; %u of %u files "
                             "read so far",
                             (unsigned long)(reads - last_reads),
                             (unsigned long)((bytes - last_bytes) >> 10),
                             (unsigned long)(((bytes - last_bytes) >> 10) / (reads - last_reads)),
                             (unsigned long)(armTicksToNs(ticks - last_ticks) / 1000000ull),
                             (unsigned long)(armTicksToNs(longest) / 1000000ull), fread, ftotal);
                }
                last_reads = reads;
                last_bytes = bytes;
                last_ticks = ticks;
            }
            {
                static uint64_t told_off;
                if (g_sup_log_put_off != told_off) {
                    told_off = g_sup_log_put_off;
                    O2N_INFO("supervisor: %lu rounds so far wrote no log while a thread waited "
                             "for memory (the log goes out every %lu ms then)",
                             (unsigned long)told_off,
                             (unsigned long)(SUP_LOG_OOM_NS / 1000000ull));
                }
            }
            SUP_STATUS("commit status", o2n_commit_log_status(false));
            SUP_STATUS("phys status", o2n_gate_phys_status(false));
            SUP_STATUS("reclaim status", o2n_reclaim_log_status(false));
            SUP_STATUS("zram status", o2n_zram_log_status(false));
            SUP_STATUS("memory status", o2n_nvn_mem_status(false));
            SUP_STATUS("package status",
                       o2n_nvn_pkg_status(false, o2n_commit_safe_reads() ? o2n_safe_copy : NULL));
            SUP_STATUS("stall check", o2n_stall_tick());
            SUP_STATUS("thread census", sup_census());
            SUP_STATUS("sd status", sd_status(false));
            /* In case the game's start-up cleared module BSS after boot set
               the flag. */
            if (g_vib_flag && !*(volatile uint8_t *)(uintptr_t)g_vib_flag) {
                *(volatile uint8_t *)(uintptr_t)g_vib_flag = 1;
                static bool told;
                if (!told) {
                    told = true;
                    O2N_INFO("vibration: the Nx compatible flag was cleared after boot; set "
                             "again");
                }
            }
        }
        if (sup_log_due()) {
            SUP_STEP("log write", sup_log_write());
        }
        g_o2n_step = "waiting";
    }

    /* Let the stopping thread finish its log lines. */
    svcSleepThread(50000000ULL);
    /* The GPU channels, and the log written, every 100 ms for 2 s: EVT102's
       game stopped in its own GPU error handler, and nothing logged after
       the stop reached the file (the final report below never finished),
       so neither did a failed channel the graphics service would have
       found at its next submit. */
    extern void o2n_nvn_gpu_stop_report(bool last);
    for (int k = 0; k < 20; k++) {
        o2n_nvn_gpu_stop_report(k == 19);
        sup_log_flush();
        svcSleepThread(100000000ULL);
    }
    o2n_diagfile_finish(3000000000ULL);
    const O2nStopInfo *s = &g_o2n_stop;
    int reason = __atomic_load_n(&s->reason, __ATOMIC_ACQUIRE);
    char site[48];
    o2n_gate_describe(s->site, site, sizeof(site));
    const char *rname = reason >= 0 && reason < (int)O2N_ARRAY_SIZE(k_stop_names)
                            ? k_stop_names[reason]
                            : "?";
    O2N_INFO("game stopped: %s%s%s (code 0x%lx, 0x%lx, 0x%lx) at %s on thread %lu", rname,
             s->what[0] ? ": " : "", s->what, (unsigned long)s->code, (unsigned long)s->arg0,
             (unsigned long)s->arg1, site, (unsigned long)s->thread_id);
    o2n_nvn_stop_gpu_report();

    O2N_INFO("svc counts:");
    char line[200];
    size_t len = 0;
    for (unsigned n = 0; n < 0x100; n++) {
        uint64_t c = g_o2n_gate_stats.svc_by_num[n];
        if (!c) {
            continue;
        }
        len += (size_t)o2n_snprintf(line + len, sizeof(line) - len, " %02x:%lu", n,
                                    (unsigned long)c);
        if (len > 150) {
            O2N_INFO("%s", line);
            len = 0;
        }
    }
    if (len) {
        O2N_INFO("%s", line);
    }
    uint32_t keys;
    uint64_t calls, fails;
    o2n_ipc_stats(&keys, &calls, &fails);
    O2N_INFO("ipc: %lu calls, %lu failed, %u distinct commands", (unsigned long)calls,
             (unsigned long)fails, keys);
    {
        uint64_t fs_sent, fs_waited;
        uint32_t fs_longest;
        o2n_ipc_fs_stats(&fs_sent, &fs_waited, &fs_longest);
        O2N_INFO("ipc: game fsp-srv: %lu requests on its one session, %lu sent while another "
                 "was in flight",
                 (unsigned long)fs_sent, (unsigned long)fs_waited);
    }
    o2n_commit_log_status(true);
    o2n_gate_phys_status(true);
    o2n_stall_final();
    o2n_reclaim_log_status(true);
    o2n_zram_log_status(true);
    o2n_nvn_mem_status(true);
    o2n_nvn_pkg_status(true, o2n_commit_safe_reads() ? o2n_safe_copy : NULL);
    sd_status(true);
    o2n_logfile_pump();

    char summary[300], mem[64] = "";
    if (g_o2n_gate.lazy) {
        snprintf(mem, sizeof(mem), " Lazy memory: %lu MiB mapped.",
                 (unsigned long)(o2n_commit_bytes(&g_o2n_commit) >> 20));
    }
    snprintf(summary, sizeof(summary),
             "Game ran and stopped: %s%s%s at %s (code 0x%lx, 0x%lx). %lu SVCs, %lu IPC calls.%s",
             rname, s->what[0] ? " " : "", s->what, site, (unsigned long)s->code,
             (unsigned long)s->arg0,
             (unsigned long)g_o2n_gate_stats.svc_calls, (unsigned long)calls, mem);
    o2n_summary_write(summary);
    O2N_INFO("report written");
    leave();
}

/* The performance profile (the settings' performance_profile, the game's
   Performance profile row; its default from game.ini's
   performance_profile): the apm performance configuration asked for in
   handheld mode (PerformanceMode 0), one of o2n_perf_profiles. The
   console's own for handheld mode is 0x20003 (GPU 307.2 MHz).
   Only handheld mode is set; docked mode keeps the system's choice. A clock
   tool such as sys-clk still overrides it. When apm refuses the
   configuration, or reads back another, the runtime asks for 0x92220008
   (CPU 1020, GPU 460.8, memory 1331.2 MHz) instead: the fastest one the
   Switch 1 SDK's nn::oe::SetPerformanceConfiguration takes (it takes only
   0x10001, 0x20003, 0x20004 and 0x92220008). The "clocks at boot" line,
   read from clkrst right after this, shows the clocks in handheld mode.
   The apm sessions stay open for the whole run, in case the configuration
   ends when they close. */
#define PERF_FALLBACK 0x92220008u

static const char *perf_name(u32 conf)
{
    int i = o2n_perf_profile_index(conf);
    return i >= 0                   ? o2n_perf_profiles[i].name
           : conf == PERF_FALLBACK ? "Cpu1020MhzGpu460MhzEmc1331Mhz"
                                   : "not one of the profiles";
}

static void perf_profile(const O2nConfig *cfg, const O2nGameInfo *gi)
{
    if (gi->perf_profile_bad_line) {
        O2N_ERR("%s line %u: performance_profile must be 0x%08x, 0x%08x, 0x%08x or 0x%08x; "
                "0x%08x is the default",
                O2N_GAME_INFO_NAME, gi->perf_profile_bad_line, o2n_perf_profiles[0].id,
                o2n_perf_profiles[1].id, o2n_perf_profiles[2].id, o2n_perf_profiles[3].id,
                gi->perf_profile);
    }
    u32 want = o2n_perf_profile_index(cfg->perf_profile) >= 0 ? cfg->perf_profile
                                                               : o2n_perf_profiles[0].id;
    Result rc = apmInitialize();
    if (R_FAILED(rc)) {
        O2N_ERR("clocks: apm failed (0x%x); handheld mode keeps the system's clocks", rc);
        return;
    }
    u32 was = 0, now = 0;
    Result grc = apmGetPerformanceConfiguration(ApmPerformanceMode_Normal, &was);
    rc = apmSetPerformanceConfiguration(ApmPerformanceMode_Normal, want);
    bool read =
        R_SUCCEEDED(rc) && R_SUCCEEDED(apmGetPerformanceConfiguration(ApmPerformanceMode_Normal, &now));
    if (R_FAILED(rc) || !read || now != want) {
        if (R_FAILED(rc)) {
            O2N_ERR("clocks: apm refused handheld configuration 0x%x (0x%x); asking for 0x%x "
                    "instead",
                    want, rc, PERF_FALLBACK);
        } else {
            O2N_ERR("clocks: apm took handheld configuration 0x%x but reads 0x%x%s; asking for "
                    "0x%x instead",
                    want, now, read ? "" : " (unread)", PERF_FALLBACK);
        }
        want = PERF_FALLBACK;
        rc   = apmSetPerformanceConfiguration(ApmPerformanceMode_Normal, want);
        if (R_FAILED(rc)) {
            O2N_ERR("clocks: apm refused handheld configuration 0x%x (0x%x); handheld mode "
                    "keeps the system's (0x%x)",
                    want, rc, was);
            return;
        }
        if (R_FAILED(apmGetPerformanceConfiguration(ApmPerformanceMode_Normal, &now))) {
            now = 0;
        }
    }
    O2N_INFO("clocks: handheld configuration 0x%x%s -> 0x%x (%s, performance_profile); docked "
             "mode keeps the system's; a clock tool still overrides it",
             was, R_SUCCEEDED(grc) ? "" : " (unread)", now, perf_name(want));
}

/* Album pictures made 1280x720 (ipc.c): scratch memory from the GPU arena,
   on the game thread that saves. After the reply the arena's free end goes
   back to the system. */
static void ipc_scratch_free(void *p)
{
    o2n_gpu_arena_free(p);
    o2n_gpu_arena_trim();
}

/* Milliseconds since the console started (the am message lines). */
static uint64_t uptime_ms(void)
{
    return armTicksToNs(armGetSystemTick()) / 1000000ull;
}

/* The game went to the background (HOME or another applet in front): the
   frames since the last frame pacing summary are summed up now, so a run
   ended from HOME still logs its last stretch. On the graphics service
   thread, and only when its mailbox is free. */
static void focus_changed(int focus)
{
    uint32_t op;
    o2n_nvn_clocks_focus(focus);
    if (focus != 3 || !o2n_gfx_service_handle() || o2n_gfx_busy(&op)) {
        if (focus == 2 || focus == 3) {
            o2n_logfile_request_sync();
        }
        return;
    }
    uint32_t rc = o2n_gfx_run(o2n_nvn_window_flush, NULL, 20000);
    if (rc) {
        O2N_INFO("frame pacing: no summary of the last frames (0x%x)", rc);
    }
    /* The supervisor's next round writes and flushes the log (o2n/logflush.h):
       a run that is closed from HOME keeps its last lines. */
    o2n_logfile_request_sync();
}

int o2n_boot(const O2nConfig *cfg, const O2nGameInfo *gi, const char *game,
             const O2nBootHooks *hooks, char *err, size_t errsz)
{
    char path[O2N_PATH_MAX + 32], log_path[O2N_PATH_MAX];
    uint32_t rc;
    memset(&g_b, 0, sizeof(g_b));
    err[0] = 0;
    /* The per-mode profile of the console's mode now (o2n/modeprof.h): the
       boot runs with those settings; base keeps the file's for the live
       switch (o2n_modeprof_init copies both). */
    static O2nConfig mode_cfg;
    __asm__ volatile("" : : "r"(g_cheat_room)); /* kept by the linker */
    /* The in-game menu's choices go over the file's. */
    static O2nConfig menu_cfg;
    menu_cfg = *cfg;
    o2n_menu_boot(gi, &menu_cfg, game);
    const O2nConfig *base_cfg = &menu_cfg;
    uint32_t boot_mode = o2n_modeprof_boot(base_cfg, &mode_cfg);
    cfg = &mode_cfg;
    if (!envIsNso()) {
        /* Under hbloader the heap and the NPDM belong to the host process. */
        snprintf(err, errsz, "the runtime needs the game's installed NSP (this is the NRO build)");
        return -1;
    }

    mkdir(O2N_SD_ROOT, 0777);
    mkdir(O2N_LOG_DIR, 0777);
    /* The game's own log folder; the shared one if it cannot be made. */
    o2n_log_set_dir(game);
    snprintf(log_path, sizeof(log_path), "%s/last.log", o2n_log_dir());
    /* log_level off: no last.log (the earlier logs stay as they are); the
       one-line summary for the settings app is still written. */
    if (cfg->log_level != O2N_LOG_OFF && !o2n_logfile_open(log_path)) {
        snprintf(err, errsz, "cannot create %s", log_path);
        return -1;
    }
    o2n_log_set_level(cfg->log_level);
    o2n_logfile_set_mirror(hooks ? hooks->print : NULL);
    log_header(cfg, game);
    o2n_modeprof_log_boot(base_cfg, boot_mode);
    o2n_logfile_pump();

    /* 1. Self-test. */
    if (o2n_selftest(err, errsz) != 0) {
        o2n_summary_write("Self-test failed; see last.log.");
        o2n_logfile_close();
        return -1;
    }
    if (cfg->boot_stop == O2N_STOP_SELFTEST) {
        o2n_summary_write("Self-test passed (boot_stop = selftest).");
        o2n_logfile_close();
        return 0;
    }

    /* 2. Dump and NPDM. */
    if (gi->patch_bad) {
        FAIL("%s line %u: %u patch line(s) are malformed or over the limit of %u", O2N_GAME_INFO_NAME,
             gi->patch_bad_line, gi->patch_bad, O2N_PATCH_MAX);
    }
    if (gi->option_bad_line) {
        FAIL("%s line %u: an option must be 'option = <name> on|off <label>' (name: letters, "
             "digits, '_', one ':' between a group and a value, under %u bytes; label under %u "
             "bytes; at most %u, each once; one member of a group on by default at most); a "
             "patch's @<name>, 'note = <name> <text>' (under %u bytes, once per option) and "
             "'upscale = <group>' (once) must name an option or group declared above",
             O2N_GAME_INFO_NAME, gi->option_bad_line, O2N_OPTION_NAME_MAX, O2N_OPTION_LABEL_MAX,
             O2N_OPTION_MAX, O2N_OPTION_NOTE_MAX);
    }
    if (gi->patch_count) {
        O2N_INFO("%u profile patch(es) in %s", gi->patch_count, O2N_GAME_INFO_NAME);
    }
    if (gi->code_bad_line) {
        FAIL("%s line %u: a code line must be 'code = cave+0x<offset> <word> ...' (0x<hex> or "
             "b:/bl:<module>+0x<offset>, at most %u words, inside the cave, each word once; at "
             "most %u branches in all)",
             O2N_GAME_INFO_NAME, gi->code_bad_line, O2N_CODE_LINE_WORDS, O2N_CODE_BRANCH_MAX);
    }
    {
        int clash = o2n_code_clash(&gi->code, gi->patch, gi->patch_count);
        if (clash >= 0) {
            FAIL("%s: patch cave+0x%x: a code line sets that word too", O2N_GAME_INFO_NAME,
                 gi->patch[clash].offset);
        }
    }
    if (gi->gone_line) {
        const char *why = "";
        const char *key = o2n_config_gone(gi->gone_key, &why);
        FAIL("%s line %u: %s is gone: %s; remove the line from the profile and upload it again",
             O2N_GAME_INFO_NAME, gi->gone_line, key, why);
    }
    if (gi->size_old_line) {
        FAIL("%s line %u: size lines are gone: render sizes are settings now (render, "
             "upscaling, dynamic, dynamic_floor); remove the size lines and their options "
             "from the profile and upload it again",
             O2N_GAME_INFO_NAME, gi->size_old_line);
    }
    if (gi->scene_bad_line) {
        FAIL("%s line %u: size_step must be '<width>x<height>' (1..512, once), scene_aim "
             "a percent (50..100, once) and scene_size "
             "'<module>+0x<offset> 0x<old word> 0x<new word> fixed|dyn|fps[f]|handheld.w|"
             "handheld.h|docked.w|docked.h[f][-<rank>/<ranks>] [note]' (a movz shifted by 0, "
             "or by 16 with f, or 0 for a data word; at most %u)",
             O2N_GAME_INFO_NAME, gi->scene_bad_line, O2N_SCENE_SITE_MAX);
    }
    for (uint32_t k = 0; k < gi->option_count; k++) {
        bool chosen;
        bool on = o2n_option_on(gi, cfg, k, &chosen);
        uint32_t n = 0;
        for (uint32_t i = 0; i < gi->patch_count; i++) {
            n += gi->patch[i].option == k + 1;
        }
        O2N_INFO("option %s: %s (%s), %u patch(es): %s", gi->option[k].name, on ? "on" : "off",
                 chosen ? "settings" : "default", n, gi->option[k].label);
    }
    if (gi->romfs_hide_bad_line) {
        FAIL("%s line %u: romfs_hide must be a path relative to the romfs folder ('dir/file', "
             "no leading or trailing '/', no '.' or '..'), under %u bytes, at most %u lines",
             O2N_GAME_INFO_NAME, gi->romfs_hide_bad_line, O2N_ROMFS_HIDE_LEN, O2N_ROMFS_HIDE_MAX);
    }
    if (gi->exefs_hide_bad_line) {
        FAIL("%s line %u: exefs_hide must name a module subsdk0..subsdk9, each once",
             O2N_GAME_INFO_NAME, gi->exefs_hide_bad_line);
    }
    if (gi->language_bad_line) {
        FAIL("%s line %u: language must be a language code such as en-US (letters, digits "
             "and '-', at most 7 bytes)",
             O2N_GAME_INFO_NAME, gi->language_bad_line);
    }
    if (gi->game_log_bad_line) {
        FAIL("%s line %u: game_log must be '<module>+0x<offset> 0x<first word> [note]' (at most "
             "%u lines)",
             O2N_GAME_INFO_NAME, gi->game_log_bad_line, O2N_GAME_LOG_MAX);
    }
    if (gi->heap_free_bad_line) {
        FAIL("%s line %u: heap_free must be off or '<module>+0x<offset> 0x<first word> [note]' "
             "in a module the game starts with (one line)",
             O2N_GAME_INFO_NAME, gi->heap_free_bad_line);
    }
    if (gi->probe_bad_line) {
        FAIL("%s line %u: probe must be '<module>+0x<offset> 0x<word there> [note]' (at most "
             "%u lines)",
             O2N_GAME_INFO_NAME, gi->probe_bad_line, O2N_PROBE_MAX);
    }
    if (gi->probe_if_bad_line) {
        FAIL("%s line %u: probe_if must be '<module>+0x<offset> <register><steps>[&0x<mask>] "
             "<== != >= <> 0x<value>' (at most %u lines)",
             O2N_GAME_INFO_NAME, gi->probe_if_bad_line, O2N_PROBE_MAX);
    }
    for (uint32_t i = 0; i < gi->probe_if_count; i++) {
        const O2nPeekCond *c = &gi->probe_if[i];
        bool found = false;
        for (uint32_t k = 0; k < gi->probe_count && !found; k++) {
            found = strcmp(gi->probe[k].module, c->at.module) == 0 &&
                    gi->probe[k].offset == c->at.offset;
        }
        if (!found) {
            FAIL("%s: probe_if %s+0x%x has no probe line at that place", O2N_GAME_INFO_NAME,
                 c->at.module, c->at.offset);
        }
    }
    if (gi->probe_values_bad_line) {
        FAIL("%s line %u: probe_values must be '<module>+0x<offset> <register><steps>' (at most "
             "%u lines)",
             O2N_GAME_INFO_NAME, gi->probe_values_bad_line, O2N_PROBE_MAX);
    }
    for (uint32_t i = 0; i < gi->probe_values_count; i++) {
        const O2nPeek *v = &gi->probe_values[i];
        bool found = false;
        for (uint32_t k = 0; k < gi->probe_count && !found; k++) {
            found = strcmp(gi->probe[k].module, v->module) == 0 && gi->probe[k].offset == v->offset;
        }
        if (!found) {
            FAIL("%s: probe_values %s+0x%x has no probe line at that place", O2N_GAME_INFO_NAME,
                 v->module, v->offset);
        }
    }
    if (gi->present_gate_bad_line) {
        FAIL("%s line %u: present_gate must be '<module>+0x<offset> 0x<word there> w<n> [note]' "
             "(one line)",
             O2N_GAME_INFO_NAME, gi->present_gate_bad_line);
    }
    if (gi->present_gate_keep_bad_line) {
        FAIL("%s line %u: present_gate_keep must list 16-digit compute shader keys (at most %u "
             "in all) and needs a present_gate line",
             O2N_GAME_INFO_NAME, gi->present_gate_keep_bad_line, O2N_PGATE_KEEP_MAX);
    }
    if (gi->frame_steps_bad_line) {
        FAIL("%s line %u: frame_steps must be '<module>+0x<offset> 0x<word there> x<n> [max<k>] "
             "[note]' with x0 to x15 and k 1 to %u (one line)",
             O2N_GAME_INFO_NAME, gi->frame_steps_bad_line, O2N_PGATE_KMAX);
    }
    if (gi->scene_gpu_time_bad_line) {
        FAIL("%s line %u: scene_gpu_time must be '<module>+0x<offset> 0x<word there> x<n> "
             "[over <p>/<n> under <p>/<n> hold <p>] [note]' with x0 to x15, under < hold < "
             "over (one line)",
             O2N_GAME_INFO_NAME, gi->scene_gpu_time_bad_line);
    }
    if (gi->cube_faces_bad_line) {
        FAIL("%s line %u: cube_faces must be '<module>+0x<offset> 0x<word there> w<a> w<b> w<c> "
             "x<d> [note]' (one line, w0 to w15 first), gpu_probe_every a number from 1 to %u, "
             "above 1 with a cube_faces line and, if wanted, 'alternate'",
             O2N_GAME_INFO_NAME, gi->cube_faces_bad_line, O2N_CUBE_EVERY_MAX);
    }
    /* The probe veneers: the probes, then the present gate, the scene GPU
       time hook, the environment map's (only when its faces are to wait:
       gpu_probe_every = 1 leaves the game's code alone) and the frame steps
       hook. */
    memcpy(g_probes, gi->probe, gi->probe_count * sizeof(g_probes[0]));
    g_probe_n = gi->probe_count;
    g_gate_slot = O2N_PROBE_SLOTS;
    g_load_slot = O2N_PROBE_SLOTS;
    g_cube_slot = O2N_PROBE_SLOTS;
    g_steps_slot = O2N_PROBE_SLOTS;
    if (gi->has_present_gate) {
        g_probes[g_probe_n] = gi->present_gate;
        g_gate_slot = g_probe_n++;
    }
    if (gi->has_scene_gpu_time) {
        g_probes[g_probe_n] = gi->scene_gpu_time;
        g_load_slot = g_probe_n++;
    }
    if (gi->has_cube_faces && gi->cube_every > 1) {
        g_probes[g_probe_n] = gi->cube_faces;
        g_cube_slot = g_probe_n++;
    }
    if (gi->has_frame_steps) {
        g_probes[g_probe_n] = gi->frame_steps;
        g_steps_slot = g_probe_n++;
    }
    if (gi->nvn_discard_bad_line) {
        FAIL("%s line %u: nvn_discard_pool must be a pool slot, 1 to 7",
             O2N_GAME_INFO_NAME, gi->nvn_discard_bad_line);
    }
    if (gi->texture_size_bad_line) {
        FAIL("%s line %u: texture_size must be full, 2048, 1024, 512, 256 or 128",
             O2N_GAME_INFO_NAME, gi->texture_size_bad_line);
    }
    if (gi->render_bad_line) {
        FAIL("%s line %u: render must be <width>x<height>, each 16 to 4096", O2N_GAME_INFO_NAME,
             gi->render_bad_line);
    }
    if (gi->dynamic_bad_line) {
        FAIL("%s line %u: dynamic must be on or off", O2N_GAME_INFO_NAME, gi->dynamic_bad_line);
    }
    if (gi->floor_bad_line) {
        FAIL("%s line %u: dynamic_floor must be <width>x<height>, each 16 to 4096",
             O2N_GAME_INFO_NAME, gi->floor_bad_line);
    }
    if (gi->max_aniso_bad_line) {
        FAIL("%s line %u: gpu_max_anisotropy must be 1, 2, 4, 8 or 16", O2N_GAME_INFO_NAME,
             gi->max_aniso_bad_line);
    }
    if (gi->scene_fxaa_bad_line) {
        FAIL("%s line %u: scene_fxaa must be one line, [@<option>] on, its option declared above",
             O2N_GAME_INFO_NAME, gi->scene_fxaa_bad_line);
    }
    if (gi->barrier_l2_bad_line) {
        FAIL("%s line %u: gpu_barrier_l2 must be on, off or alternate", O2N_GAME_INFO_NAME,
             gi->barrier_l2_bad_line);
    }
    if (gi->bind_cache_bad_line) {
        FAIL("%s line %u: gpu_bind_cache must be off, on or alternate", O2N_GAME_INFO_NAME,
             gi->bind_cache_bad_line);
    }
    if (gi->gs_fold_bad_line) {
        FAIL("%s line %u: gpu_gs_fold must be off, on or alternate", O2N_GAME_INFO_NAME,
             gi->gs_fold_bad_line);
    }
    if (gi->lock_spin_bad_line) {
        FAIL("%s line %u: lock_spin must be off, on or alternate", O2N_GAME_INFO_NAME,
             gi->lock_spin_bad_line);
    }
    if (gi->nvn_command_ask_bad_line) {
        FAIL("%s line %u: nvn_command_ask must be driver, remember, spill or alternate",
             O2N_GAME_INFO_NAME,
             gi->nvn_command_ask_bad_line);
    }
    if (gi->swapchain_images_bad_line) {
        FAIL("%s line %u: gpu_swapchain_images must be game, 2, 3 or 4", O2N_GAME_INFO_NAME,
             gi->swapchain_images_bad_line);
    }
    if (gi->present_pacing_bad_line) {
        FAIL("%s line %u: present_pacing must be off or on", O2N_GAME_INFO_NAME,
             gi->present_pacing_bad_line);
    }
    if (gi->nvn_command_min_bad_line) {
        FAIL("%s line %u: nvn_command_min must be 512, 1024, 2048, 4096, 8192 or 16384",
             O2N_GAME_INFO_NAME, gi->nvn_command_min_bad_line);
    }
    if (gi->clear_skip_bad_line) {
        FAIL("%s line %u: gpu_clear_skip must be on, off or alternate", O2N_GAME_INFO_NAME,
             gi->clear_skip_bad_line);
    }
    if (gi->async_submit_bad_line) {
        FAIL("%s line %u: gpu_async_submit must be on or off", O2N_GAME_INFO_NAME,
             gi->async_submit_bad_line);
    }
    if (gi->frame_ahead_bad_line) {
        FAIL("%s line %u: gpu_frame_ahead must be off, on or alternate", O2N_GAME_INFO_NAME,
             gi->frame_ahead_bad_line);
    }
    if (gi->sync_ahead_bad_line) {
        FAIL("%s line %u: gpu_sync_ahead must be off, on or alternate", O2N_GAME_INFO_NAME,
             gi->sync_ahead_bad_line);
    }
    if (gi->render_cond_bad_line) {
        FAIL("%s line %u: gpu_render_condition must be on, off or alternate",
             O2N_GAME_INFO_NAME, gi->render_cond_bad_line);
    }
    if (gi->tiled_cache_bad_line) {
        FAIL("%s line %u: gpu_tiled_cache must be off, on or alternate", O2N_GAME_INFO_NAME,
             gi->tiled_cache_bad_line);
    }
    if (gi->trails_bad_line) {
        FAIL("%s line %u: gpu_trails must be on, off or mesh", O2N_GAME_INFO_NAME,
             gi->trails_bad_line);
    }
    if (gi->compute_wait_bad_line) {
        FAIL("%s line %u: gpu_compute_wait must be off, on, alternate or draws", O2N_GAME_INFO_NAME,
             gi->compute_wait_bad_line);
    }
    if (gi->cond_wait_bad_line) {
        FAIL("%s line %u: gpu_cond_wait must be off, on, needed or stores", O2N_GAME_INFO_NAME,
             gi->cond_wait_bad_line);
    }
    if (gi->copy_sync_bad_line) {
        FAIL("%s line %u: gpu_copy_sync must be on or off", O2N_GAME_INFO_NAME,
             gi->copy_sync_bad_line);
    }
    if (gi->depth_equal_bad_line) {
        FAIL("%s line %u: gpu_depth_equal must be equal or lequal", O2N_GAME_INFO_NAME,
             gi->depth_equal_bad_line);
    }
    if (gi->backoff_bad_line) {
        FAIL("%s line %u: memory_backoff_ms must be 0 to 60000", O2N_GAME_INFO_NAME,
             gi->backoff_bad_line);
    }
    if (gi->headroom_bad_line) {
        FAIL("%s line %u: gpu_map_headroom_mib and gpu_map_small_headroom_mib must be 0 to 1024",
             O2N_GAME_INFO_NAME, gi->headroom_bad_line);
    }
    if (gi->buffer_headroom_bad_line) {
        FAIL("%s line %u: gpu_map_buffer_headroom_mib must be 0 to 1024", O2N_GAME_INFO_NAME,
             gi->buffer_headroom_bad_line);
    }
    if (gi->pool_share_bad_line) {
        FAIL("%s line %u: gpu_pool_share_kib must be 0 or a power of two from 128 to 4096",
             O2N_GAME_INFO_NAME, gi->pool_share_bad_line);
    }
    if (gi->reserve_bad_line) {
        FAIL("%s line %u: memory_reserve_mib must be 0 to 256", O2N_GAME_INFO_NAME,
             gi->reserve_bad_line);
    }
    if (gi->mesh_bad_line) {
        FAIL("%s line %u: gpu_mesh_task_args, gpu_mesh_indexed, gpu_mesh_cull and gpu_mesh_cond "
             "must be on or off",
             O2N_GAME_INFO_NAME, gi->mesh_bad_line);
    }
    if (gi->watch_bad_line) {
        FAIL("%s line %u: gpu_black_watch must be on or off, gpu_clear_known off, probe or on",
             O2N_GAME_INFO_NAME, gi->watch_bad_line);
    }
    if (gi->game_mode_bad_line) {
        FAIL("%s line %u: game_mode must be console or handheld", O2N_GAME_INFO_NAME,
             gi->game_mode_bad_line);
    }
    if (gi->queue_bad_line) {
        FAIL("%s line %u: gpu_fog_grid must be off, %u to %u or alternate, gpu_queue_times "
             "on or off, gpu_flow_half and gpu_fog_light_half off, on or quarter, "
             "gpu_fog_flat on or off, frame_generation on or off",
             O2N_GAME_INFO_NAME, gi->queue_bad_line, O2N_FOG_GRID_MIN, O2N_FOG_GRID_MAX);
    }
    if (gi->draw_timing_bad_line) {
        FAIL("%s line %u: gpu_draw_timing must be off or on", O2N_GAME_INFO_NAME,
             gi->draw_timing_bad_line);
    }
    if (gi->light_cap_bad_line) {
        FAIL("%s line %u: gpu_light_cap must be off, count, a number of lights from 1 to %u, or "
             "such a number and the word alternate",
             O2N_GAME_INFO_NAME, gi->light_cap_bad_line, O2N_LIGHT_CAP_MAX);
    }
    if (gi->data_invalidate_bad_line) {
        FAIL("%s line %u: gpu_data_invalidate must be off, on or alternate", O2N_GAME_INFO_NAME,
             gi->data_invalidate_bad_line);
    }
    if (gi->mesh_batch_bad_line) {
        FAIL("%s line %u: gpu_mesh_batch must be off, on or alternate, gpu_mesh_batch_tasks 16-digit "
             "shader keys (%u at most)",
             O2N_GAME_INFO_NAME, gi->mesh_batch_bad_line, O2N_MESH_BATCH_TASKS_MAX);
    }
    if (gi->mesh_batch_ind_bad_line) {
        FAIL("%s line %u: gpu_mesh_batch_ind must be off, on or alternate", O2N_GAME_INFO_NAME,
             gi->mesh_batch_ind_bad_line);
    }
    if (gi->mesh_cond_ind_bad_line) {
        FAIL("%s line %u: gpu_mesh_cond_ind must be off, on or alternate", O2N_GAME_INFO_NAME,
             gi->mesh_cond_ind_bad_line);
    }
    if (gi->mesh_empty_bad_line) {
        FAIL("%s line %u: gpu_mesh_empty_skip must be off, on or alternate", O2N_GAME_INFO_NAME,
             gi->mesh_empty_bad_line);
    }
    if (gi->tex_bind_bad_line) {
        FAIL("%s line %u: tex_bind_convert must be on or off", O2N_GAME_INFO_NAME,
             gi->tex_bind_bad_line);
    }
    if (gi->mesh_light_bad_line) {
        FAIL("%s line %u: gpu_mesh_light must be off, on or alternate", O2N_GAME_INFO_NAME,
             gi->mesh_light_bad_line);
    }
    if (gi->mesh_hidden_bad_line) {
        FAIL("%s line %u: gpu_mesh_hidden must be off, on or alternate, gpu_mesh_hidden_shaders "
             "16-digit shader keys (%u at most)",
             O2N_GAME_INFO_NAME, gi->mesh_hidden_bad_line, O2N_MESH_HIDDEN_MAX);
    }
    if (gi->cached_pools_bad_line) {
        FAIL("%s line %u: gpu_cached_pools must be uncached or cached", O2N_GAME_INFO_NAME,
             gi->cached_pools_bad_line);
    }
    if (gi->readback_cached_bad_line) {
        FAIL("%s line %u: gpu_readback_cached must be on or off", O2N_GAME_INFO_NAME,
             gi->readback_cached_bad_line);
    }
    if (gi->pool_parts_bad_line) {
        FAIL("%s line %u: gpu_pool_parts must be a size in MiB, 16 to 4096", O2N_GAME_INFO_NAME,
             gi->pool_parts_bad_line);
    }
    if (gi->memory_pack_bad_line) {
        FAIL("%s line %u: memory_pack must be on, off or own", O2N_GAME_INFO_NAME,
             gi->memory_pack_bad_line);
    }
    if (gi->memory_pack_steady_bad_line) {
        FAIL("%s line %u: memory_pack_steady must be MiB, 0 to 1024", O2N_GAME_INFO_NAME,
             gi->memory_pack_steady_bad_line);
    }
    if (gi->log_bad_line) {
        FAIL("%s line %u: log_write_ms must be ms, 0 to %u, log_sync_ms ms, 0 to %u",
             O2N_GAME_INFO_NAME, gi->log_bad_line, O2N_LOG_WRITE_MAX_MS, O2N_LOG_SYNC_MAX_MS);
    }
    o2n_logfile_set_rule(gi->log_write_ms, gi->log_sync_ms);
    if (gi->log_write_ms) {
        O2N_INFO("log file: written every %u ms or with %u KiB waiting, flushed (fsync) every %u "
                 "ms; at once at a stop, a crash or HOME (log_write_ms, log_sync_ms)",
                 gi->log_write_ms, O2N_LOG_HIGH_BYTES >> 10, gi->log_sync_ms);
    } else {
        O2N_INFO("log file: written and flushed every supervisor round (log_write_ms 0)");
    }
    if (gi->memory_warp_bad_line) {
        FAIL("%s line %u: memory_pack_card must be MiB, 0 or 64 to 1024, memory_pack_burst on, "
             "off, urgent or auto, memory_oom_wait seconds, 0 to 120, memory_pack_card_below MiB, 0 or 96 to 1024, "
             "memory_pack_keep MiB, 0 or 96 to 256, memory_pack_core3 on or off, "
             "memory_pack_card_piece_kib KiB, 0 or 64 to 2048 in steps of 64, "
             "memory_pack_card_layout log or scatter, memory_pack_card_read page or blob, "
             "memory_pack_card_readahead pages, 0 to 15, memory_pack_card_warm, memory_pack_card_gather, memory_pack_card_near, memory_pack_pools and memory_pack_parts on or off",
             O2N_GAME_INFO_NAME, gi->memory_warp_bad_line);
    }
    if (gi->memory_used_trim_bad_line) {
        FAIL("%s line %u: memory_used_trim_mib must be MiB, 0 to 64", O2N_GAME_INFO_NAME,
             gi->memory_used_trim_bad_line);
    }
    if (gi->memory_budget_bad_line) {
        FAIL("%s line %u: memory_game_budget_mib must be MiB, 0 or 512 to 16384",
             O2N_GAME_INFO_NAME, gi->memory_budget_bad_line);
    }
    if (gi->uncached_pools_bad_line) {
        FAIL("%s line %u: gpu_uncached_pools must be uncached or cached", O2N_GAME_INFO_NAME,
             gi->uncached_pools_bad_line);
    }
    if (gi->shader_swap_bad_line) {
        FAIL("%s line %u: shader_swap must be '[@<option>] <key> <key> [note]' (an option "
             "declared above, two different keys of 16 hex digits, at most %u lines)",
             O2N_GAME_INFO_NAME, gi->shader_swap_bad_line, O2N_SHADER_SWAP_MAX);
    }
    if (gi->shader_depth_off_bad_line) {
        FAIL("%s line %u: shader_depth_off must be '[@<option>] <key> [note]' (an option "
             "declared above, a key of 16 hex digits no line above names, at most %u lines)",
             O2N_GAME_INFO_NAME, gi->shader_depth_off_bad_line, O2N_SHADER_DEPTH_OFF_MAX);
    }
    if (gi->timestamps_bad_line) {
        FAIL("%s line %u: gpu_timestamps must be ns or raw", O2N_GAME_INFO_NAME,
             gi->timestamps_bad_line);
    }
    if (gi->dither_bad_line) {
        FAIL("%s line %u: gpu_ordered_dither must be keep or flat", O2N_GAME_INFO_NAME,
             gi->dither_bad_line);
    }
    if (gi->bisect_bad_line) {
        FAIL("%s line %u: gpu_bisect takes 16-digit shader keys (256 in all), gpu_bisect_ms a "
             "phase length of 100-60000 ms", O2N_GAME_INFO_NAME, gi->bisect_bad_line);
    }
    if (gi->marks_bad_line) {
        FAIL("%s line %u: gpu_marks must be on or off", O2N_GAME_INFO_NAME, gi->marks_bad_line);
    }
    if (gi->readback_bad_line) {
        FAIL("%s line %u: gpu_readback must be on or off", O2N_GAME_INFO_NAME,
             gi->readback_bad_line);
    }
    if (gi->copy_check_bad_line) {
        FAIL("%s line %u: gpu_copy_check must be on or off", O2N_GAME_INFO_NAME,
             gi->copy_check_bad_line);
    }
    if (gi->frame_wait_bad_line) {
        FAIL("%s line %u: gpu_frame_wait must be off, count or on", O2N_GAME_INFO_NAME,
             gi->frame_wait_bad_line);
    }
    if (gi->block_reuse_bad_line) {
        FAIL("%s line %u: gpu_block_reuse must be on or off", O2N_GAME_INFO_NAME,
             gi->block_reuse_bad_line);
    }
    if (gi->passthrough_test_bad_line) {
        FAIL("%s line %u: gpu_passthrough_test must be on or off", O2N_GAME_INFO_NAME,
             gi->passthrough_test_bad_line);
    }
    if (gi->zalias_probe_bad_line) {
        FAIL("%s line %u: zalias_probe must be on or off", O2N_GAME_INFO_NAME,
             gi->zalias_probe_bad_line);
    }
    if (gi->present_wait_bad_line) {
        FAIL("%s line %u: gpu_present_wait must be service or game", O2N_GAME_INFO_NAME,
             gi->present_wait_bad_line);
    }
    if (gi->fourth_core_bad_line) {
        FAIL("%s line %u: fourth_core must be off, on or service", O2N_GAME_INFO_NAME,
             gi->fourth_core_bad_line);
    }
    if (gi->serialize_bad_line) {
        FAIL("%s line %u: gpu_serialize must be off, lists, calls, queues, kick or own", O2N_GAME_INFO_NAME,
             gi->serialize_bad_line);
    }
    if (gi->zcull_bad_line) {
        FAIL("%s line %u: gpu_zcull must be on, off, all or main", O2N_GAME_INFO_NAME,
             gi->zcull_bad_line);
    }
    if (gi->target_barrier_bad_line) {
        FAIL("%s line %u: gpu_target_barrier must be on, off or alternate", O2N_GAME_INFO_NAME,
             gi->target_barrier_bad_line);
    }
    if (gi->skip_shadow_bad_line) {
        FAIL("%s line %u: gpu_skip_shadow must be off, on, or up to 4 sizes from 64 to 8192, each "
             "alone or with #1 to #16",
             O2N_GAME_INFO_NAME,
             gi->skip_shadow_bad_line);
    }
    if (gi->l2_wait_bad_line) {
        FAIL("%s line %u: gpu_l2_wait must be off, barriers or lists", O2N_GAME_INFO_NAME,
             gi->l2_wait_bad_line);
    }
    if (gi->list_split_bad_line) {
        FAIL("%s line %u: gpu_list_split must be on or off", O2N_GAME_INFO_NAME,
             gi->list_split_bad_line);
    }
    if (gi->dry_fence_bad_line) {
        FAIL("%s line %u: gpu_dry_fence must be on or off", O2N_GAME_INFO_NAME,
             gi->dry_fence_bad_line);
    }
    if (gi->replay_rare_bad_line) {
        FAIL("%s line %u: gpu_replay_rare must be on or off", O2N_GAME_INFO_NAME,
             gi->replay_rare_bad_line);
    }
    if (gi->kick_split_bad_line) {
        FAIL("%s line %u: gpu_kick_split must be on or off", O2N_GAME_INFO_NAME,
             gi->kick_split_bad_line);
    }
    if (gi->menu_bad_line) {
        FAIL("%s line %u: live is @<option> 0x<offset 804 to ffc> 0x<value>, quality is <name> and "
             "up to %u options of groups declared above it, mod is @<option> <pack>",
             O2N_GAME_INFO_NAME, gi->menu_bad_line, O2N_MENU_ROWS);
    }
    if (gi->skip_bad_line) {
        FAIL("%s line %u: gpu_skip takes [@<option>] then 16-digit shader keys (64 in all; the "
             "option declared above)",
             O2N_GAME_INFO_NAME, gi->skip_bad_line);
    }
    if (gi->every_bad_line) {
        FAIL("%s line %u: gpu_dispatch_every takes a number from 2 to 60, then one to 8 16-digit "
             "compute shader keys, at most 8 such lines",
             O2N_GAME_INFO_NAME, gi->every_bad_line);
    }
    if (gi->log_tex_bad_line) {
        FAIL("%s line %u: gpu_log_textures takes 1 to 8 16-digit vertex shader keys",
             O2N_GAME_INFO_NAME, gi->log_tex_bad_line);
    }
    if (gi->hold_bad_line) {
        FAIL("%s line %u: gpu_dispatch_hold takes a number from 2 to 60, then 16-digit compute "
             "shader keys, at most %u over lines of the same number",
             O2N_GAME_INFO_NAME, gi->hold_bad_line, O2N_HOLD_KEYS);
    }
    if (gi->hide_pieces_bad_line) {
        FAIL("%s line %u: gpu_hide_pieces takes off or a number of pixels from 1 to 999",
             O2N_GAME_INFO_NAME, gi->hide_pieces_bad_line);
    }
    if (gi->mesh_thin_bad_line) {
        FAIL("%s line %u: gpu_mesh_thin takes a number from 2 to 255, then 16-digit mesh shader "
             "keys (64 in all)",
             O2N_GAME_INFO_NAME, gi->mesh_thin_bad_line);
    }
    if (gi->stall_samples_bad_line) {
        FAIL("%s line %u: stall_samples must be two whole seconds, 5 <= first < second <= "
             "3600",
             O2N_GAME_INFO_NAME, gi->stall_samples_bad_line);
    }
    if (gi->caller_prio_bad_line) {
        FAIL("%s line %u: caller_priority must be current or own", O2N_GAME_INFO_NAME,
             gi->caller_prio_bad_line);
    }
    if (gi->spin_sleep_bad_line) {
        FAIL("%s line %u: spin_sleep must be on or off", O2N_GAME_INFO_NAME,
             gi->spin_sleep_bad_line);
    }
    if (gi->stall_dump_bad_line) {
        FAIL("%s line %u: stall_dump must be '<module>+0x<offset> x<19..28><steps>:0x<size>' "
             "(include/o2n/peek.h), at most %u lines",
             O2N_GAME_INFO_NAME, gi->stall_dump_bad_line, O2N_PEEK_MAX);
    }
    snprintf(path, sizeof(path), "%s/%s", O2N_GAMES_DIR, game);
    o2n_nvn_set_game_dir(path); /* the shader pack is read from here */
    if (o2n_dump_discover(path, &g_b.dump, err, errsz) != 0) {
        O2N_ERR("boot failed: %s", err);
        goto fail;
    }
    if (gi->exefs_hide_count) {
        uint32_t gone = o2n_dump_hide(&g_b.dump, gi->exefs_hide, gi->exefs_hide_count);
        for (uint32_t i = 0; i < gi->exefs_hide_count; i++) {
            O2N_INFO("exefs: %s left out (game.ini exefs_hide)", gi->exefs_hide[i]);
        }
        if (gone != gi->exefs_hide_count) {
            O2N_INFO("exefs: %u of the %u exefs_hide module(s) are not in this dump",
                     gi->exefs_hide_count - gone, gi->exefs_hide_count);
        }
    }
    O2N_INFO("exefs %s (version %u), romfs %s", g_b.dump.exefs, g_b.dump.exefs_version,
             g_b.dump.romfs[0] ? g_b.dump.romfs : "(none)");
    {
        size_t len;
        snprintf(path, sizeof(path), "%s/main.npdm", g_b.dump.exefs);
        uint8_t *data = read_file(path, &len, 0);
        if (!data) {
            FAIL("cannot read %s", path);
        }
        char perr[128];
        int prc = o2n_npdm_parse(data, len, &g_b.npdm, perr, sizeof(perr));
        free(data);
        if (prc != 0) {
            FAIL("main.npdm: %s", perr);
        }
    }
    const O2nNpdm *np = &g_b.npdm;
    O2N_INFO("npdm \"%s\" program %016lx: %s, %s-bit, address space %u, main thread prio %u core "
             "%u stack 0x%x, threads prio %u..%u cores %u..%u, system resource 0x%x",
             np->name, (unsigned long)np->program_id, np->switch2 ? "Switch 2" : "Switch 1",
             np->is_64bit ? "64" : "32", np->address_space, np->main_priority, np->main_core,
             np->main_stack_size, np->highest_priority, np->lowest_priority, np->min_core,
             np->max_core, np->system_resource);
    if (!np->is_64bit) {
        FAIL("32-bit programs are not supported");
    }

    /* 3. Module headers and layout. */
    for (uint32_t k = 0; k < g_b.dump.module_count; k++) {
        size_t len;
        snprintf(path, sizeof(path), "%s/%s", g_b.dump.exefs, g_b.dump.modules[k]);
        uint8_t *hdr = read_file(path, &len, O2N_NSO_HEADER_SIZE);
        if (!hdr) {
            FAIL("cannot read %s", path);
        }
        O2nNsoHeader h;
        char perr[128];
        int prc = o2n_nso_parse(hdr, O2N_NSO_HEADER_SIZE, len, &h, perr, sizeof(perr));
        free(hdr);
        if (prc != 0) {
            FAIL("%s: %s", g_b.dump.modules[k], perr);
        }
        o2n_layout_add(&g_b.lay, g_b.dump.modules[k], &h);
    }
    const O2nModuleLayout *last = &g_b.lay.mod[g_b.lay.count - 1];
    uint64_t modules_end = last->offset + last->size;
    o2n_gate_note_own_use();
    log_memory("before load");
    o2n_logfile_pump();

    /* 4. Load into the arena source. */
    g_b.extra = O2N_ALIGN_UP(modules_end, O2N_HEAP_ALIGN);
    rc = o2n_heap_set_extra(g_b.extra, &g_b.src);
    if (R_FAILED(rc)) {
        FAIL("heap for 0x%lx bytes of modules: 0x%x", (unsigned long)g_b.extra, rc);
    }
    g_b.heap = true;
    memset((void *)(uintptr_t)g_b.src, 0, modules_end);
    g_b.opt.scale_ticks = np->switch2;
    g_b.opt.gate_entry = (uint64_t)(uintptr_t)&o2n_svc_trampoline;
    g_b.opt.spin_entry = gi->spin_sleep ? (uint64_t)(uintptr_t)&o2n_spin_entry : 0;
    uint64_t patch_words = 0;
    /* The heap library's function (o2n/heapfree.h), by its code as the game
       has it: how many times it was found, and where last. */
    const bool look = gi->memory == O2N_MEMORY_LAZY && !gi->has_heap_free && !gi->heap_free_off;
    uint32_t frees = 0;
    O2nPatch free_at = {.note = "found by its code"};
    for (uint32_t m = 0; m < g_b.lay.count; m++) {
        O2nModuleLayout *ml = &g_b.lay.mod[m];
        size_t len;
        u64 t0 = armGetSystemTick();
        snprintf(path, sizeof(path), "%s/%s", g_b.dump.exefs, ml->name);
        uint8_t *file = read_file(path, &len, 0);
        if (!file) {
            FAIL("cannot read %s", path);
        }
        char perr[128];
        int lrc = o2n_nso_load(&ml->hdr, file, len, (uint8_t *)(uintptr_t)(g_b.src + ml->offset),
                               ml->size, perr, sizeof(perr));
        free(file);
        if (lrc != 0) {
            FAIL("%s: %s", ml->name, perr);
        }
        char bid[33];
        o2n_build_id_hex(ml->hdr.module_id, bid);
        O2nRewriteStats st;
        const uint32_t *text = (const uint32_t *)(uintptr_t)(g_b.src + ml->offset);
        o2n_rewrite_scan(text, ml->hdr.seg[0].size / 4, &g_b.opt, &st);
        uint64_t off = 0;
        const uint32_t n = look ? o2n_heap_free_find(text, ml->hdr.seg[0].size / 4, &off) : 0;
        if (n) {
            frees += n;
            o2n_snprintf(free_at.module, sizeof(free_at.module), "%s", ml->name);
            free_at.offset = (uint32_t)off;
            free_at.old_word = text[off / 4];
        }
        O2N_INFO("%-8s build %s at +0x%08lx size 0x%08lx: ret_pac %u nop %u rcpc %u lse %u svc "
                 "%u tick %u (read+load+scan %lu ms)",
                 ml->name, bid, (unsigned long)ml->offset, (unsigned long)ml->size,
                 st.sites[O2N_SITE_RET_PAC], st.sites[O2N_SITE_NOP], st.sites[O2N_SITE_RCPC],
                 st.sites[O2N_SITE_LSE], st.sites[O2N_SITE_SVC], st.sites[O2N_SITE_TICK],
                 (unsigned long)(armTicksToNs(armGetSystemTick() - t0) / 1000000));
        if (st.unsupported) {
            FAIL("%s: %u instruction(s) the rewriter cannot translate; first %08x at text+0x%x",
                 ml->name, st.unsupported, st.first_unsupported_insn, st.first_unsupported_off);
        }
        patch_words += st.patch_words;
        o2n_logfile_pump();
    }
    patch_words += o2n_hook_reserve_words(g_o2n_gfx_hook_count);
    patch_words += o2n_hook_reserve_words(g_o2n_movie_hook_count);
    patch_words += o2n_hook_reserve_words(g_o2n_vdec_hook_count);
    patch_words += o2n_hook_reserve_words(O2N_GAME_LOG_MAX);
    patch_words += o2n_probe_reserve_words(O2N_PROBE_SLOTS);
    patch_words += o2n_hook_reserve_words(1); /* memset (o2n/zerofill.h) */
    patch_words += o2n_hook_wrap_reserve_words(1); /* heap_free (o2n/heapfree.h) */
    patch_words += o2n_hook_reserve_words(1); /* StandardAllocator::Free (o2n/freedrop.h) */
    /* The profile's code cave (o2n/patch.h), for every patch of module
       "cave" whether its option is on or not, and 16-byte alignment. */
    const uint32_t cave_bytes = o2n_cave_need(&gi->code, gi->patch, gi->patch_count);
    if (cave_bytes > O2N_PATCH_CAVE_MAX) {
        FAIL("%s: the patches and code lines of module cave need 0x%x bytes; at most 0x%x",
             O2N_GAME_INFO_NAME, cave_bytes, O2N_PATCH_CAVE_MAX);
    }
    patch_words += cave_bytes ? cave_bytes / 4 + 4 : 0;
    o2n_layout_finish(&g_b.lay, patch_words);
    g_b.stack_size = O2N_ALIGN_UP(np->main_stack_size ? np->main_stack_size : 0x100000, 0x1000);
    g_b.stack_src = g_b.src + g_b.lay.total_size;
    uint64_t need = O2N_ALIGN_UP(g_b.lay.total_size + g_b.stack_size, O2N_HEAP_ALIGN);
    if (need > g_b.extra) {
        rc = o2n_heap_set_extra(need, NULL);
        if (R_FAILED(rc)) {
            FAIL("heap for patch area and stack (0x%lx bytes): 0x%x", (unsigned long)need, rc);
        }
        g_b.extra = need;
    }
    memset((void *)(uintptr_t)(g_b.src + modules_end), 0, need - modules_end);
    /* Video recording: its buffer is set aside here, at the end of the
       runtime's part of the heap, so the game's heap starts after it. The
       graphics service hands it to am on the game's own am session, after
       game entry (gfx_service.c record_start), when no cleanup() can shrink
       the heap over it any more. */
    if (cfg->video_capture) {
        uint64_t with = g_b.extra + O2N_VIDEO_CAPTURE_BYTES;
        rc = o2n_heap_set_extra(with, NULL);
        if (R_FAILED(rc)) {
            O2N_ERR("video_capture: no 0x%lx bytes for the recording buffer (0x%x); recording is "
                    "off",
                    (unsigned long)O2N_VIDEO_CAPTURE_BYTES, rc);
        } else {
            g_b.record = g_b.src + g_b.extra;
            g_b.extra = with;
            O2N_INFO("video_capture: 0x%lx bytes set aside for the recording buffer",
                     (unsigned long)O2N_VIDEO_CAPTURE_BYTES);
        }
    }
    O2N_INFO("arena 0x%lx bytes (patch area 0x%lx at +0x%lx), stack 0x%lx", (unsigned long)
             g_b.lay.total_size, (unsigned long)g_b.lay.patch_size,
             (unsigned long)g_b.lay.patch_offset, (unsigned long)g_b.stack_size);

    /* 5. Rewrite and map. */
    uint32_t self_rc;
    Handle self = o2n_loader_self(&self_rc);
    if (!self) {
        FAIL("own process handle: 0x%x", self_rc);
    }
    int movie_hooks = 0;
    int vdec_hooks = 0;
    {
        char rerr[160] = "";
        u64 t0 = armGetSystemTick();
        virtmemLock();
        g_b.dst = o2n_loader_find(g_b.lay.total_size, CODE_GUARD, 0, 0);
        int wrc = g_b.dst ? 0 : -1;
        O2nRewriteTarget t = {
            .patch = (uint32_t *)(uintptr_t)(g_b.src + g_b.lay.patch_offset),
            .patch_cap = (g_b.lay.patch_size - O2N_CAVE_DATA_BYTES) / 4,
            .patch_addr = g_b.dst + g_b.lay.patch_offset,
        };
        for (uint32_t m = 0; m < g_b.lay.count && wrc == 0; m++) {
            const O2nModuleLayout *ml = &g_b.lay.mod[m];
            t.text = (uint32_t *)(uintptr_t)(g_b.src + ml->offset);
            t.text_words = ml->hdr.seg[0].size / 4;
            t.text_addr = g_b.dst + ml->offset;
            O2nRewriteStats st;
            wrc = o2n_rewrite_apply(&t, &g_b.opt, &st, rerr, sizeof(rerr));
            if (wrc != 0) {
                char tmp[160];
                snprintf(tmp, sizeof(tmp), "%s: %s", ml->name, rerr);
                strcpy(rerr, tmp);
            }
        }
        /* The SDK functions the nn::nifm profile hook calls (s2only.c). */
        if (wrc == 0) {
            O2nS2Nifm nifm = {find_sym(O2N_S2_NIFM_GENERAL_SERVICE, false),
                              find_sym(O2N_S2_NIFM_CONVERT_V1, false)};
            o2n_s2_nifm_set_sdk(&nifm);
            o2n_gfx_set_attach_event(find_sym(O2N_SDK_ATTACH_EVENT, false));
        }
        /* Graphics hooks: after the rewrite, so they replace whatever it put
           at a function's first instruction. The graphics table's stops for
           nn::codec step aside when the runtime's decoder takes it over. */
        bool hooked[O2N_HOOK_TABLE_MAX] = {false};
        bool vdec_on = wrc == 0 && vdec_complete(false);
        for (uint32_t i = 0; i < g_o2n_gfx_hook_count && vdec_on; i++) {
            for (uint32_t j = 0; j < g_o2n_vdec_hook_count && !hooked[i]; j++) {
                hooked[i] = strcmp(g_o2n_gfx_hooks[i].name, g_o2n_vdec_hooks[j].name) == 0;
            }
        }
        for (uint32_t m = 0; m < g_b.lay.count && wrc == 0; m++) {
            const O2nModuleLayout *ml = &g_b.lay.mod[m];
            int n = o2n_hook_install((uint8_t *)(uintptr_t)(g_b.src + ml->offset), ml->size,
                                     &ml->hdr, g_b.dst + ml->offset, &t, g_o2n_gfx_hooks,
                                     g_o2n_gfx_hook_count, hooked, rerr, sizeof(rerr));
            if (n < 0) {
                char tmp[160];
                snprintf(tmp, sizeof(tmp), "%s: %s", ml->name, rerr);
                strcpy(rerr, tmp);
                wrc = -1;
            } else if (n > 0) {
                O2N_INFO("%-8s %d graphics hook(s) installed", ml->name, n);
            }
        }
        for (uint32_t i = 0; i < g_o2n_gfx_hook_count && wrc == 0; i++) {
            if (!hooked[i]) {
                O2N_INFO("graphics hook %s: no module defines it", g_o2n_gfx_hooks[i].name);
            }
        }
        /* The SDK's memset, for zero fills of lazy memory (o2n/zerofill.h):
           the sdk module's, else the first module's that defines it, when its
           first instruction is the cbz the hook takes over. */
        for (int pass = 0; pass < 2 && wrc == 0 && !g_o2n_zero_fill.body; pass++) {
            for (uint32_t m = 0; m < g_b.lay.count && !g_o2n_zero_fill.body; m++) {
                const O2nModuleLayout *ml = &g_b.lay.mod[m];
                if (pass == 0 && strcmp(ml->name, "sdk") != 0) {
                    continue;
                }
                uint8_t *img = (uint8_t *)(uintptr_t)(g_b.src + ml->offset);
                uint64_t off = o2n_hook_find(img, ml->size, &ml->hdr, "memset");
                if (!off) {
                    continue;
                }
                uint32_t first = o2n_rd32(img + off);
                if (!o2n_zero_fill_entry_ok(first)) {
                    O2N_INFO("%-8s memset begins with 0x%08x, not cbz x2: zero fills are not "
                             "hooked",
                             ml->name, first);
                    pass = 2;
                    break;
                }
                char why[96];
                if (!o2n_hook_install_at(img, ml->hdr.seg[0].size, g_b.dst + ml->offset, &t, off,
                                         0, (uint64_t)(uintptr_t)o2n_memset_entry, why,
                                         sizeof(why))) {
                    o2n_snprintf(rerr, sizeof(rerr), "%s memset: %s", ml->name, why);
                    wrc = -1;
                    break;
                }
                g_o2n_zero_fill.body = g_b.dst + ml->offset + off + 4;
                O2N_INFO("%-8s memset hooked for zero fills of lazy memory", ml->name);
            }
        }
        /* The SDK's StandardAllocator::Free, for large frees of lazy memory
           (o2n/freedrop.h): the sdk module's, when its first instruction is
           a hint and the module defines GetSizeOf too. heap_free = off leaves
           it out. */
        for (uint32_t m = 0; m < g_b.lay.count && wrc == 0 && !g_o2n_free_drop.body; m++) {
            const O2nModuleLayout *ml = &g_b.lay.mod[m];
            if (gi->heap_free_off || strcmp(ml->name, "sdk") != 0) {
                continue;
            }
            uint8_t *img = (uint8_t *)(uintptr_t)(g_b.src + ml->offset);
            uint64_t off = o2n_hook_find(img, ml->size, &ml->hdr,
                                         "_ZN2nn3mem17StandardAllocator4FreeEPv");
            uint64_t size_of = o2n_hook_find(img, ml->size, &ml->hdr,
                                             "_ZNK2nn3mem17StandardAllocator9GetSizeOfEPKv");
            if (!off || !size_of) {
                break;
            }
            uint32_t first = o2n_rd32(img + off);
            if (!o2n_free_drop_entry_ok(first)) {
                O2N_INFO("%-8s StandardAllocator::Free begins with 0x%08x, not a hint: large "
                         "frees are not hooked",
                         ml->name, first);
                break;
            }
            char why[96];
            if (!o2n_hook_install_at(img, ml->hdr.seg[0].size, g_b.dst + ml->offset, &t, off, 0,
                                     (uint64_t)(uintptr_t)o2n_free_entry, why, sizeof(why))) {
                O2N_ERR("%s StandardAllocator::Free: %s; large blocks the game frees stay mapped",
                        ml->name, why);
                break;
            }
            g_o2n_free_drop.size_of = g_b.dst + ml->offset + size_of;
            g_o2n_free_drop.body = g_b.dst + ml->offset + off + 4;
            O2N_INFO("%-8s StandardAllocator::Free hooked for large frees of lazy memory",
                     ml->name);
        }
        /* The movie decoder (movie.c): all or nothing. */
        if (wrc == 0) {
            movie_hooks = install_movie(&t, rerr, sizeof(rerr));
            wrc = movie_hooks < 0 ? -1 : 0;
        }
        /* The nn::codec video decoder (vdec.c): all or nothing. */
        if (wrc == 0) {
            vdec_hooks = vdec_on ? install_vdec(&t, rerr, sizeof(rerr)) : 0;
            if (!vdec_on) {
                vdec_complete(true);
            }
            wrc = vdec_hooks < 0 ? -1 : 0;
        }
        /* The game's own debug print (game.ini game_log, o2n/gamelog.h), its
           heaps' free (heap_free), then the probes: after the other hooks,
           checked against the code as rewritten. */
        for (uint32_t i = 0; i < gi->game_log_count && wrc == 0; i++) {
            const O2nPatch *g = &gi->game_log[i];
            if (o2n_patch_is_nro(g->module)) {
                continue; /* ldr:ro installs it when the module loads */
            }
            wrc = install_at_entry("game_log", g, i, (uint64_t)(uintptr_t)o2n_game_log_entry,
                                   false, gi, &t, rerr, sizeof(rerr));
            if (wrc == 0) {
                O2N_INFO("game_log %s+0x%x: the game's debug print goes to the log (%s)",
                         g->module, g->offset, g->note[0] ? g->note : "no note");
            }
        }
        if (gi->has_heap_free && wrc == 0) {
            wrc = install_heap_free(&gi->heap_free, &t, rerr, sizeof(rerr));
        } else if (look && wrc == 0) {
            char why[160];
            if (frees != 1) {
                O2N_INFO("heap_free: found the heap library's function %u times in the game's "
                         "code, not once; what the game's heaps free stays mapped",
                         frees);
            } else if (install_heap_free(&free_at, &t, why, sizeof(why)) != 0) {
                O2N_ERR("%s; what the game's heaps free stays mapped", why);
            }
        }
        for (uint32_t i = 0; i < g_probe_n && wrc == 0; i++) {
            const O2nPatch *g = &g_probes[i];
            if (o2n_patch_is_nro(g->module)) {
                continue;
            }
            const char *what = i == g_gate_slot    ? "present_gate"
                               : i == g_load_slot  ? "scene_gpu_time"
                               : i == g_cube_slot  ? "cube_faces"
                               : i == g_steps_slot ? "frame_steps"
                                                   : "probe";
            wrc = install_at_entry(what, g, i, (uint64_t)(uintptr_t)o2n_probe_entry, true, gi,
                                   &t, rerr, sizeof(rerr));
            if (wrc == 0) {
                O2N_INFO("%s %s+0x%x: installed (%s)", what, g->module, g->offset,
                         g->note[0] ? g->note : "no note");
            }
        }
        /* Vibration: the Switch 2 SDK sends Joy-Con 2 vibration commands (hid
           213 and 214) unless its "Nx compatible" mode is on, which only
           nn::hid::EnableVibrationNxCompatibleMode turns on; a Switch 1's hid
           has only the Nx commands (201, 206). The mode is one byte, set by
           the detail setter; it is set here in the image, before the game
           runs (the SDK's own call would go through the PLT, which the
           game's rtld resolves only at entry). */
        for (uint32_t m = 0; m < g_b.lay.count && wrc == 0; m++) {
            const O2nModuleLayout *ml = &g_b.lay.mod[m];
            uint8_t *img = (uint8_t *)(uintptr_t)(g_b.src + ml->offset);
            static const char k_vib[] = "_ZN2nn3hid6detail28SetVibrationNxCompatibleModeEb";
            if (!o2n_hook_find(img, ml->size, &ml->hdr, k_vib)) {
                continue;
            }
            uint64_t g = o2n_hook_setter_global(img, ml->size, ml->size, &ml->hdr, k_vib);
            if (g) {
                img[g] = 1;
                g_vib_flag = g_b.dst + ml->offset + g;
                O2N_INFO("%-8s vibration: Nx compatible mode on (flag at +0x%lx), so vibration "
                         "uses the Switch 1 hid commands",
                         ml->name, (unsigned long)g);
            } else {
                O2N_ERR("%-8s vibration: the Nx compatible mode setter has an unknown form; "
                        "vibration will send Switch 2 hid commands",
                        ml->name);
            }
        }
        /* The profile's code cave: fresh zero words at the end of what the
           patch area holds so far, 16-byte aligned. */
        uint32_t *cave = NULL;
        uint64_t cave_addr = 0;
        if (wrc == 0 && cave_bytes) {
            t.patch_used = O2N_ALIGN_UP(t.patch_used, 4);
            if (t.patch_used + cave_bytes / 4 > t.patch_cap) {
                o2n_snprintf(rerr, sizeof(rerr), "no room in the patch area for the cave (0x%x "
                             "bytes)", cave_bytes);
                wrc = -1;
            } else {
                cave = t.patch + t.patch_used;
                cave_addr = t.patch_addr + t.patch_used * 4;
                g_b.cave = cave_addr;
                g_b.cave_size = cave_bytes;
                memset(cave, 0, cave_bytes);
                O2N_INFO("patch cave: 0x%x bytes at patch+0x%lx", cave_bytes,
                         (unsigned long)(t.patch_used * 4));
                if (gi->code.count) {
                    O2N_INFO("patch cave: %u word(s) from code lines, %u branch(es)",
                             gi->code.count, gi->code.branch_count);
                }
                t.patch_used += cave_bytes / 4;
            }
        }
        /* The log reaches the card at each step from here to the game's
           entry, so a hang in boot shows where it stopped. */
        o2n_logfile_pump();
        /* Profile patches: last, so they are checked against the code as the
           game will run it. Those of an option set that is off are left out;
           the scene size words follow (o2n_patch_plan). */
        static O2nPatch use[O2N_PATCH_USE_MAX];
        O2nSceneChoice sc = {0};
        uint32_t ns = 0;
        o2n_scene_set_live_addr(o2n_nvn_live_addr());
        int nplan = wrc == 0 ? o2n_patch_plan(gi, cfg, &sc, use, O2N_PATCH_USE_MAX, &ns, rerr,
                                              sizeof(rerr))
                             : 0;
        uint32_t nuse = nplan > 0 ? (uint32_t)nplan : 0;
        /* Patch words a probe sits on are in the image already (install_at_entry). */
        nuse = drop_prewritten(use, nuse);
        /* Those of modules loaded at run time go to the ldr:ro service. */
        static O2nPatch nro_use[O2N_PATCH_USE_MAX];
        int nnro = nplan > 0 ? o2n_patch_split_nro(use, &nuse, nro_use, O2N_PATCH_USE_MAX) : 0;
        if (nnro > 0) {
            g_b.nro_patches = nro_use;
            g_b.nro_patch_count = (uint32_t)nnro;
            O2N_INFO("profile: %d patch word(s) wait for modules loaded at run time", nnro);
        }
        int code_clash = nplan > 0 ? o2n_code_clash(&gi->code, use, nuse) : -1;
        if (code_clash >= 0) {
            o2n_snprintf(rerr, sizeof(rerr), "cave+0x%x (%s): a code line sets that word too",
                         use[code_clash].offset, use[code_clash].note);
            nplan = -1;
        }
        if (nplan < 0) {
            wrc = -1;
        } else if (sc.on) {
            O2N_INFO("scene size: rendered at %ux%u, picture %ux%u (%s; the game's buffers "
                     "are made for the picture), %u site word(s)",
                     sc.rw, sc.rh, sc.pw, sc.ph,
                     gi->upscale_always ? "the game upscales its scene to it, the runtime "
                                          "stretches it"
                     : sc.upscaler      ? "upscaled by the game"
                                        : "stretched by the runtime",
                     (unsigned)ns);
            if (sc.dyn) {
                O2N_INFO("scene size: dynamic, aiming for %u fps, down to %ux%u; the game's "
                         "resolution controller may fill %u%% of each frame (scene_aim)",
                         sc.fps, sc.fw, sc.fh, (unsigned)sc.aim);
            } else if (!o2n_scene_dynamic(gi)) {
                O2N_INFO("scene size: fixed (the profile has no way to change it while the game "
                         "runs: no dyn site, no ranked size and no scene_gpu_time)");
            } else {
                O2N_INFO("scene size: fixed (dynamic resolution needs dynamic = on, an fps "
                         "limit and a floor below the render size)");
            }
        }
        /* Branch words, now that every module and the cave have addresses. */
        g_b.text = (BootText){cave_addr, cave_bytes};
        if (wrc == 0 &&
            o2n_patch_branches(use, nuse, boot_text, &g_b.text, rerr, sizeof(rerr)) < 0) {
            wrc = -1;
        }
        /* The code lines' words and branches, before the patches of the
           cave (which may not share a word with them). */
        if (wrc == 0 && cave &&
            o2n_code_place(&gi->code, cave, cave_bytes, boot_text, &g_b.text, rerr,
                           sizeof(rerr)) < 0) {
            wrc = -1;
        }
        /* O2N_CAVE_DATA_MAGIC words: adr to the data page (patch.h). */
        if (wrc == 0 && cave) {
            const uint64_t data = g_b.dst + g_b.lay.patch_offset + g_b.lay.patch_size -
                                  O2N_CAVE_DATA_BYTES;
            uint32_t adrs = 0;
            for (uint32_t i = 0; i < cave_bytes / 4; i++) {
                if ((cave[i] & 0xffffffe0u) != O2N_CAVE_DATA_MAGIC) {
                    continue;
                }
                /* adrp: the page is 4 KiB aligned, so its page address is
                   the address (the patch area can be past adr's 1 MiB). */
                const int64_t d = (int64_t)(data >> 12) - (int64_t)((cave_addr + i * 4ull) >> 12);
                if (d >= (1 << 20) || d < -(1 << 20)) {
                    o2n_snprintf(rerr, sizeof(rerr), "cave data page out of adrp reach");
                    wrc = -1;
                    break;
                }
                const uint32_t imm = (uint32_t)d & 0x1fffffu;
                cave[i] = 0x90000000u | ((imm & 3u) << 29) | ((imm >> 2) << 5) | (cave[i] & 31u);
                adrs++;
            }
            if (adrs) {
                O2N_INFO("patch cave: %u adrp(s) to its data page at 0x%lx", adrs,
                         (unsigned long)data);
            }
        }
        bool patched[O2N_PATCH_USE_MAX] = {false};
        if (wrc == 0 && cave &&
            o2n_patch_apply((uint8_t *)cave, cave_bytes, 0, 0, O2N_PATCH_CAVE, use, nuse, patched,
                            rerr, sizeof(rerr)) < 0) {
            wrc = -1;
        }
        for (uint32_t m = 0; m < g_b.lay.count && wrc == 0; m++) {
            const O2nModuleLayout *ml = &g_b.lay.mod[m];
            if (o2n_patch_apply((uint8_t *)(uintptr_t)(g_b.src + ml->offset), ml->hdr.seg[0].size,
                                ml->hdr.seg[1].mem_off, ml->hdr.seg[1].size, ml->name, use, nuse,
                                patched, rerr, sizeof(rerr)) < 0) {
                wrc = -1;
            }
        }
        for (uint32_t i = 0; i < nuse && wrc == 0; i++) {
            if (!patched[i]) {
                o2n_snprintf(rerr, sizeof(rerr), "patch %s+0x%x: the game has no module %s",
                             use[i].module, use[i].offset, use[i].module);
                wrc = -1;
            }
        }
        if (wrc == 0) {
            rc = svcMapProcessCodeMemory(self, g_b.dst, g_b.src, g_b.lay.total_size);
        }
        virtmemUnlock();
        if (!g_b.dst) {
            FAIL("no free code region for 0x%lx bytes", (unsigned long)g_b.lay.total_size);
        }
        if (wrc != 0) {
            FAIL("rewrite: %s", rerr);
        }
        O2N_INFO("rewrite done: %zu patch words used of %zu (rewrite+map %lu ms)", t.patch_used,
                 t.patch_cap, (unsigned long)(armTicksToNs(armGetSystemTick() - t0) / 1000000));
        o2n_logfile_pump();
        if (R_FAILED(rc)) {
            FAIL("MapProcessCodeMemory(0x%lx, 0x%lx bytes): 0x%x", (unsigned long)g_b.dst,
                 (unsigned long)g_b.lay.total_size, rc);
        }
        g_b.code_mapped = true;
    }
    /* Its worker thread: libnx's threadCreate takes virtmemLock, so after
       the block above. */
    if (movie_hooks > 0) {
        o2n_movie_start();
    }
    if (vdec_hooks > 0) {
        o2n_vdec_defer();
    }
    for (uint32_t m = 0; m < g_b.lay.count; m++) {
        const O2nModuleLayout *ml = &g_b.lay.mod[m];
        rc = o2n_loader_protect_module(g_b.dst + ml->offset, &ml->hdr, ml->size);
        if (R_FAILED(rc)) {
            FAIL("permissions for %s: 0x%x", ml->name, rc);
        }
        O2N_INFO("mapped %-8s at 0x%lx", ml->name, (unsigned long)(g_b.dst + ml->offset));
    }
    o2n_logfile_pump();
    rc = svcSetProcessMemoryPermission(self, g_b.dst + g_b.lay.patch_offset,
                                       g_b.lay.patch_size - O2N_CAVE_DATA_BYTES, Perm_Rx);
    if (R_FAILED(rc)) {
        FAIL("permissions for the patch area: 0x%x", rc);
    }
    {
        const uint64_t data =
            g_b.dst + g_b.lay.patch_offset + g_b.lay.patch_size - O2N_CAVE_DATA_BYTES;
        rc = svcSetProcessMemoryPermission(self, data, O2N_CAVE_DATA_BYTES, Perm_Rw);
        if (R_FAILED(rc)) {
            FAIL("permissions for the cave data page: 0x%x", rc);
        }
        extern volatile uint32_t *g_o2n_cave_data;
        g_o2n_cave_data = (volatile uint32_t *)(uintptr_t)data;
        o2n_menu_boot_words(gi, cfg, g_o2n_cave_data);
    }

    virtmemLock();
    g_b.stack_dst = (uint64_t)(uintptr_t)virtmemFindStack(g_b.stack_size, STACK_GUARD);
    rc = g_b.stack_dst ? svcMapMemory((void *)(uintptr_t)g_b.stack_dst,
                                      (void *)(uintptr_t)g_b.stack_src, g_b.stack_size)
                       : MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
    virtmemUnlock();
    if (R_FAILED(rc)) {
        FAIL("map game stack: 0x%x", rc);
    }
    g_b.stack_mapped = true;

    /* Gate. */
    o2n_gate_reset();
    o2n_ipc_reset();
    o2n_ro_setup(&g_b.opt);
    o2n_ro_set_patches(g_b.nro_patches, g_b.nro_patch_count, boot_text, &g_b.text);
    o2n_ro_set_entries(gi->game_log, gi->game_log_count, g_probes, g_probe_n);
    const char *lang_from = NULL;
    const char *lang = o2n_language(gi, cfg, &lang_from);
    o2n_ipc_set_language(lang, lang_from);
    o2n_ipc_set_readable(o2n_gate_readable);
    o2n_ipc_set_writable(o2n_gate_writable);
    o2n_ipc_set_scratch(o2n_gpu_arena_alloc, ipc_scratch_free);
    o2n_ipc_set_commit(o2n_gate_commit);
    o2n_ipc_set_clock(uptime_ms);
    o2n_ipc_set_focus_hook(focus_changed);
    o2n_ipc_set_console_mode((int)cfg->console_mode);
    if (cfg->console_mode == O2N_CONSOLE_HANDHELD || cfg->console_mode == O2N_CONSOLE_DOCKED) {
        O2N_INFO("settings: the game is told the console is %s at all times (console_mode)",
                 cfg->console_mode == O2N_CONSOLE_DOCKED ? "docked" : "handheld");
    }
    if (lang[0] && gi->language[0] && lang_from && strcmp(lang_from, O2N_SETTINGS_NAME) == 0) {
        O2N_INFO("%s: the game is told its language is %s (language; %s has %s)",
                 O2N_SETTINGS_NAME, lang, O2N_GAME_INFO_NAME, gi->language);
    } else if (lang[0]) {
        O2N_INFO("%s: the game is told its language is %s (language)", lang_from, lang);
    }
    o2n_stall_set_dumps(gi->stall_dump, gi->stall_dump_count);
    o2n_game_log_set_peeks(gi->stall_dump, gi->stall_dump_count);
    o2n_probe_set(g_probes, g_probe_n, gi->probe_if, gi->probe_if_count);
    o2n_probe_set_values(gi->probe_values, gi->probe_values_count);
    o2n_probe_set_gate(g_gate_slot, gi->present_gate_reg);
    o2n_probe_set_load(g_load_slot, gi->scene_gpu_time_reg);
    if (gi->has_cube_faces) {
        o2n_probe_set_cube(g_cube_slot, gi->cube_faces_reg, gi->cube_every);
        o2n_nvn_set_cube_alternate(gi->cube_alternate);
        if (gi->cube_every > 1) {
            O2N_INFO("%s: the environment map's faces are drawn in 1 frame of %u%s; whole maps "
                     "at once and the first two of a place as the game does (gpu_probe_every)",
                     O2N_GAME_INFO_NAME, gi->cube_every,
                     gi->cube_alternate ? ", in turns with every frame (alternate)" : "");
        } else {
            O2N_INFO("%s: the environment map's faces are drawn as the game does "
                     "(gpu_probe_every 1)",
                     O2N_GAME_INFO_NAME);
        }
    }
    o2n_probe_set_steps(g_steps_slot, gi->frame_steps_reg);
    if (gi->has_scene_gpu_time) {
        O2nSceneChoice dc;
        bool dyn = o2n_scene_choice(gi, cfg, &dc) && dc.dyn;
        O2nSceneGpuHold hold = {gi->scene_gpu_over, gi->scene_gpu_under, gi->scene_gpu_hold,
                                gi->scene_gpu_over_n, gi->scene_gpu_under_n};
        /* The budget is the rate the frames can be shown at: with the
           present gate 1 in k refreshes, k at least the limit's (fps_limit
           20 with max2 shows 30); while the game runs, the rate shown then
           if that is lower (nvn_dk.c sgt_fps_now). */
        uint32_t fps = dc.fps;
        if (dyn && gi->has_present_gate) {
            fps = 60u / o2n_pgate_k_min(dc.fps, gi->present_gate_kmax);
        } else if (dyn && gi->has_frame_steps) {
            fps = 60u / o2n_pgate_k_min(dc.fps, gi->frame_steps_kmax);
        }
        o2n_nvn_scene_gpu_time_setup(dyn ? fps : 0, dc.aim, &hold);
        O2N_INFO("%s: scene GPU time at %s+0x%x (x%u): %s; hold: %s", O2N_GAME_INFO_NAME,
                 gi->scene_gpu_time.module, gi->scene_gpu_time.offset, gi->scene_gpu_time_reg,
                 dyn ? "the game's resolution controller gets the GPU time of the shown frames"
                     : "left to the game (dynamic resolution is off)",
                 hold.over_n ? "after the frames the controller acts on" : "none");
    }
    if (o2n_scene_live(gi)) {
        /* The runtime's own resolution controller: the live scene size
           starts at the render size; with dynamic resolution the scene GPU
           time figure moves it (no hook: the controller is the runtime's). */
        O2nSceneChoice lc;
        bool dyn = o2n_scene_choice(gi, cfg, &lc) && lc.dyn;
        o2n_nvn_live_setup(lc.rw, lc.rh, lc.fw, lc.fh, gi->scene_step_w, gi->scene_step_h, dyn);
        if (dyn && !gi->has_scene_gpu_time) {
            uint32_t fps = lc.fps;
            if (gi->has_present_gate) {
                fps = 60u / o2n_pgate_k_min(lc.fps, gi->present_gate_kmax);
            } else if (gi->has_frame_steps) {
                fps = 60u / o2n_pgate_k_min(lc.fps, gi->frame_steps_kmax);
            }
            o2n_nvn_scene_gpu_time_setup(fps, lc.aim, NULL);
        }
        if (dyn) {
            O2N_INFO("%s: live scene size: from %ux%u down to %ux%u in %ux%u steps, by the "
                     "runtime from the GPU time of the shown frames (aiming for %u fps, %u%% of "
                     "each frame)",
                     O2N_GAME_INFO_NAME, lc.rw, lc.rh, lc.fw, lc.fh, gi->scene_step_w,
                     gi->scene_step_h, lc.fps, lc.aim);
        } else {
            O2N_INFO("%s: live scene size: %ux%u, fixed (dynamic resolution is off)",
                     O2N_GAME_INFO_NAME, lc.rw, lc.rh);
        }
    }
    if (gi->has_present_gate) {
        o2n_nvn_pgate_setup(cfg->fps_limit, gi->present_gate_kmax, gi->present_gate_keep,
                            gi->present_gate_keep_n);
        uint32_t kmax = o2n_pgate_k_max(gi->present_gate_kmax);
        uint32_t k = o2n_pgate_k_min(cfg->fps_limit, kmax);
        O2N_INFO("%s: present gate at %s+0x%x (w%u): the runtime picks the frames shown, 1 in "
                 "%u to 1 in %u (fps_limit %u)",
                 O2N_GAME_INFO_NAME, gi->present_gate.module, gi->present_gate.offset,
                 gi->present_gate_reg, k, kmax, cfg->fps_limit);
        if (gi->present_gate_keep_n) {
            O2N_INFO("%s: frames not shown run only copies, synchronisation, state and the %u "
                     "compute shader(s) of present_gate_keep",
                     O2N_GAME_INFO_NAME, gi->present_gate_keep_n);
        }
    }
    if (gi->has_frame_steps) {
        o2n_nvn_frame_steps_setup(cfg->fps_limit, gi->frame_steps_kmax);
        uint32_t kmax = o2n_pgate_k_max(gi->frame_steps_kmax);
        O2N_INFO("%s: frame steps at %s+0x%x (x%u): the runtime gives each such frame its steps "
                 "of the game, %u to %u, and holds it for %u refresh(es) (fps_limit %u)",
                 O2N_GAME_INFO_NAME, gi->frame_steps.module, gi->frame_steps.offset,
                 gi->frame_steps_reg, o2n_pgate_k_min(cfg->fps_limit, kmax), kmax,
                 o2n_pgate_k_min(cfg->fps_limit, kmax), cfg->fps_limit);
    }
    o2n_stall_set_samples(gi->stall_sample_s[0], gi->stall_sample_s[1]);
    o2n_nvn_set_discard_pool(gi->nvn_discard_pool);
    o2n_nvn_set_barrier_l2(gi->barrier_l2);
    o2n_nvn_set_bind_cache(gi->bind_cache);
    if (gi->bind_cache != O2N_BIND_CACHE_OFF) {
        O2N_INFO("%s: draws send only the graphics bindings that changed%s (gpu_bind_cache %s)",
                 O2N_GAME_INFO_NAME,
                 gi->bind_cache == O2N_BIND_CACHE_ON ? "" : ", in turns (alternate)",
                 gi->bind_cache == O2N_BIND_CACHE_ON ? "on" : "alternate");
    }
    o2n_nvn_set_gs_fold(gi->gs_fold);
    if (gi->gs_fold != O2N_GS_FOLD_OFF) {
        O2N_INFO("%s: draws through pass-through geometry shaders with a recipe go out once "
                 "per viewport with no geometry stage%s, once the GPU test shows the layer "
                 "register at work (gpu_gs_fold %s)",
                 O2N_GAME_INFO_NAME,
                 gi->gs_fold == O2N_GS_FOLD_ON ? "" : ", in turns (alternate)",
                 gi->gs_fold == O2N_GS_FOLD_ON ? "on" : "alternate");
    }
    g_o2n_lock_spin_mode = gi->lock_spin;
    g_o2n_lock_spin_on = gi->lock_spin == O2N_LOCK_SPIN_ON;
    if (gi->lock_spin != O2N_LOCK_SPIN_OFF) {
        O2N_INFO("%s: before the kernel's wait for a game lock, the call gate checks the lock "
                 "for %u us in case its owner frees it%s (lock_spin %s)",
                 O2N_GAME_INFO_NAME, O2N_LOCK_SPIN_NS / 1000u,
                 gi->lock_spin == O2N_LOCK_SPIN_ON ? "" : ", in turns (alternate)",
                 gi->lock_spin == O2N_LOCK_SPIN_ON ? "on" : "alternate");
    }
    if (!gi->spin_sleep) {
        O2N_INFO("%s: a game thread that only waits for a compare-and-swap never sleeps between "
                 "its tries (spin_sleep off)",
                 O2N_GAME_INFO_NAME);
    }
    g_o2n_nvn_cmd_remember = gi->nvn_command_ask == O2N_NVN_ASK_REMEMBER;
    if (g_o2n_nvn_cmd_remember) {
        O2N_INFO("%s: when the game sets up a command buffer again, its first ask for command "
                 "memory is for what the last round wrote, up to %u KiB (nvn_command_ask "
                 "remember)",
                 O2N_GAME_INFO_NAME, O2N_NVN_REMEMBER_MAX >> 10);
    }
    if (gi->swapchain_images) {
        o2n_nvn_set_swapchain_images(gi->swapchain_images);
        O2N_INFO("%s: gpu_swapchain_images: %u (screen images, whatever number of textures "
                 "the game's window has)",
                 O2N_GAME_INFO_NAME, gi->swapchain_images);
    }
    o2n_nvn_set_present_pacing(gi->present_pacing);
    if (gi->present_pacing) {
        O2N_INFO("%s: after each present the presenting thread sleeps while the present's wait "
                 "for a swapchain image allows it, so the next frame begins later "
                 "(present_pacing on)",
                 O2N_GAME_INFO_NAME);
    }
    if (gi->nvn_command_min && gi->nvn_command_min != O2N_NVN_CMD_MIN_DEFAULT) {
        o2n_nvn_set_command_min(gi->nvn_command_min);
        g_o2n_nvn_cmd_min = gi->nvn_command_min;
        O2N_INFO("%s: the device's least command memory is %u bytes, and the runtime asks the "
                 "game's command memory callback for at least that (nvn_command_min; the "
                 "Switch 2 driver's is %u)",
                 O2N_GAME_INFO_NAME, gi->nvn_command_min, O2N_NVN_CMD_MIN_DEFAULT);
    }
    g_o2n_nvn_cmd_spill_alt = gi->nvn_command_ask == O2N_NVN_ASK_ALTERNATE;
    g_o2n_nvn_cmd_spill = gi->nvn_command_ask == O2N_NVN_ASK_SPILL || g_o2n_nvn_cmd_spill_alt;
    if (g_o2n_nvn_cmd_spill) {
        o2n_gpu_arena_spill_hooks();
        O2N_INFO("%s: a command buffer the game finalized and set up again goes on in the "
                 "runtime's own memory when its command or control memory runs out, instead of "
                 "the game's memory callback%s (nvn_command_ask %s)",
                 O2N_GAME_INFO_NAME, g_o2n_nvn_cmd_spill_alt ? ", in turns" : "",
                 g_o2n_nvn_cmd_spill_alt ? "alternate" : "spill");
    }
    o2n_nvn_set_async_submit(!gi->async_submit_off);
    if (gi->async_submit_off) {
        O2N_INFO("%s: each submit, queue fence, queue wait and present waits for the service "
                 "thread (gpu_async_submit off)",
                 O2N_GAME_INFO_NAME);
    }
    o2n_nvn_set_render_cond(gi->render_cond);
    if (gi->render_cond != O2N_RENDER_COND_ON) {
        O2N_INFO("%s: the game's conditional rendering %s (gpu_render_condition %s)",
                 O2N_GAME_INFO_NAME,
                 gi->render_cond == O2N_RENDER_COND_OFF
                     ? "is off: everything is drawn"
                     : "is on and off in turns (alternate)",
                 gi->render_cond == O2N_RENDER_COND_OFF ? "off" : "alternate");
    }
    o2n_nvn_set_sync_ahead(gi->sync_ahead);
    if (gi->sync_ahead != O2N_SYNC_AHEAD_OFF) {
        O2N_INFO("%s: sync waits of frames that are not shown are answered before the GPU "
                 "is done%s (gpu_sync_ahead %s)",
                 O2N_GAME_INFO_NAME,
                 gi->sync_ahead == O2N_SYNC_AHEAD_ON ? "" : ", in turns (alternate)",
                 gi->sync_ahead == O2N_SYNC_AHEAD_ON ? "on" : "alternate");
    }
    o2n_nvn_set_frame_ahead(gi->frame_ahead);
    if (gi->frame_ahead != O2N_FRAME_AHEAD_OFF) {
        O2N_INFO("%s: the game's frame fence wait is answered once the GPU has its frame and "
                 "passed the one before%s (gpu_frame_ahead %s)",
                 O2N_GAME_INFO_NAME,
                 gi->frame_ahead == O2N_FRAME_AHEAD_ON ? "" : ", in turns (alternate)",
                 gi->frame_ahead == O2N_FRAME_AHEAD_ON ? "on" : "alternate");
    }
    o2n_nvn_set_clear_skip(gi->clear_skip);
    if (gi->clear_skip != O2N_CLEAR_SKIP_ON) {
        O2N_INFO("%s: repeated clears are %s (gpu_clear_skip %s)", O2N_GAME_INFO_NAME,
                 gi->clear_skip == O2N_CLEAR_SKIP_OFF ? "sent" : "left out in turns (alternate)",
                 gi->clear_skip == O2N_CLEAR_SKIP_OFF ? "off" : "alternate");
    }
    o2n_nvn_set_tiled_cache(gi->tiled_cache);
    if (gi->tiled_cache != O2N_TILED_CACHE_OFF) {
        O2N_INFO("%s: the game's tiled cache actions reach the GPU%s (gpu_tiled_cache %s)",
                 O2N_GAME_INFO_NAME,
                 gi->tiled_cache == O2N_TILED_CACHE_ON ? "" : ", in turns (alternate)",
                 gi->tiled_cache == O2N_TILED_CACHE_ON ? "on" : "alternate");
    }
    /* gpu_zcull: set once, below (gi->zcull; off is mode 2, no game queue has
       Zcull, the fork's "off"). */
    o2n_nvn_set_trails(gi->trails_off == 0, gi->trails_off != 1);
    if (gi->trails_off == 2) {
        O2N_INFO("%s: the mesh trail alone on the GPU (gpu_trails mesh): a timestamp after "
                 "each step of a mesh draw and before each dispatch, no wait",
                 O2N_GAME_INFO_NAME);
    } else if (gi->trails_off) {
        O2N_INFO("%s: no compute or mesh trail on the GPU (gpu_trails off): the game's "
                 "dispatches overlap where its barriers allow; stall reports show no trails",
                 O2N_GAME_INFO_NAME);
    }
    o2n_nvn_set_compute_wait(gi->compute_wait);
    if (gi->compute_wait != O2N_COMPUTE_WAIT_OFF) {
        O2N_INFO("%s: %s after compute work no game barrier waited for wait for it%s "
                 "(gpu_compute_wait %s)",
                 O2N_GAME_INFO_NAME,
                 gi->compute_wait == O2N_COMPUTE_WAIT_DRAWS ? "draws, signals and fences"
                                                           : "draws and dispatches",
                 gi->compute_wait == O2N_COMPUTE_WAIT_ALTERNATE ? ", in turns (alternate)" : "",
                 gi->compute_wait == O2N_COMPUTE_WAIT_ON      ? "on"
                 : gi->compute_wait == O2N_COMPUTE_WAIT_DRAWS ? "draws"
                                                              : "alternate");
    }
    o2n_nvn_set_cond_wait(gi->cond_wait);
    if (gi->cond_wait != O2N_COND_WAIT_OFF) {
        O2N_INFO("%s: the first draw or clear under each conditional rendering condition "
                 "waits for the work before it%s (gpu_cond_wait %s)",
                 O2N_GAME_INFO_NAME,
                 gi->cond_wait == O2N_COND_WAIT_STORES
                     ? " when its counters may have been written since the last full wait "
                       "(draws whose shaders store to memory included)"
                 : gi->cond_wait == O2N_COND_WAIT_NEEDED
                     ? " when its counters may have been written since the last full wait"
                     : "",
                 gi->cond_wait == O2N_COND_WAIT_STORES   ? "stores"
                 : gi->cond_wait == O2N_COND_WAIT_NEEDED ? "needed"
                                                         : "on");
    }
    o2n_nvn_set_copy_sync(gi->copy_sync != 0);
    if (gi->copy_sync) {
        O2N_INFO("%s: each run of copies waits for the 3D engine's earlier work, and the work "
                 "after it for the copy engine (semaphores the channel waits for; "
                 "gpu_copy_sync on)",
                 O2N_GAME_INFO_NAME);
    }
    o2n_nvn_set_depth_equal(gi->depth_equal != 0);
    if (gi->depth_equal) {
        O2N_INFO("%s: the game's draws that test depth equal without writing it test less or "
                 "equal (gpu_depth_equal lequal)",
                 O2N_GAME_INFO_NAME);
    }
    o2n_reclaim_set_backoff(gi->backoff_ms);
    if (gi->backoff_ms) {
        O2N_INFO("%s: a packing stage or a graphics service reclaim pass that finds under 1 MiB "
                 "turns that off for %u ms (memory_backoff_ms)",
                 O2N_GAME_INFO_NAME, gi->backoff_ms);
    }
    {
        uint32_t big = gi->headroom_set ? gi->headroom_mib : 128;
        uint32_t small = gi->small_headroom_set ? gi->small_headroom_mib : big;
        o2n_nvn_set_map_headroom(big, small);
        if (gi->headroom_set || gi->small_headroom_set) {
            O2N_INFO("%s: GPU maps of lazy memory leave %u MiB free for the game, %u MiB for "
                     "maps of 1 MiB or less (gpu_map_headroom_mib, gpu_map_small_headroom_mib)",
                     O2N_GAME_INFO_NAME, big, small);
        }
    }
    o2n_nvn_set_buffer_headroom(gi->buffer_headroom_mib);
    if (gi->buffer_headroom_mib) {
        O2N_INFO("%s: a buffer whose 2 MiB window finds no room gets a GPU block over its "
                 "256 KiB grains while %u MiB stay free (gpu_map_buffer_headroom_mib)",
                 O2N_GAME_INFO_NAME, gi->buffer_headroom_mib);
    }
    o2n_nvn_set_pool_share(gi->pool_share_kib);
    if (gi->pool_share_kib) {
        O2N_INFO("%s: memory pools of 64 KiB or less share GPU blocks over %u KiB windows of lazy "
                 "memory (gpu_pool_share_kib)",
                 O2N_GAME_INFO_NAME, gi->pool_share_kib);
    }
    o2n_nvn_set_reserve(gi->reserve_mib);
    if (gi->reserve_mib) {
        O2N_INFO("%s: %u MiB held from the first frame on for maps that find no memory, given "
                 "back 16 MiB at a time (memory_reserve_mib)",
                 O2N_GAME_INFO_NAME, gi->reserve_mib & ~7u);
    }
    o2n_nvn_set_mesh_task_args(gi->mesh_task_args != 0);
    o2n_nvn_set_mesh_indexed(gi->mesh_indexed != 0);
    o2n_nvn_set_mesh_cull(gi->mesh_cull != 0);
    o2n_nvn_set_mesh_cond(gi->mesh_cond != 0);
    o2n_nvn_set_fog_grid(gi->fog_grid, gi->fog_grid_alternate != 0);
    o2n_nvn_set_fog_flat(gi->fog_flat != 0);
    o2n_nvn_set_frame_generation(gi->frame_generation != 0);
    if (gi->frame_generation) {
        O2N_INFO("%s: frame generation: a made picture between every two frames "
                 "(frame_generation)", O2N_GAME_INFO_NAME);
    }
    if (gi->fog_flat) {
        O2N_INFO("%s: the fog volumes tint nothing (gpu_fog_flat)", O2N_GAME_INFO_NAME);
    }
    if (gi->every_n) {
        o2n_nvn_set_every(gi->every, gi->every_n);
        O2N_INFO("%s: gpu_dispatch_every: %u round(s) of compute are made in one frame of some",
                 O2N_GAME_INFO_NAME, gi->every_n);
    }
    if (gi->log_tex_n) {
        o2n_nvn_set_log_textures(gi->log_tex, gi->log_tex_n);
    }
    if (gi->hold_n) {
        o2n_nvn_set_hold(gi->hold, gi->hold_n, gi->hold_every);
        O2N_INFO("%s: gpu_dispatch_hold: a round of %u compute shaders is made in one frame of %u "
                 "once its counters are known",
                 O2N_GAME_INFO_NAME, gi->hold_n, gi->hold_every);
    }
    o2n_nvn_set_queue_times(gi->queue_times != 0);
    o2n_nvn_set_flow_half(gi->flow_half ? 1u << gi->flow_half : 0);
    o2n_nvn_set_fog_light_half(gi->fog_light_half ? 1u << gi->fog_light_half : 0);
    if (gi->fog_light_half) {
        O2N_INFO("%s: the fog's light step runs in one frame of %u (gpu_fog_light_half)",
                 O2N_GAME_INFO_NAME, 1u << gi->fog_light_half);
    }
    if (gi->flow_half) {
        O2N_INFO("%s: the low mist's velocity is made in one frame of %u (gpu_flow_half)",
                 O2N_GAME_INFO_NAME, 1u << gi->flow_half);
    }
    if (gi->fog_grid || gi->queue_times) {
        O2N_INFO("%s: fog grid at %u%% of the game's each way%s (gpu_fog_grid; 0: the game's own); "
                 "GPU times of every queue in the timed frames %s (gpu_queue_times)",
                 O2N_GAME_INFO_NAME, gi->fog_grid,
                 gi->fog_grid_alternate ? ", in turns with the game's own" : "",
                 gi->queue_times ? "on" : "off");
    }
    o2n_nvn_set_black_watch(gi->black_watch != 0);
    o2n_nvn_set_clear_known(gi->clear_known);
    o2n_nvn_set_data_invalidate(gi->data_invalidate);
    o2n_nvn_set_mesh_batch(gi->mesh_batch, gi->mesh_batch_tasks, gi->mesh_batch_ntasks);
    if (gi->mesh_batch != O2N_MESH_BATCH_OFF) {
        O2N_INFO("%s: mesh draws' tasks and mesh workgroups run in batches%s (gpu_mesh_batch %s; %u "
                 "task shaders in gpu_mesh_batch_tasks)%s",
                 O2N_GAME_INFO_NAME, gi->mesh_batch == O2N_MESH_BATCH_ON ? "" : ", in turns",
                 gi->mesh_batch == O2N_MESH_BATCH_ON ? "on" : "alternate", gi->mesh_batch_ntasks,
                 gi->mesh_task_args ? "" : "; task-fed ones run alone without gpu_mesh_task_args");
    }
    o2n_nvn_set_mesh_batch_ind(gi->mesh_batch_ind);
    if (gi->mesh_batch_ind != O2N_MESH_BATCH_OFF) {
        O2N_INFO("%s: indirect mesh draws join the batches%s (gpu_mesh_batch_ind %s)%s",
                 O2N_GAME_INFO_NAME, gi->mesh_batch_ind == O2N_MESH_BATCH_ON ? "" : ", in turns",
                 gi->mesh_batch_ind == O2N_MESH_BATCH_ON ? "on" : "alternate",
                 gi->mesh_batch == O2N_MESH_BATCH_OFF ? "; no effect: gpu_mesh_batch is off" : "");
    }
    o2n_nvn_set_mesh_cond_ind(gi->mesh_cond_ind);
    if (gi->mesh_cond_ind != O2N_MESH_BATCH_OFF) {
        O2N_INFO("%s: indirect mesh draws without a task shader under the game's conditional "
                 "rendering run their mesh workgroups only when the condition holds%s "
                 "(gpu_mesh_cond_ind %s)",
                 O2N_GAME_INFO_NAME, gi->mesh_cond_ind == O2N_MESH_BATCH_ON ? "" : ", in turns",
                 gi->mesh_cond_ind == O2N_MESH_BATCH_ON ? "on" : "alternate");
    }
    o2n_nvn_set_mesh_empty_skip(gi->mesh_empty);
    if (gi->mesh_empty != O2N_MESH_BATCH_OFF) {
        O2N_INFO("%s: an indirect mesh draw without a task shader that has no workgroup to run "
                 "skips the mesh body in the one it runs anyway%s (gpu_mesh_empty_skip %s)",
                 O2N_GAME_INFO_NAME, gi->mesh_empty == O2N_MESH_BATCH_ON ? "" : ", in turns",
                 gi->mesh_empty == O2N_MESH_BATCH_ON ? "on" : "alternate");
    }
    o2n_nvn_raw_on(gi->tex_bind);
    if (gi->tex_bind) {
        O2N_INFO("%s: textures the game writes and never flushes are converted when a command "
                 "binds them (tex_bind_convert on)", O2N_GAME_INFO_NAME);
    }
    o2n_nvn_set_mesh_hidden(gi->mesh_hidden, gi->mesh_hidden_keys, gi->mesh_hidden_n);
    o2n_nvn_set_mesh_light(gi->mesh_light);
    o2n_nvn_set_queue_prio(gi->gpu_queue_prio);
    o2n_nvn_set_gpu_tune(gi->gpu_tune);
    o2n_nvn_set_gpu_mesh_bench(gi->gpu_mesh_bench);
    if (gi->mesh_light != O2N_MESH_LIGHT_OFF) {
        O2N_INFO("%s: those mesh shaders work out the light of seen vertices in a dispatch of its own "
                 "(gpu_mesh_light %s)", O2N_GAME_INFO_NAME,
                 gi->mesh_light == O2N_MESH_LIGHT_ON ? "on" : "alternate");
    }
    if (gi->mesh_hidden != O2N_MESH_HIDDEN_OFF) {
        O2N_INFO("%s: %u mesh shaders leave out the light of vertices that no pixel shows, in draws "
                 "that test for equal depth%s (gpu_mesh_hidden %s)",
                 O2N_GAME_INFO_NAME, gi->mesh_hidden_n,
                 gi->mesh_hidden == O2N_MESH_HIDDEN_ON ? "" : ", in turns",
                 gi->mesh_hidden == O2N_MESH_HIDDEN_ON ? "on" : "alternate");
    }
    o2n_nvn_set_light_cap(gi->light_cap, gi->light_cap_alternate != 0);
    if (gi->light_cap == O2N_LIGHT_CAP_COUNT) {
        O2N_INFO("%s: each frame pacing summary logs how many lights the clusters of the light "
                 "loops hold (gpu_light_cap count); nothing is capped",
                 O2N_GAME_INFO_NAME);
    } else if (gi->light_cap) {
        O2N_INFO("%s: a pixel of a light loop takes at most %u clustered lights%s "
                 "(gpu_light_cap %u%s)",
                 O2N_GAME_INFO_NAME, gi->light_cap,
                 gi->light_cap_alternate ? ", in turns with the game's own limit" : "",
                 gi->light_cap, gi->light_cap_alternate ? " alternate" : "");
    }
    o2n_ipc_set_game_handheld(gi->game_handheld != 0);
    if (gi->game_handheld) {
        O2N_INFO("%s: the game is told the console is handheld, also when docked (game_mode "
                 "handheld; the settings' console_mode is not applied)",
                 O2N_GAME_INFO_NAME);
    }
    if (gi->data_invalidate != O2N_DATA_INVALIDATE_OFF) {
        O2N_INFO("%s: the runtime's shader cache invalidations leave the instruction cache alone "
                 "unless code was uploaded%s (gpu_data_invalidate %s)",
                 O2N_GAME_INFO_NAME,
                 gi->data_invalidate == O2N_DATA_INVALIDATE_ON ? "" : ", in turns (alternate)",
                 gi->data_invalidate == O2N_DATA_INVALIDATE_ON ? "on" : "alternate");
    }
    if (gi->black_watch || gi->clear_known) {
        O2N_INFO("%s: black-frame watch %s (gpu_black_watch), conditional clears known to be "
                 "false %s (gpu_clear_known)",
                 O2N_GAME_INFO_NAME, gi->black_watch ? "on" : "off",
                 gi->clear_known == O2N_CLEAR_KNOWN_ON      ? "not sent"
                 : gi->clear_known == O2N_CLEAR_KNOWN_PROBE ? "left out, their condition sent"
                                                            : "sent");
    }
    if (gi->mesh_cond) {
        O2N_INFO("%s: task-fed mesh draws under the game's conditional rendering launch their mesh "
                 "workgroups only when the condition holds (gpu_mesh_cond on%s)",
                 O2N_GAME_INFO_NAME,
                 gi->mesh_task_args ? "" : "; it needs gpu_mesh_task_args, which is off");
    }
    if (gi->mesh_cull) {
        O2N_INFO("%s: mesh draws drop their primitives with a vertex at an all-zero or not "
                 "finite position (gpu_mesh_cull on)",
                 O2N_GAME_INFO_NAME);
    }
    if (gi->mesh_task_args || gi->mesh_indexed) {
        O2N_INFO("%s: mesh draws: gpu_mesh_task_args %s (task shaders write the mesh "
                 "arguments), gpu_mesh_indexed %s (indexed where the pack has the vertex shader)",
                 O2N_GAME_INFO_NAME, gi->mesh_task_args ? "on" : "off",
                 gi->mesh_indexed ? "on" : "off");
    }
    o2n_nvn_set_cached_pools(gi->cached_pools);
    o2n_nvn_set_uncached_pools(gi->uncached_pools);
    if (gi->uncached_pools == O2N_CACHED_POOLS_CACHED) {
        O2N_INFO("%s: the game's GPU-uncached memory pools are mapped through the GPU's L2 "
                 "cache (gpu_uncached_pools cached)",
                 O2N_GAME_INFO_NAME);
    }
    /* gpu_map_headroom_mib: set once, above (o2n_nvn_set_map_headroom with
       the small maps' headroom too). */
    o2n_nvn_set_map_quick(gi->map_quick, gi->map_quick_tight);
    if (gi->map_quick_tight) {
        O2N_INFO("memory: a small GPU map that fits above 512 KiB free is made at once instead of "
                 "waiting for the headroom, and one that waits keeps only 512 KiB free and maps "
                 "piece by piece from its first wait (gpu_map_quick tight)");
    } else if (gi->map_quick) {
        O2N_INFO("memory: a small GPU map that fits above 4 MiB free is made at once instead of "
                 "waiting for the headroom (gpu_map_quick)");
    }
    o2n_nvn_set_guard(gi->gpu_guard);
    o2n_nvn_set_mesh_learn_room(gi->mesh_learn_room);
    if (gi->mesh_learn_room) {
        O2N_INFO("NVN: batched mesh draws take the mesh ring room their shaders used of late "
                 "(gpu_mesh_learn_room)");
    }
    o2n_nvn_set_block_thread(gi->block_thread);
    if (gi->block_thread) {
        O2N_INFO("NVN: GPU blocks of textures and pool ranges are made by the prefetch thread "
                 "(gpu_block_thread)");
    }
    o2n_nvn_set_early_make(gi->early_make_ms);
    if (gi->early_make_ms) {
        O2N_INFO("NVN: at most %u ms of a frame go to pool ranges and textures made ahead of "
                 "queued work (gpu_early_make_ms)",
                 gi->early_make_ms);
    }
    o2n_nvn_set_map_first(gi->map_first);
    if (gi->map_first) {
        O2N_INFO("memory: a GPU map that waits for memory holds the game's own maps back until it "
                 "is made, at most half the time (gpu_map_first)");
    }
    o2n_nvn_set_shader_prefetch(gi->shader_prefetch_mib);
    o2n_nvn_set_code_ahead(gi->shader_code_ahead, gi->shader_code_small);
    o2n_nvn_set_code_keep(gi->shader_code_keep_mib);
    o2n_nvn_set_queue_scratch(gi->queue_scratch_kib);
    if (!gi->shader_code_ahead) {
        O2N_INFO("NVN: shader_code_ahead off: a shader load makes the next code block itself");
    } else if (gi->shader_code_ahead == 1) {
        O2N_INFO("NVN: shader_code_ahead half: the next code block is made at a present once half "
                 "of the one in use is full (EVT217)");
    }
    if (!gi->shader_code_small) {
        O2N_INFO("NVN: shader_code_small off: a load with no code block made ahead makes a whole "
                 "block, waiting for memory if none is free");
    }
    if (gi->shader_prefetch_mib) {
        O2N_INFO("NVN: the shader prefetch keeps up to %u MiB read ahead (shader_prefetch_mib)",
                 gi->shader_prefetch_mib);
    }
    o2n_commit_set_oom_wake(gi->memory_wait_wake);
    if (gi->memory_wait_wake) {
        O2N_INFO("memory: a thread waiting for memory after a failed map is woken when memory "
                 "is given back and wakes the supervisor for its pass (memory_wait_wake)");
    }
    o2n_reclaim_set_urgent_below(gi->reclaim_urgent_below_mib);
    if (gi->reclaim_urgent_below_mib) {
        O2N_INFO("memory reclaim: under %u MiB free a pass no thread waits for runs in the "
                 "urgent form (reclaim_urgent_below_mib)",
                 gi->reclaim_urgent_below_mib);
    }
    if (gi->map_headroom_mib != 128) {
        O2N_INFO("memory: %u MiB kept free for the game when lazy memory is mapped for the GPU "
                 "(gpu_map_headroom_mib)",
                 gi->map_headroom_mib);
    }
    O2N_INFO("%s: the game's CPU-cached memory pools are %s for the CPU in their GPU memory "
             "blocks (gpu_cached_pools %s)",
             O2N_GAME_INFO_NAME,
             gi->cached_pools == O2N_CACHED_POOLS_CACHED ? "cached" : "uncached",
             gi->cached_pools == O2N_CACHED_POOLS_CACHED ? "cached" : "uncached");
    o2n_nvn_set_readback_cached(gi->readback_cached != 0);
    O2N_INFO("%s: gpu_readback_cached %s (a picture the game reads back, cached for the CPU once "
             "the GPU is done)",
             O2N_GAME_INFO_NAME, gi->readback_cached ? "on" : "off");
    o2n_nvn_set_pool_parts(gi->pool_parts_mib);
    if (gi->pool_parts_mib) {
        O2N_INFO("%s: memory pools over lazy memory of %u MiB or more get partial GPU memory "
                 "blocks when the game asks for their address (gpu_pool_parts)",
                 O2N_GAME_INFO_NAME, gi->pool_parts_mib);
    }
    o2n_nvn_set_dither(gi->dither);
    o2n_nvn_set_timestamps(gi->timestamps);
    {
        uint64_t from[O2N_SHADER_SWAP_MAX], to[O2N_SHADER_SWAP_MAX];
        uint32_t n = 0;
        for (uint32_t i = 0; i < gi->shader_swap_count; i++) {
            const O2nShaderSwap *sw = &gi->shader_swap[i];
            bool on = !sw->option || o2n_option_on(gi, cfg, sw->option - 1u, NULL);
            O2N_INFO("%s: shader %016lx %s %016lx%s%s%s", O2N_GAME_INFO_NAME,
                     (unsigned long)sw->from, on ? "is loaded as" : "stays; not swapped for",
                     (unsigned long)sw->to, sw->option ? " (option " : "",
                     sw->option ? gi->option[sw->option - 1u].name : "", sw->option ? ")" : "");
            if (on) {
                from[n] = sw->from;
                to[n++] = sw->to;
            }
        }
        o2n_nvn_set_shader_swaps(from, to, n);
    }
    if (gi->shader_depth_off_count) {
        uint64_t keys[O2N_SHADER_DEPTH_OFF_MAX];
        uint32_t n = 0;
        for (uint32_t i = 0; i < gi->shader_depth_off_count; i++) {
            const O2nShaderDepthOff *d = &gi->shader_depth_off[i];
            if (!d->option || o2n_option_on(gi, cfg, d->option - 1u, NULL)) {
                keys[n++] = d->key;
            }
        }
        O2N_INFO("%s: %u of %u pixel shaders (shader_depth_off) are loaded without their "
                 "depth output",
                 O2N_GAME_INFO_NAME, n, gi->shader_depth_off_count);
        o2n_nvn_set_shader_depth_off(keys, n);
    }
    if (gi->timestamps == O2N_TS_RAW) {
        O2N_INFO("%s: GPU counter report timestamps stay in Switch 1 ticks, 614.4 a "
                 "microsecond (gpu_timestamps raw)",
                 O2N_GAME_INFO_NAME);
    }
    if (gi->bisect_n) {
        o2n_nvn_set_bisect(gi->bisect, gi->bisect_n, gi->bisect_ms ? gi->bisect_ms : 2000);
    }
    if (gi->readback) {
        o2n_nvn_set_readback(true);
        O2N_INFO("%s: gpu_readback: pass readback and periodic diagnostic frames (with "
                 "diagnostics)", O2N_GAME_INFO_NAME);
    }
    if (gi->copy_check) {
        o2n_nvn_set_copy_check(true);
        O2N_INFO("%s: gpu_copy_check: each buffer-to-texture copy's source is checked from the "
                 "game's record to the GPU's read",
                 O2N_GAME_INFO_NAME);
    }
    if (gi->frame_wait) {
        o2n_nvn_set_frame_wait(gi->frame_wait);
        O2N_INFO("%s: gpu_frame_wait %s: %s", O2N_GAME_INFO_NAME,
                 gi->frame_wait == 2 ? "on" : "count",
                 gi->frame_wait == 2 ? "a present returns once the GPU has finished the frame "
                                       "before"
                                     : "presents whose frame before the GPU has not finished "
                                       "are counted");
    }
    if (gi->block_reuse) {
        o2n_nvn_set_block_reuse(true);
        O2N_INFO("%s: gpu_block_reuse: the GPU blocks of a finalized pool are kept for a pool "
                 "made again over the same memory",
                 O2N_GAME_INFO_NAME);
    }
    if (gi->present_wait) {
        o2n_nvn_set_present_wait(true);
        O2N_INFO("%s: gpu_present_wait game: a present without a free swapchain image waits "
                 "while later work runs; the game waits for its window texture instead",
                 O2N_GAME_INFO_NAME);
    }
    if (gi->passthrough_test) {
        o2n_nvn_set_passthrough_test(true);
        O2N_INFO("%s: gpu_passthrough_test: the boot GPU bench draws through a hardware "
                 "pass-through geometry shader", O2N_GAME_INFO_NAME);
    }
    if (gi->marks) {
        o2n_nvn_set_marks(true);
        O2N_INFO("%s: gpu_marks: a GPU timestamp before each draw and dispatch", O2N_GAME_INFO_NAME);
    }
    if (gi->serialize) {
        o2n_nvn_set_serialize(gi->serialize);
        O2N_INFO("%s: gpu_serialize: the graphics service thread waits for the GPU %s",
                 O2N_GAME_INFO_NAME,
                 gi->serialize == 1   ? "after each list"
                 : gi->serialize == 2 ? "before calls other than queue work"
                 : gi->serialize == 3 ? "for the other queues before each list"
                 : gi->serialize == 4 ? "for the other busy queues before each list; an idle "
                                        "queue gets a fence but no wait"
                                      : "for the queue's own earlier work before each list");
    }
    if (gi->target_barrier) {
        o2n_nvn_set_target_barrier(gi->target_barrier);
        O2N_INFO("%s: gpu_target_barrier: %s", O2N_GAME_INFO_NAME,
                 gi->target_barrier == O2N_TARGET_BARRIER_ALTERNATE
                     ? "alternate (the barrier at a change of render targets the game put none "
                       "before goes on and off at every frame pacing summary)"
                     : "off (no barrier at a change of render targets the game put none before)");
    }
    if (gi->skip_shadow) {
        o2n_nvn_set_skip_shadow(gi->skip_shadow_size, gi->skip_shadow_nth,
                                gi->skip_shadow == 2u ? gi->skip_shadow_sizes : 0u);
        if (gi->skip_shadow == 2u) {
            O2N_INFO("%s: gpu_skip_shadow: draws into square depth-only targets of %u pixels a side "
                     "(%u size(s) listed; shadow maps) are left out",
                     O2N_GAME_INFO_NAME, gi->skip_shadow_size[0], gi->skip_shadow_sizes);
        } else {
            O2N_INFO("%s: gpu_skip_shadow: draws into square depth-only targets of 512 pixels or more "
                     "(shadow maps) are left out",
                     O2N_GAME_INFO_NAME);
        }
    }
    if (gi->zcull) {
        o2n_nvn_set_zcull(gi->zcull);
        O2N_INFO("%s: gpu_zcull: %s", O2N_GAME_INFO_NAME,
                 gi->zcull == 1 ? "only the game's first queue has zcull" : "no game queue has zcull");
    }
    if (gi->l2_wait) {
        o2n_nvn_set_l2_wait(gi->l2_wait);
        O2N_INFO("%s: gpu_l2_wait: SetReference before L2 cache flushes in lists%s",
                 O2N_GAME_INFO_NAME, gi->l2_wait & 2 ? " and at list ends" : "");
    }
    if (gi->list_split_off) {
        o2n_nvn_set_list_split(false);
        O2N_INFO("%s: gpu_list_split off: each game submit goes to the GPU as one list",
                 O2N_GAME_INFO_NAME);
    }
    if (gi->dry_fence_off) {
        o2n_nvn_set_dry_fence(false);
        O2N_INFO("%s: gpu_dry_fence off: early lists go sooner on progress reports only",
                 O2N_GAME_INFO_NAME);
    }
    if (gi->replay_rare_off) {
        o2n_nvn_set_replay_rare(false);
        O2N_INFO("%s: gpu_replay_rare off: every record runs the rare checks",
                 O2N_GAME_INFO_NAME);
    }
    if (gi->kick_split_on) {
        o2n_nvn_set_kick_split(true);
        O2N_INFO("%s: gpu_kick_split on: the GPU driver gets command entries in parts of 512 "
                 "(can hang a game)",
                 O2N_GAME_INFO_NAME);
    }
    if (gi->hide_pieces) {
        o2n_nvn_set_hide_pieces(gi->hide_pieces);
        O2N_INFO("%s: gpu_hide_pieces: pieces that show fewer than %u pixels are left out",
                 O2N_GAME_INFO_NAME, gi->hide_pieces);
    }
    if (gi->mesh_thin_n) {
        o2n_nvn_set_mesh_thin(gi->mesh_thin, gi->mesh_thin_by, gi->mesh_thin_n);
        O2N_INFO("%s: gpu_mesh_thin: %u mesh shader(s) draw one of every 2 to 255 of their "
                 "workgroups (with a pack built since EVT192)",
                 O2N_GAME_INFO_NAME, gi->mesh_thin_n);
    }
    if (gi->skip_n) {
        /* The keys of lines whose option is off stay in (and come back with
           a mode profile that turns it on: o2n_modeprof_poll). */
        uint64_t skip[O2N_SKIP_KEYS];
        uint32_t by_opt = 0;
        uint32_t n = o2n_mode_skip_keys(gi, cfg, skip, &by_opt);
        if (n) {
            o2n_nvn_set_skip(skip, n);
        }
        O2N_INFO("%s: gpu_skip: the work of %u shader(s) is left out (%u of them by options; "
                 "%u listed in all)",
                 O2N_GAME_INFO_NAME, n, by_opt, gi->skip_n);
    }
    if (gi->dither == O2N_DITHER_FLAT) {
        O2N_INFO("%s: ordered-dither tables in shader constants are flattened: screen-door "
                 "fades switch at half opacity (gpu_ordered_dither flat)",
                 O2N_GAME_INFO_NAME);
    }
    /* The plain gpu_max_anisotropy line, or the lowest of the lines whose
       option is on. */
    uint32_t aniso = gi->max_aniso;
    const char *aniso_opt = NULL;
    for (uint32_t k = 0; k < gi->option_count; k++) {
        uint32_t v = gi->max_aniso_opt[k];
        if (v && (!aniso || v < aniso) && o2n_option_on(gi, cfg, k, NULL)) {
            aniso = v;
            aniso_opt = gi->option[k].name;
        }
    }
    o2n_nvn_set_max_anisotropy(aniso);
    o2n_nvn_set_texture_size(cfg->texture_size);
    o2n_nvn_set_texture_astc_min(gi->texture_astc_min);
    if (gi->texture_astc_min != 256) {
        O2N_INFO("NVN: texture_size cuts ASTC textures down to %u too (texture_astc_min)",
                 gi->texture_astc_min);
    }
    if (cfg->texture_size) {
        O2N_INFO("settings: textures with mip levels are drawn at most %u pixels on a side "
                 "(texture_size); the memory of their larger levels is given back",
                 cfg->texture_size);
    }
    if (aniso) {
        O2N_INFO("%s: samplers get at most %ux anisotropic filtering (gpu_max_anisotropy%s%s)",
                 O2N_GAME_INFO_NAME, aniso, aniso_opt ? ", option " : "",
                 aniso_opt ? aniso_opt : "");
    }
    if (gi->barrier_l2 != O2N_BARRIER_L2_OFF) {
        O2N_INFO("%s: game barriers that invalidate texture or shader caches also flush the "
                 "GPU's L2 cache%s (gpu_barrier_l2 %s)",
                 O2N_GAME_INFO_NAME,
                 gi->barrier_l2 == O2N_BARRIER_L2_ON       ? ""
                 : gi->barrier_l2 == O2N_BARRIER_L2_WRITES ? ", after shader writes only"
                                                          : ", in turns (alternate)",
                 gi->barrier_l2 == O2N_BARRIER_L2_ON       ? "on"
                 : gi->barrier_l2 == O2N_BARRIER_L2_WRITES ? "writes"
                                                          : "alternate");
    }
    if (gi->nvn_discard_pool) {
        O2N_INFO("%s: NVN pool %u discards textures that are not render targets (a diagnostic: "
                 "they are not drawn; nvn_discard_pool)",
                 O2N_GAME_INFO_NAME, gi->nvn_discard_pool);
    }
    if (gi->stall_sample_s[0]) {
        O2N_INFO("%s: stall samples %u s and %u s after the first frame (stall_samples)",
                 O2N_GAME_INFO_NAME, gi->stall_sample_s[0], gi->stall_sample_s[1]);
    }
    memcpy(g_o2n_gate.svc_allowed, np->syscalls, sizeof(np->syscalls));
    g_o2n_gate.scale_ticks = np->switch2;
    g_o2n_gate.main_core = np->main_core >= 3 ? np->main_core % 3 : np->main_core;
    g_o2n_gate.main_prio = np->main_priority;
    if (cfg->fourth_core) {
        /* Only when this title's NPDM allows the core. A title packed
           without it keeps to cores 0 to 2. */
        u64 cores = 0;
        svcGetInfo(&cores, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0);
        bool allowed = (cores >> 3) & 1;
        g_o2n_gate.service3 = allowed;
        g_o2n_gate.core3 = allowed && cfg->fourth_core == 1;
        O2N_INFO("fourth_core %s: %s", cfg->fourth_core == 1 ? "on" : "service",
                 !allowed ? "nothing moves: this title's NPDM allows cores 0 to 2 only (pack "
                            "the game again)"
                 : g_o2n_gate.core3
                     ? "the graphics service thread and the threads the game pins to its "
                       "core 3 run on the console's core 3, beside the system's services"
                     : "the graphics service thread runs on the console's core 3, beside the "
                       "system's services");
    }
    for (uint32_t m = 0; m < g_b.lay.count && m < O2N_GATE_MAX_MODULES; m++) {
        O2nGateModule *gm = &g_o2n_gate.modules[g_o2n_gate.module_count++];
        o2n_strlcpy(gm->name, g_b.lay.mod[m].name, sizeof(gm->name));
        gm->start = g_b.dst + g_b.lay.mod[m].offset;
        gm->end = gm->start + g_b.lay.mod[m].size;
    }
    g_o2n_gate.modules_start = g_b.dst;
    g_o2n_gate.modules_end = g_b.dst + g_b.lay.patch_offset;
    O2nGateModule *hid = g_o2n_gate.hidden;
    o2n_strlcpy(hid[0].name, "o2n", sizeof(hid[0].name));
    hid[0].start = g_o2n_self_start;
    hid[0].end = g_o2n_self_end;
    o2n_strlcpy(hid[1].name, "patch", sizeof(hid[1].name));
    hid[1].start = g_b.dst + g_b.lay.patch_offset;
    hid[1].end = hid[1].start + g_b.lay.patch_size;
    o2n_strlcpy(hid[2].name, "o2n-heap", sizeof(hid[2].name));
    hid[2].start = o2n_heap_base();
    hid[2].end = hid[2].start + O2N_LAUNCHER_HEAP + g_b.extra;
    g_o2n_gate.hidden_count = 3;
    g_o2n_gate.cave_start = g_b.cave;
    g_o2n_gate.cave_end = g_b.cave + g_b.cave_size;
    g_o2n_gate.heap_base = o2n_heap_base();
    g_o2n_gate.heap_reserve = O2N_LAUNCHER_HEAP + g_b.extra;
    g_o2n_gate.own_bytes = g_b.record ? O2N_VIDEO_CAPTURE_BYTES : 0;
    g_o2n_gate.svc_trace = cfg->svc_trace;
    g_o2n_gate.ipc_trace = cfg->ipc_trace;
    o2n_ipc_set_rom_trace(cfg->ipc_trace == O2N_TRACE_ALL);
    g_o2n_gate.retry_stop = cfg->retry_stop;
    O2N_INFO("game stack at 0x%lx, game heap starts 0x%lx into the heap", (unsigned long)
             g_b.stack_dst, (unsigned long)g_o2n_gate.heap_reserve);
    log_memory("after map");
    log_heap_layout(g_o2n_gate.heap_reserve);
    o2n_logfile_pump();

    if (cfg->boot_stop == O2N_STOP_MAP) {
        O2N_INFO("boot_stop = map: everything mapped; undoing");
        cleanup();
        log_memory("after unmap");
        o2n_summary_write("Map test passed (boot_stop = map).");
        o2n_logfile_close();
        return 0;
    }

    /* The title's temporary storage (game.ini temporary_storage), before the game mounts it. */
    if (gi->temporary_storage) {
        u64 pid = 0;
        Result rc = svcGetInfo(&pid, InfoType_ProgramId, CUR_PROCESS_HANDLE, 0);
        if (R_SUCCEEDED(rc)) {
            FsSaveDataAttribute attr = {0};
            attr.application_id = pid;
            attr.save_data_type = FsSaveDataType_Temporary;
            FsSaveDataCreationInfo crt = {0};
            crt.save_data_size = (s64)gi->temporary_storage;
            crt.journal_size = 0;
            crt.available_size = 0x4000;
            crt.owner_id = pid;
            crt.save_data_space_id = FsSaveDataSpaceId_Temporary;
            FsSaveDataMetaInfo meta = {0};
            rc = fsCreateSaveDataFileSystem(&attr, &crt, &meta);
        }
        if (R_SUCCEEDED(rc)) {
            O2N_INFO("temporary storage: made, 0x%lx bytes, for %016lx",
                     (unsigned long)gi->temporary_storage, (unsigned long)pid);
        } else if (R_VALUE(rc) == MAKERESULT(2, 2)) {
            O2N_INFO("temporary storage: already there for %016lx", (unsigned long)pid);
        } else {
            O2N_ERR("temporary storage: making 0x%lx bytes for %016lx: 0x%x (2%03u-%04u)",
                    (unsigned long)gi->temporary_storage, (unsigned long)pid, rc, R_MODULE(rc),
                    R_DESCRIPTION(rc));
        }
    }

    /* The game's RomFS, from the dump on the SD card (fsp-srv 200). */
    const char *hide[O2N_ROMFS_HIDE_MAX];
    for (uint32_t i = 0; i < gi->romfs_hide_count; i++) {
        hide[i] = gi->romfs_hide[i];
    }
    if (o2n_romfs_start(g_b.dump.romfs, hide, gi->romfs_hide_count)) {
        /* Ranges of RomFS files served from movies.pack (o2n/romfs.h). */
        char ovl[O2N_PATH_MAX];
        if (snprintf(ovl, sizeof(ovl), "%s/%s/%s", O2N_GAMES_DIR, game, O2N_ROVL_NAME) <
            (int)sizeof(ovl)) {
            o2n_romfs_overlay_start(ovl);
        }
        const char *packs[O2N_MOD_MAX];
        uint32_t npacks = 0;
        for (uint32_t i = 0; i < gi->mod_n; i++) {
            if (o2n_option_on(gi, cfg, gi->mod[i].opt - 1u, NULL)) {
                packs[npacks++] = gi->mod[i].pack;
            }
        }
        o2n_romfs_mods_start(g_b.dump.dir, packs, npacks);
        /* RomFS mods over the image (o2n/romfs_io.h), after movies.pack:
           a mod file wins over a movies.pack range of the same file. */
        char mods[O2N_PATH_MAX];
        if (snprintf(mods, sizeof(mods), "%s/%s/mods", O2N_GAMES_DIR, game) <
            (int)sizeof(mods)) {
            /* v1.7 ini compartidos: the folder may now be the original's
               (oot) while the mods still live where they always did
               (oot-test/mods). The chosen folder's mods win; the old
               layout keeps working when it has none. */
            struct stat mst;
            if (strcmp(game, "oot-test") != 0 && stat(mods, &mst) != 0) {
                char old_mods[O2N_PATH_MAX];
                if (snprintf(old_mods, sizeof(old_mods), "%s/oot-test/mods", O2N_GAMES_DIR) <
                        (int)sizeof(old_mods) &&
                    stat(old_mods, &mst) == 0 && S_ISDIR(mst.st_mode)) {
                    O2N_INFO("mods: no %s; se usa el layout anterior %s", mods, old_mods);
                    o2n_strlcpy(mods, old_mods, sizeof(mods));
                }
            }
            o2n_romfs_mods_folders_start(mods);
        }
    }
    o2n_dlc_start(g_b.dump.dir);
    o2n_logfile_pump();

    /* Lazy memory for the game's heap (o2n/commit.h). */
    if (gi->mem_bad_line) {
        O2N_ERR("game.ini line %u: invalid memory setting; the default is used",
                gi->mem_bad_line);
    }
    if (gi->memory == O2N_MEMORY_LAZY) {
        uint32_t shift = 10;
        while ((1u << (shift - 10)) < gi->lazy_chunk_kib) {
            shift++;
        }
        /* Which path takes cold heap chunks out of RAM (o2n_memory_packer):
           the fork's LZ4 packing (pack.c, memory_pack and its switches) or
           RAM compression (zram.c, ram_compression), never both: both
           reserve their store just below the lazy heap's side of the alias
           region and both own a chunk's state while it is out. */
        const char *packer_key;
        const O2nPacker packer = o2n_memory_packer(cfg, gi, &packer_key);
        if (gi->memory_pack_off || packer != O2N_PACKER_LZ4) {
            o2n_commit_pack_off();
        }
        if (gi->memory_pack_own) {
            o2n_pack_lazy_off();
        }
        o2n_reclaim_set_steady(gi->memory_pack_steady_mib);
        O2N_INFO("%s: memory_pack %s (%s); steady packing %s (memory_pack_steady %u)",
                 O2N_GAME_INFO_NAME,
                 packer != O2N_PACKER_LZ4 ? "off"
                 : gi->memory_pack_own    ? "own (the lazy heap is left out)"
                                          : "on (the lazy heap and the game's own memory)",
                 packer_key, gi->memory_pack_steady_mib ? "below that many MiB free" : "off",
                 gi->memory_pack_steady_mib);
        /* Both switches off after a start that died in their self-test. */
        char build[2 * BUILD_ID_SHOWN + 1];
        own_build_id(build, sizeof(build));
        const bool died = (gi->memory_pack_card_mib || gi->memory_oom_wait_s) &&
                          o2n_pack_selftest_died(build);
        const uint32_t card_mib = died ? 0 : gi->memory_pack_card_mib;
        const uint32_t oom_wait_s = died ? 0 : gi->memory_oom_wait_s;
        o2n_packcard_set(card_mib);
        o2n_packcard_set_piece(gi->memory_pack_card_piece_kib);
        o2n_pack_card_layout(gi->memory_pack_card_layout, gi->memory_pack_card_read,
                             gi->memory_pack_card_readahead, gi->memory_pack_card_warm);
        o2n_pack_set_card_gather(gi->memory_pack_card_gather);
        o2n_pack_set_card_near(gi->memory_pack_card_near);
        o2n_reclaim_set_burst(gi->memory_pack_burst);
        o2n_reclaim_set_card_below(gi->memory_pack_card_below_mib);
        o2n_reclaim_set_keep(gi->memory_pack_keep_mib);
        const bool core3 = o2n_reclaim_set_core3(gi->memory_pack_core3);
        O2N_INFO("%s: memory_pack_core3 %s", O2N_GAME_INFO_NAME,
                 core3                    ? "on (memory is read and compressed on core 3 first)"
                 : gi->memory_pack_core3 ? "on, but this title may not use core 3"
                                         : "off");
        /* The fork's memory paths (LZ4 packing, memory_pack_card,
           memory_oom_wait) and upstream's heap aliases and critical-section
           fault helpers exclude each other. The aliases show the heap from
           the code region, where the packing's plain map and unmap of a
           chunk (o2n_commit_svc_map) fail; the helpers map a pinned
           thread's chunk with that plain map too, over a packed chunk's
           state, and are three threads the runtime may not add to a game
           that uses all 96 (Zelda). With any of the fork's paths on, the
           heap is not aliased, no helper starts and a fault inside an SDK
           critical section takes the fork's unpin path (commit_asm.s,
           g_o2n_pin_helpers 0). */
        const bool ours_mem = packer == O2N_PACKER_LZ4 || card_mib || oom_wait_s;
        const bool alias = gi->lazy_alias && !ours_mem;
        g_no_new_threads = ours_mem;
        if (gi->lazy_alias && !alias) {
            O2N_INFO("%s: lazy_alias off for this run: the fork's memory paths are on (%s)",
                     O2N_GAME_INFO_NAME,
                     packer == O2N_PACKER_LZ4 ? packer_key
                     : card_mib               ? "memory_pack_card"
                                              : "memory_oom_wait");
        }
        g_o2n_gate.used_trim = (uint64_t)gi->memory_used_trim_mib << 20;
        if (gi->memory_used_trim_mib) {
            O2N_INFO("%s: memory_used_trim_mib %u: the used and total memory the game is told "
                     "of are that much lower (the runtime's own growth)",
                     O2N_GAME_INFO_NAME, gi->memory_used_trim_mib);
        }
        if (!o2n_commit_start((uint64_t)gi->lazy_heap_mib << 20, shift, alias)) {
            O2N_ERR("lazy memory is not available; the game gets the real heap");
        } else {
            g_o2n_commit.oom_tries =
                oom_wait_s * (uint32_t)(1000000000ull / O2N_COMMIT_OOM_WAIT_NS);
            g_o2n_commit.oom_aside = oom_wait_s || card_mib;
            g_o2n_gate.own_budget = (uint64_t)gi->memory_budget_mib << 20;
            O2N_INFO("%s: memory_game_budget_mib %u%s", O2N_GAME_INFO_NAME, gi->memory_budget_mib,
                     gi->memory_budget_mib ? "" : " (the game is told all that looks free)");
            O2N_INFO("%s: memory_pack_card %u MiB, memory_pack_burst %s, memory_oom_wait %u s (%s)",
                     O2N_GAME_INFO_NAME, card_mib,
                     gi->memory_pack_burst == 3   ? "auto"
                     : gi->memory_pack_burst == 2 ? "urgent"
                     : gi->memory_pack_burst      ? "on"
                                                  : "off",
                     oom_wait_s,
                     g_o2n_commit.oom_aside
                         ? "a thread that finds no memory waits outside the exception"
                         : "a thread that finds no memory waits 2 s, in the exception");
            O2N_INFO("%s: memory_pack_card_below %u MiB%s", O2N_GAME_INFO_NAME,
                     gi->memory_pack_card_below_mib,
                     gi->memory_pack_card_below_mib
                         ? " (in play the card is written only with less free)"
                         : " (the card is written ahead of need)");
            O2N_INFO("%s: memory_pack_keep %u MiB%s", O2N_GAME_INFO_NAME, gi->memory_pack_keep_mib,
                     gi->memory_pack_keep_mib ? " (kept free in play; hot chunks left longer)" : "");
            O2N_INFO("%s: memory_pack_card_piece_kib %u%s", O2N_GAME_INFO_NAME,
                     gi->memory_pack_card_piece_kib,
                     gi->memory_pack_card_piece_kib
                         ? " (the card's writes go in pieces of that size, with room for its "
                           "reads between them)"
                         : " (each of the card's writes goes whole)");
            if (gi->zalias_probe) {
                o2n_zalias_probe();
            }
            o2n_reclaim_own();
            /* Before the helpers start: it tests the fork's paths. */
            o2n_pack_selftest(build);
            if (!ours_mem && o2n_pin_start()) {
                __atomic_store_n(&g_o2n_pin_helpers, 1, __ATOMIC_RELEASE);
            }
            /* Only with the heap as aliases: its takes all go through
               zram.c may_take, which checks the GPU's blocks after the
               fence. Never with LZ4 packing, which leaves the heap
               unaliased. */
            o2n_nvn_gpu_pools_on(gi->zram_pools && alias);
            const bool pack_pools = gi->memory_pack_pools && packer == O2N_PACKER_LZ4;
            o2n_nvn_pack_pools_on(pack_pools);
            o2n_nvn_pack_parts_on(pack_pools && gi->memory_pack_parts);
            if (gi->memory_pack_pools) {
                O2N_INFO("%s: memory_pack_pools %s", O2N_GAME_INFO_NAME,
                         pack_pools ? "on (pool memory no GPU block maps is packed too)"
                                    : "off for this run: no memory packing");
            }
            o2n_zram_set_hot_backoff(gi->zram_hot_backoff);
            if (packer == O2N_PACKER_ZRAM && o2n_zram_start()) {
                if (o2n_zram_hot_backoff()) {
                    O2N_INFO("memory: RAM compression keeps chunks the game brings back again "
                             "out for 4 to 64 laps, longer each time, at most 8 while a game "
                             "thread waits for memory (zram_hot_backoff)");
                }
                if (cfg->diagnostics) {
                    o2n_zram_self_test();
                }
            }
        }
    } else {
        O2N_INFO("memory = real: the game gets the real heap");
    }
    o2n_logfile_pump();

    /* 6. Enter. */
    int prio = np->main_priority;
    int core = g_o2n_gate.main_core;
    Handle th;
    g_game_boot.entry = g_b.dst + g_b.lay.mod[0].offset;
    rc = svcCreateThread(&th, (void *)(uintptr_t)&o2n_game_entry, &g_game_boot,
                         (void *)(uintptr_t)(g_b.stack_dst + g_b.stack_size), prio, core);
    if (R_FAILED(rc)) {
        FAIL("create game main thread (prio %d core %d): 0x%x", prio, core, rc);
    }
    g_game_boot.thread_handle = th;
    u64 game_tid = 0;
    svcGetThreadId(&game_tid, th);
    o2n_stall_set_main(game_tid);
    O2N_INFO("entering %s at 0x%lx (thread handle 0x%x, id %lu, prio %d, core %d), uptime %lu "
             "ms",
             g_b.lay.mod[0].name, (unsigned long)g_game_boot.entry, th, (unsigned long)game_tid,
             prio, core, (unsigned long)(armTicksToNs(armGetSystemTick()) / 1000000ULL));
    o2n_summary_write("Game entered but the runtime did not write a final report "
                      "(hang, or the app was closed). See last.log.");
    o2n_logfile_pump();
    o2n_logfile_set_mirror(NULL);
    if (hooks && hooks->release_display) {
        hooks->release_display();
    }
    /* Graphics: needs the applet (resource user ID) and sm, so before both
       close. After the boot console is gone, because it shares the window. */
    g_o2n_gfx.overlay = cfg->overlay;
    g_o2n_gfx.fps_limit = cfg->fps_limit;
    g_o2n_gfx.docked_output = cfg->docked_output;
    g_o2n_gfx.upscale = o2n_present_upscale(gi, cfg);
    if (g_o2n_gfx.upscale) {
        O2N_INFO("present: %s for pictures smaller than the screen (the runtime's upscaler; "
                 "the 2D engine's stretch if its self-check fails)",
                 o2n_up_label(g_o2n_gfx.upscale));
    }
    g_o2n_gfx.scene_upscale = o2n_scene_upscale(gi, cfg);
    g_o2n_gfx.window_copy = gi->window_copy;
    if (g_o2n_gfx.scene_upscale) {
        O2N_INFO("present: %s in place of the game's stretch of its scene to the picture "
                 "(the game's own stretch if the upscaler's self-check fails)",
                 o2n_up_label(g_o2n_gfx.scene_upscale));
    } else if (gi->scene_upscale && !gi->upscale_group[0]) {
        O2N_ERR("game.ini: scene_upscale without an upscale group: it does nothing");
    }
    o2n_gfx_set_caller_priority(gi->caller_prio_own != 0);
    if (!gi->caller_prio_own) {
        O2N_INFO("%s: a game thread that waited for the graphics service gets back the priority "
                 "it ran at when the wait began (caller_priority current)",
                 O2N_GAME_INFO_NAME);
    }
    g_o2n_gfx.scene_fxaa = o2n_scene_fxaa(gi, cfg);
    if (g_o2n_gfx.scene_fxaa) {
        O2N_INFO("present: the runtime's FXAA on the scene before its upscale, in the DLSS "
                 "stand-in or in place of the game's stretch (scene_fxaa%s%s; none if the FXAA "
                 "check fails)",
                 gi->scene_fxaa_opt ? ", option " : "",
                 gi->scene_fxaa_opt ? gi->option[gi->scene_fxaa_opt - 1].name : "");
    }
    g_o2n_gfx.diagnostics = cfg->diagnostics;
    {
        extern bool g_o2n_cpu_profile;
        g_o2n_cpu_profile = gi->cpu_profile;
        if (g_o2n_cpu_profile) {
            O2N_INFO("stall: cpu_profile on: the play profile samples the busiest game threads "
                     "every 5 ms without the diagnostics setting");
        }
    }
    /* Before the service thread, which polls it at each present. */
    o2n_modeprof_init(gi, base_cfg, cfg, boot_mode);
    g_o2n_gfx.draw_timing = cfg->draw_timing || gi->draw_timing;
    g_o2n_gfx.draw_dump_sticks = cfg->draw_dump_sticks;
    g_o2n_gfx.record_buf = g_b.record;
    if (o2n_gfx_service_start()) {
        o2n_logfile_pump();
        o2n_nvn_selftest();
        o2n_logfile_pump();
    }
    if (cfg->diagnostics) {
        o2n_stall_relief_self_test();
    }
    /* The game opens appletOE itself, and its request fails with sm
       OutOfSessions while the runtime's libnx applet is open, so the
       runtime's is closed first.
       For an NSO libnx defers closing the applet to process exit; mode 2
       closes it now. leave() opens it again to exit through am. */
    boot_wd_start();
    boot_step("SaltyNX and the clocks");
    o2n_saltynx_find();
    perf_profile(cfg, gi); /* needs sm, which closes below */
    o2n_nvn_clocks_open(); /* needs sm, which closes below */
    o2n_nvn_clocks_want(gi->cpu_mhz, gi->gpu_mhz, gi->gpu_mhz_docked);
    boost_threads(); /* needs sm too */
    boot_step("closing the launcher's applet");
    __nx_applet_exit_mode = 2;
    appletExit();
    boot_step("waiting for a free appletOE session");
    probe_applet_free();
    boot_step("closing sm");
    /* The game connects to sm: itself, and the application's single session
       slot must be free for that. The launcher needs no new service from
       here on. */
    smExit();
    boot_step("the limits at game entry");
    log_limits("at game entry");
    {
        u64 hr = 0;
        svcGetInfo(&hr, InfoType_HeapRegionAddress, CUR_PROCESS_HANDLE, 0);
        O2N_INFO("heap region start at game entry: 0x%lx (launcher base 0x%lx)",
                 (unsigned long)hr, (unsigned long)o2n_heap_base());
    }
    boot_step("starting the game thread");
    o2n_gate_note_thread(th);
    o2n_stall_arm();
    rc = svcStartThread(th);
    boot_wd_stop();
    if (R_FAILED(rc)) {
        O2N_ERR("start game main thread: 0x%x", rc);
        o2n_summary_write("Could not start the game thread; see last.log.");
        leave();
    }
    supervise(th);
    return 0; /* not reached */

fail: {
    char summary[300];
    snprintf(summary, sizeof(summary), "Boot failed: %s", err);
    cleanup();
    o2n_summary_write(summary);
    o2n_logfile_close();
    return -1;
}
}

void o2n_on_launcher_crash(void)
{
    o2n_summary_write("The Ounce2NX runtime itself crashed; see last.log.");
    o2n_logfile_close();
}

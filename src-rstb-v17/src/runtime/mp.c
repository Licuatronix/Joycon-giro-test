/*
 * Multiplayer minimo GonDog74 v1.3-mp: posicion de Link por UDP.
 * Ver include/o2n/mp.h para las reglas. Solo lectura del heap del
 * juego; nunca se escribe memoria del juego.
 *
 * Config: sdmc:/switch/ounce2nx/games/<carpeta>/multiplayer.ini
 *   (v1.7: carpeta elegida oot u oot-test; si ahi no hay, oot-test)
 *   enabled = 1
 *   ip = 192.168.1.50
 *   port = 31417        (alias: puerto)
 * Sin archivo o enabled=0: apagado, comportamiento v1.2.
 *
 * Protocolo: UDP, un datagrama JSON por muestra, 10/s:
 *   {"mp":"OOT-GONDOG74 v1.3-mp","n":N,"t_ms":T,"valid":0|1,
 *    "pos":[x,y,z],"fwd":[x,y,z],"states":["Wait",...],
 *    "nodes":{"Wait":[f24,f28,f30,f32,f36],...},
 *    "scan":"wait|scan|track|blocked","hits":H,"groups":G,
 *    "fails":F,"reopens":R}
 * pos/fwd/states/nodes solo con valid=1. Durante el escaneo se manda
 * igual el heartbeat valid=0 para discriminar socket vivo vs muerto.
 */
#include <switch.h>

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <netinet/in.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "o2n/commit.h"
#include "o2n/commit_boot.h"
#include "o2n/config.h"
#include "o2n/gate.h"
#include "o2n/log.h"
#include "o2n/mp.h"

#define MP_TELLTALE "OOT-GONDOG74 v1.3-mp"
#define MP_DEFAULT_PORT 31417
#define MP_SEND_NS 100000000ULL /* 10/s */
#define MP_SCAN_BUDGET_NS 5000000ULL /* 5 ms por ronda del supervisor */
#define MP_SCAN_BUDGET_BYTES (8u << 20)
#define MP_CHUNK (64u << 10)
#define MP_MAX_GROUPS 64
#define MP_RESCAN_WAIT_NS 10000000000ULL /* 10 s sin candidato */
#define MP_FAILS_TO_RESCAN 3

/* Descriptores en main (LINK_STATE_RE.md, censo 296/296). */
typedef struct {
    const char *name;
    uint64_t desc_off;
} MpState;

static const MpState k_states[] = {
    {"Wait", 0x49cc0b8ULL},        {"Move", 0x49c53a8ULL},
    {"Rolling", 0x49c9500ULL},     {"Jump", 0x49c4470ULL},
    {"LockOnWait", 0x49c5108ULL},  {"LockOnMove", 0x49c4fb8ULL},
    {"Fall", 0x49c3608ULL},        {"SchedulerMain", 0x4b05318ULL},
};
#define MP_NSTATES (sizeof(k_states) / sizeof(k_states[0]))

typedef struct {
    uint64_t c;                 /* actor */
    uint64_t node[MP_NSTATES];  /* ultimo nodo visto por estado */
    uint32_t mask;              /* estados presentes */
    uint32_t hits;
} MpGroup;

static bool g_started;
static bool g_ready;      /* config valida + socket abierto */
static bool g_socket_inited;
static bool g_stopped;
static int g_fd = -1;
static struct sockaddr_in g_dst;
static char g_ip_text[48];

static uint64_t g_start_tick;
static uint64_t g_last_send_tick;
static uint64_t g_reopen_tick;
static uint32_t g_counter;
static uint32_t g_sent_ok;
static uint32_t g_fail_count;
static uint32_t g_reopen_count;

/* Escaneo / seguimiento. */
static uint64_t g_main_base;
static bool g_main_found;
static bool g_blocked;          /* bloqueo exacto ya logueado */
static bool g_tracking;
static MpGroup g_groups[MP_MAX_GROUPS];
static uint32_t g_ngroups;
static uint32_t g_hits;
static uint32_t g_hits_no_chain;
static uint64_t g_scan_cursor;
static uint64_t g_scan_lo, g_scan_hi;
static int g_scan_pass;         /* 0 = heap/lazy, 1 = resto Rw */
static uint64_t g_scan_bytes;
static uint64_t g_scan_t0;
static uint64_t g_rescan_at_tick;
static uint64_t g_last_progress_tick;
static MpGroup g_track;
static uint32_t g_track_fails;
static uint8_t g_buf[MP_CHUNK] __attribute__((aligned(16)));

/* ---------- lectura segura de memoria del juego ---------- */

/* Copia n bytes de addr si estan mapeados legibles. Con memoria lazy
 * exige o2n_safe_copy (fault = -1, sin comprometer chunks); el llamador
 * ya verifico que lazy sin safe_reads bloquea el escaneo entero. */
static bool mp_read(uint64_t addr, void *dst, size_t n)
{
    if (!addr || !o2n_gate_readable(addr, n)) {
        return false;
    }
    if (o2n_commit_safe_reads()) {
        uint8_t tmp[96];
        size_t padded = (n + 15) & ~(size_t)15;
        if (padded > sizeof(tmp) || !o2n_gate_readable(addr, padded)) {
            return false;
        }
        if (o2n_safe_copy(tmp, (const void *)(uintptr_t)addr, padded) != 0) {
            return false;
        }
        memcpy(dst, tmp, n);
        return true;
    }
    memcpy(dst, (const void *)(uintptr_t)addr, n);
    return true;
}

static bool mp_read_ptr(uint64_t addr, uint64_t *out)
{
    return !(addr & 7) && mp_read(addr, out, sizeof(*out)) && *out &&
           !(*out & 7);
}

/* Cadena medida node+8 -> A+8 -> B+496 -> C (+624 -> D +856 -> E).
 * Devuelve C o 0. Cada salto validado antes de desreferenciar. */
static uint64_t mp_chain(uint64_t node)
{
    uint64_t a, b, c, d, e;
    if (!mp_read_ptr(node + 8, &a) || !mp_read_ptr(a + 8, &b) ||
        !mp_read_ptr(b + 496, &c) || !mp_read_ptr(c + 624, &d) ||
        !mp_read_ptr(d + 856, &e)) {
        return 0;
    }
    (void)e;
    if (!o2n_gate_readable(c + 796, 48)) {
        return 0;
    }
    return c;
}

static bool mp_finite_plausible(float v, float limit)
{
    return isfinite(v) && v > -limit && v < limit;
}

/* Lee pos (C+796) y forward (C+816/828/840); plausibilidad de forma:
 * finitos, |pos| < 100 km, |fwd| ~ 1. La identidad "es Link" solo la
 * cierra la corrida en hardware. */
static bool mp_read_transform(uint64_t c, float pos[3], float fwd[3])
{
    float m[12]; /* C+796 .. C+843: pos vec3 + rot 3x3 */
    if (!mp_read(c + 796, m, sizeof(m))) {
        return false;
    }
    pos[0] = m[0];
    pos[1] = m[1];
    pos[2] = m[2];
    fwd[0] = m[5];  /* C+816 */
    fwd[1] = m[8];  /* C+828 */
    fwd[2] = m[11]; /* C+840 */
    for (int i = 0; i < 3; i++) {
        if (!mp_finite_plausible(pos[i], 100000.0f) ||
            !mp_finite_plausible(fwd[i], 2.0f)) {
            return false;
        }
    }
    float len2 = fwd[0] * fwd[0] + fwd[1] * fwd[1] + fwd[2] * fwd[2];
    return len2 > 0.25f && len2 < 2.25f;
}

/* ---------- config ---------- */

static char *mp_trim(char *s)
{
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') {
        s++;
    }
    char *end = s + strlen(s);
    while (end > s && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r' ||
                       end[-1] == '\n')) {
        *--end = '\0';
    }
    return s;
}

/* true solo con enabled=1 e ip valida. Sin archivo: false, sin ruido. */
static bool mp_read_config(const char *game_folder, struct sockaddr_in *dst)
{
    char path[O2N_PATH_MAX];
    snprintf(path, sizeof(path), "%s/%s/multiplayer.ini", O2N_GAMES_DIR,
             game_folder);
    FILE *f = fopen(path, "r");
    if (!f && strcmp(game_folder, "oot-test") != 0) {
        /* v1.7 ini compartidos: the folder may now be the original's
           (oot) while multiplayer.ini still lives in oot-test. The
           chosen folder's file wins; the old layout keeps working. */
        char old_path[O2N_PATH_MAX];
        snprintf(old_path, sizeof(old_path), "%s/oot-test/multiplayer.ini", O2N_GAMES_DIR);
        f = fopen(old_path, "r");
        if (f) {
            O2N_INFO("mp: no %s; se usa el layout anterior %s", path, old_path);
            snprintf(path, sizeof(path), "%s", old_path);
        }
    }
    if (!f) {
        O2N_INFO("mp: %s sin %s; multiplayer apagado (v1.2)", MP_TELLTALE,
                 path);
        return false;
    }
    char buf[2048] = {0};
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    (void)n;
    char *p = buf;
    if ((uint8_t)p[0] == 0xef && (uint8_t)p[1] == 0xbb &&
        (uint8_t)p[2] == 0xbf) {
        p += 3; /* BOM de editor */
    }
    int enabled = 0;
    long port = MP_DEFAULT_PORT;
    char ip[48] = {0};
    for (char *line = strtok(p, "\n"); line; line = strtok(NULL, "\n")) {
        char *s = mp_trim(line);
        if (!*s || *s == ';' || *s == '#' || *s == '[') {
            continue;
        }
        char *eq = strchr(s, '=');
        if (!eq) {
            continue;
        }
        *eq = '\0';
        char *key = mp_trim(s);
        char *val = mp_trim(eq + 1);
        char *comment = strpbrk(val, ";#");
        if (comment) {
            *comment = '\0';
            val = mp_trim(val);
        }
        if (!strcmp(key, "enabled")) {
            enabled = atoi(val) != 0;
        } else if (!strcmp(key, "ip")) {
            snprintf(ip, sizeof(ip), "%s", val);
        } else if (!strcmp(key, "port") || !strcmp(key, "puerto")) {
            port = strtol(val, NULL, 10);
        }
    }
    if (!enabled) {
        O2N_INFO("mp: %s enabled=0 en %s; multiplayer apagado (v1.2)",
                 MP_TELLTALE, path);
        return false;
    }
    if (!ip[0] || port <= 0 || port > 65535) {
        O2N_INFO("mp: %s config invalida en %s (ip='%s' port=%ld); apagado",
                 MP_TELLTALE, path, ip, port);
        return false;
    }
    memset(dst, 0, sizeof(*dst));
    dst->sin_family = AF_INET;
    dst->sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, ip, &dst->sin_addr) != 1) {
        O2N_INFO("mp: %s ip invalida '%s' en %s; apagado", MP_TELLTALE, ip,
                 path);
        return false;
    }
    snprintf(g_ip_text, sizeof(g_ip_text), "%s", ip);
    return true;
}

/* ---------- socket (misma receta que el bridge v1.1) ---------- */

static const SocketInitConfig k_mp_cfg = {
    .tcp_tx_buf_size = 0x800,
    .tcp_rx_buf_size = 0x800,
    .tcp_tx_buf_max_size = 0,
    .tcp_rx_buf_max_size = 0,
    .udp_tx_buf_size = 0x2400,
    .udp_rx_buf_size = 0x2400,
    .sb_efficiency = 1,
    .num_bsd_sessions = 1,
    .bsd_service_type = BsdServiceType_User, /* bsd:u; el juego usa bsd:s */
};

static bool mp_open_socket(void)
{
    g_fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (g_fd < 0) {
        return false;
    }
    int fl = fcntl(g_fd, F_GETFL, 0);
    if (fl >= 0) {
        fcntl(g_fd, F_SETFL, fl | O_NONBLOCK);
    }
    return true;
}

void o2n_mp_start(const char *game_folder)
{
    if (g_started) {
        return;
    }
    g_started = true;
    g_start_tick = armGetSystemTick();
    if (!mp_read_config(game_folder, &g_dst)) {
        return;
    }
    /* Antes de o2n_boot: sm sigue abierto (boot.c hace smExit antes de
     * arrancar el juego y despues ya no se puede pedir bsd). */
    Result rc = socketInitialize(&k_mp_cfg);
    if (R_FAILED(rc)) {
        O2N_INFO("mp: %s socketInitialize fallo 0x%x; multiplayer apagado",
                 MP_TELLTALE, rc);
        return;
    }
    g_socket_inited = true;
    if (!mp_open_socket()) {
        O2N_INFO("mp: %s socket() errno=%d; multiplayer apagado",
                 MP_TELLTALE, errno);
        socketExit();
        g_socket_inited = false;
        return;
    }
    g_ready = true;
    O2N_INFO("mp: %s listo, UDP 10/s JSON a %s:%u (tick supervisor, sin "
             "hilo nuevo, solo lectura)",
             MP_TELLTALE, g_ip_text, ntohs(g_dst.sin_port));
}

void o2n_mp_stop(void)
{
    if (g_stopped) {
        return;
    }
    g_stopped = true;
    g_ready = false;
    if (!g_socket_inited && g_fd < 0) {
        return;
    }
    O2N_INFO("mp: %s cierre limpio (fd=%d, enviados=%u, fallos=%u, "
             "reopens=%u)",
             MP_TELLTALE, g_fd, g_sent_ok, g_fail_count, g_reopen_count);
    if (g_fd >= 0) {
        close(g_fd);
        g_fd = -1;
    }
    if (g_socket_inited) {
        socketExit();
        g_socket_inited = false;
    }
    O2N_INFO("mp: %s socket cerrado, sesion bsd liberada", MP_TELLTALE);
}

/* ---------- escaneo de heap ---------- */

static bool mp_find_main(void)
{
    if (g_main_found) {
        return true;
    }
    for (uint32_t i = 0; i < g_o2n_gate.module_count; i++) {
        if (!strcmp(g_o2n_gate.modules[i].name, "main")) {
            g_main_base = g_o2n_gate.modules[i].start;
            g_main_found = true;
            O2N_INFO("mp: %s main en 0x%lx..0x%lx (%u modulos), heap_base "
                     "0x%lx lazy=%d lazy_base 0x%lx lazy_cap 0x%lx",
                     MP_TELLTALE, (unsigned long)g_main_base,
                     (unsigned long)g_o2n_gate.modules[i].end,
                     g_o2n_gate.module_count,
                     (unsigned long)g_o2n_gate.heap_base,
                     g_o2n_gate.lazy ? 1 : 0,
                     (unsigned long)g_o2n_gate.lazy_base,
                     (unsigned long)g_o2n_gate.lazy_cap);
            return true;
        }
    }
    return false;
}

static bool mp_overlaps(uint64_t lo, uint64_t hi, uint64_t a, uint64_t b)
{
    return lo < b && a < hi;
}

/* Rango de la pasada: 0 = heap del juego / heap lazy (donde viven los
 * nodos), 1 = todo el espacio ASLR (solo si la pasada 0 no dio
 * candidato; ahi se salta el rango de la pasada 0). */
static void mp_scan_range(int pass, uint64_t *lo, uint64_t *hi)
{
    if (pass == 0) {
        if (g_o2n_gate.lazy && g_o2n_gate.lazy_cap) {
            *lo = g_o2n_gate.lazy_base;
            *hi = g_o2n_gate.lazy_base + g_o2n_gate.lazy_cap;
        } else {
            u64 addr = 0, size = 0;
            svcGetInfo(&addr, InfoType_HeapRegionAddress,
                       CUR_PROCESS_HANDLE, 0);
            svcGetInfo(&size, InfoType_HeapRegionSize, CUR_PROCESS_HANDLE,
                       0);
            *lo = g_o2n_gate.heap_base + g_o2n_gate.heap_reserve;
            *hi = addr + size;
            if (*hi <= *lo) {
                *hi = *lo + (512ULL << 20);
            }
        }
    } else {
        u64 addr = 0, size = 0;
        svcGetInfo(&addr, InfoType_AslrRegionAddress, CUR_PROCESS_HANDLE,
                   0);
        svcGetInfo(&size, InfoType_AslrRegionSize, CUR_PROCESS_HANDLE, 0);
        *lo = addr;
        *hi = addr + size;
        if (*hi <= *lo) {
            *lo = 0;
            *hi = 1ULL << 39;
        }
    }
}

static void mp_scan_begin(int pass)
{
    g_scan_pass = pass;
    mp_scan_range(pass, &g_scan_lo, &g_scan_hi);
    g_scan_cursor = g_scan_lo;
    g_scan_bytes = 0;
    g_scan_t0 = armGetSystemTick();
    g_ngroups = 0;
    g_hits = 0;
    g_hits_no_chain = 0;
    memset(g_groups, 0, sizeof(g_groups));
    O2N_INFO("mp: escaneo pasada %d 0x%lx..0x%lx (%lu MiB)", pass,
             (unsigned long)g_scan_lo, (unsigned long)g_scan_hi,
             (unsigned long)((g_scan_hi - g_scan_lo) >> 20));
}

static void mp_note_hit(uint64_t node, int state)
{
    g_hits++;
    uint64_t c = mp_chain(node);
    if (!c) {
        g_hits_no_chain++;
        return;
    }
    for (uint32_t i = 0; i < g_ngroups; i++) {
        if (g_groups[i].c == c) {
            g_groups[i].node[state] = node;
            g_groups[i].mask |= 1u << state;
            g_groups[i].hits++;
            return;
        }
    }
    if (g_ngroups < MP_MAX_GROUPS) {
        MpGroup *g = &g_groups[g_ngroups++];
        g->c = c;
        g->node[state] = node;
        g->mask = 1u << state;
        g->hits = 1;
    }
}

static void mp_scan_chunk(uint64_t addr, uint64_t len)
{
    /* Copia primero: buscar sobre la copia evita tocar paginas que el
     * juego desemapea a mitad de camino (con safe_copy el fault es -1
     * y el trozo se salta; sin lazy es heap real mapeado). */
    if (o2n_commit_safe_reads()) {
        if (o2n_safe_copy(g_buf, (const void *)(uintptr_t)addr,
                          (size_t)len) != 0) {
            return;
        }
    } else {
        memcpy(g_buf, (const void *)(uintptr_t)addr, (size_t)len);
    }
    const uint64_t desc_lo = g_main_base + 0x49c3608ULL;
    const uint64_t desc_hi = g_main_base + 0x4b05318ULL;
    const uint64_t *w = (const uint64_t *)g_buf;
    uint64_t n = len / 8;
    for (uint64_t i = 0; i < n; i++) {
        uint64_t v = w[i];
        if (v < desc_lo || v > desc_hi) {
            continue;
        }
        for (size_t s = 0; s < MP_NSTATES; s++) {
            if (v == g_main_base + k_states[s].desc_off) {
                mp_note_hit(addr + i * 8, (int)s);
                break;
            }
        }
    }
}

static bool mp_region_scannable(const MemoryInfo *mi)
{
    if ((mi->perm & Perm_Rw) != Perm_Rw || (mi->perm & Perm_X)) {
        return false;
    }
    switch (mi->type) {
    case MemType_Heap:
    case MemType_Normal:
    case MemType_SharedMem:
    case MemType_WeirdMappedMem:
    case MemType_MappedMemory:
    case MemType_TransferMem:
    case MemType_TransferMemIsolated:
    case MemType_ProcessMem:
        break;
    default:
        return false;
    }
    uint64_t lo = mi->addr, hi = mi->addr + mi->size;
    if (mp_overlaps(lo, hi, g_o2n_gate.modules_start,
                    g_o2n_gate.modules_end)) {
        return false;
    }
    for (uint32_t i = 0; i < g_o2n_gate.hidden_count; i++) {
        if (mp_overlaps(lo, hi, g_o2n_gate.hidden[i].start,
                        g_o2n_gate.hidden[i].end)) {
            return false;
        }
    }
    if (g_scan_pass == 1) {
        uint64_t hlo, hhi;
        mp_scan_range(0, &hlo, &hhi);
        if (mp_overlaps(lo, hi, hlo, hhi)) {
            return false; /* ya barrido en la pasada 0 */
        }
    }
    return true;
}

/* Un paso de escaneo con presupuesto. true cuando la pasada termino. */
static bool mp_scan_step(void)
{
    uint64_t t0 = armGetSystemTick();
    uint64_t done = 0;
    while (g_scan_cursor < g_scan_hi) {
        MemoryInfo mi;
        u32 pi;
        if (R_FAILED(svcQueryMemory(&mi, &pi, g_scan_cursor))) {
            return true;
        }
        uint64_t region_end = mi.addr + mi.size;
        if (region_end <= g_scan_cursor) {
            return true;
        }
        if (!mp_region_scannable(&mi)) {
            g_scan_cursor = region_end;
            continue;
        }
        uint64_t at = g_scan_cursor > mi.addr ? g_scan_cursor : mi.addr;
        uint64_t end = region_end < g_scan_hi ? region_end : g_scan_hi;
        while (at < end) {
            uint64_t len = end - at;
            if (len > MP_CHUNK) {
                len = MP_CHUNK;
            }
            len &= ~(uint64_t)15;
            if (!len) {
                at = end;
                break;
            }
            mp_scan_chunk(at, len);
            at += len;
            done += len;
            g_scan_bytes += len;
            if (done >= MP_SCAN_BUDGET_BYTES ||
                armTicksToNs(armGetSystemTick() - t0) >=
                    MP_SCAN_BUDGET_NS) {
                g_scan_cursor = at;
                return false;
            }
        }
        g_scan_cursor = region_end;
    }
    return true;
}

static uint32_t mp_popcount(uint32_t v)
{
    uint32_t n = 0;
    while (v) {
        n += v & 1;
        v >>= 1;
    }
    return n;
}

/* Fin de pasada: grupo con mas estados distintos y transform plausible.
 * Sin candidato en pasada 0 -> pasada 1; sin candidato en pasada 1 ->
 * espera y re-escaneo (Link puede no existir aun: menu/carga). */
static void mp_scan_finish(void)
{
    uint64_t ms = armTicksToNs(armGetSystemTick() - g_scan_t0) / 1000000;
    MpGroup *best = NULL;
    for (uint32_t i = 0; i < g_ngroups; i++) {
        float pos[3], fwd[3];
        if (mp_popcount(g_groups[i].mask) < 2 ||
            !mp_read_transform(g_groups[i].c, pos, fwd)) {
            continue;
        }
        if (!best ||
            mp_popcount(g_groups[i].mask) > mp_popcount(best->mask) ||
            (mp_popcount(g_groups[i].mask) == mp_popcount(best->mask) &&
             g_groups[i].hits > best->hits)) {
            best = &g_groups[i];
        }
    }
    O2N_INFO("mp: escaneo pasada %d fin: %lu MiB barridos en %lu ms, "
             "hits=%u sin_cadena=%u grupos=%u candidato=%s",
             g_scan_pass, (unsigned long)(g_scan_bytes >> 20),
             (unsigned long)ms, g_hits, g_hits_no_chain, g_ngroups,
             best ? "si" : "no");
    if (best) {
        g_track = *best;
        g_tracking = true;
        g_track_fails = 0;
        float pos[3], fwd[3];
        mp_read_transform(g_track.c, pos, fwd);
        O2N_INFO("mp: Link candidato C=0x%lx estados=0x%x pos=[%.2f %.2f "
                 "%.2f] fwd=[%.2f %.2f %.2f] (identidad a discriminar en "
                 "hardware)",
                 (unsigned long)g_track.c, g_track.mask, pos[0], pos[1],
                 pos[2], fwd[0], fwd[1], fwd[2]);
        return;
    }
    if (g_scan_pass == 0) {
        mp_scan_begin(1);
    } else {
        g_rescan_at_tick = armGetSystemTick() +
                           MP_RESCAN_WAIT_NS / 1000000000ULL *
                               armGetSystemTickFreq();
        g_scan_t0 = 0; /* la proxima vez se empieza de cero */
        O2N_INFO("mp: sin candidato; re-escaneo en 10 s");
    }
}

/* ---------- muestra y envio ---------- */

/* Revalida la cadena de cada nodo seguido contra el mismo C y lee el
 * transform. Devuelve mascara de estados vivos; valid si hay transform
 * plausible y al menos un nodo vivo. */
static bool mp_sample(float pos[3], float fwd[3], uint32_t *live_mask,
                      uint32_t fields[MP_NSTATES][5])
{
    *live_mask = 0;
    for (size_t s = 0; s < MP_NSTATES; s++) {
        uint64_t node = g_track.node[s];
        if (!node) {
            continue;
        }
        uint64_t desc = 0;
        if (!mp_read(node, &desc, sizeof(desc)) ||
            desc != g_main_base + k_states[s].desc_off ||
            mp_chain(node) != g_track.c) {
            continue;
        }
        *live_mask |= 1u << s;
        /* Campos de nodo +24..+36 (flag activo sin resolver en el RE:
         * se mandan crudos para discriminar en la corrida). */
        uint8_t raw[16] = {0};
        if (mp_read(node + 24, raw, sizeof(raw))) {
            uint32_t f24, f32, f36;
            uint16_t f28;
            memcpy(&f24, raw + 0, 4);
            memcpy(&f28, raw + 4, 2);
            memcpy(&f32, raw + 8, 4);
            memcpy(&f36, raw + 12, 4);
            fields[s][0] = f24;
            fields[s][1] = f28;
            fields[s][2] = raw[6]; /* +30 */
            fields[s][3] = f32;
            fields[s][4] = f36;
        }
    }
    if (!*live_mask) {
        return false;
    }
    return mp_read_transform(g_track.c, pos, fwd);
}

static void mp_send(const char *payload, int len)
{
    uint64_t now = armGetSystemTick();
    if (g_fd < 0) {
        /* El nn::socket del juego puede invalidar el fd abierto antes
         * del boot (v1.1: paquetes hasta el video del titulo). Se
         * reabre sobre la misma sesion bsd:u, con throttle. */
        if (g_reopen_tick &&
            armTicksToNs(now - g_reopen_tick) < 2000000000ULL) {
            return;
        }
        g_reopen_tick = now;
        if (!mp_open_socket()) {
            if (g_reopen_count % 5 == 0) {
                O2N_INFO("mp: reopen socket() errno=%d (intento %u); si "
                         "persiste, la sesion bsd quedo invalidada por "
                         "el nn::socket del juego y sin sm (smExit en "
                         "boot.c) no se puede reinicializar BSD",
                         errno, g_reopen_count);
            }
            g_reopen_count++;
            return;
        }
        g_reopen_count++;
        O2N_INFO("mp: socket reabierto (reopen %u, fallos %u)",
                 g_reopen_count, g_fail_count);
    }
    ssize_t sent = sendto(g_fd, payload, (size_t)len, MSG_DONTWAIT,
                          (struct sockaddr *)&g_dst, sizeof(g_dst));
    if (sent < 0) {
        if (errno != EAGAIN && errno != EWOULDBLOCK) {
            g_fail_count++;
            if (g_fail_count == 1 || g_fail_count % 20 == 0) {
                O2N_INFO("mp: sendto n=%u errno=%d (fallo %u); reabro "
                         "socket",
                         g_counter, errno, g_fail_count);
            }
            close(g_fd);
            g_fd = -1;
            g_reopen_tick = 0;
        }
    } else {
        g_sent_ok++;
        if (g_sent_ok == 1 || g_sent_ok % 100 == 0) {
            O2N_INFO("mp: enviado n=%u a %s:%u (validos en receptor "
                     "mandan)",
                     g_counter, g_ip_text, ntohs(g_dst.sin_port));
        }
    }
}

void o2n_mp_supervisor_tick(void)
{
    if (!g_ready || g_stopped) {
        return;
    }
    uint64_t now = armGetSystemTick();
    if (g_last_send_tick &&
        armTicksToNs(now - g_last_send_tick) < MP_SEND_NS) {
        return;
    }
    g_last_send_tick = now;

    const char *phase = "wait";
    bool valid = false;
    float pos[3] = {0}, fwd[3] = {0};
    uint32_t live_mask = 0;
    static uint32_t fields[MP_NSTATES][5];

    if (!mp_find_main()) {
        phase = "wait"; /* modulos aun no mapeados */
    } else if (g_o2n_gate.lazy && !o2n_commit_safe_reads()) {
        if (!g_blocked) {
            g_blocked = true;
            O2N_INFO("mp: BLOQUEO exacto: memoria lazy activa y "
                     "o2n_safe_copy no paso su self-test; leer el heap "
                     "directo comprometeria chunks/crashearia. Solo "
                     "heartbeat valid=0");
        }
        phase = "blocked";
    } else if (g_tracking) {
        phase = "track";
        valid = mp_sample(pos, fwd, &live_mask, fields);
        if (valid) {
            g_track_fails = 0;
        } else if (++g_track_fails >= MP_FAILS_TO_RESCAN) {
            O2N_INFO("mp: cadena rota %u muestras; re-escaneo",
                     g_track_fails);
            g_tracking = false;
            g_track_fails = 0;
            mp_scan_begin(0);
            phase = "scan";
        }
    } else {
        phase = "scan";
        if (g_rescan_at_tick && now < g_rescan_at_tick) {
            phase = "wait";
        } else if (!g_scan_t0) {
            mp_scan_begin(0);
        } else {
            g_rescan_at_tick = 0;
            /* Con un hilo del juego esperando memoria no se compite:
             * la ronda del supervisor es para el reclaim. */
            if (!__atomic_load_n(&g_o2n_commit.oom_want,
                                 __ATOMIC_ACQUIRE) &&
                mp_scan_step()) {
                mp_scan_finish();
                phase = g_tracking ? "track" : "scan";
            }
            if (!g_last_progress_tick ||
                armTicksToNs(now - g_last_progress_tick) >=
                    5000000000ULL) {
                g_last_progress_tick = now;
                O2N_INFO("mp: escaneo pasada %d: %lu MiB, hits=%u "
                         "grupos=%u",
                         g_scan_pass,
                         (unsigned long)(g_scan_bytes >> 20), g_hits,
                         g_ngroups);
            }
        }
    }

    char payload[1024];
    uint64_t t_ms =
        armTicksToNs(now - g_start_tick) / 1000000ULL;
    int len;
    if (valid) {
        char states[160] = {0};
        char nodes[512] = {0};
        size_t so = 0, no = 0;
        for (size_t s = 0; s < MP_NSTATES; s++) {
            if (!(live_mask & (1u << s))) {
                continue;
            }
            so += (size_t)snprintf(states + so, sizeof(states) - so,
                                   "%s\"%s\"", so ? "," : "",
                                   k_states[s].name);
            no += (size_t)snprintf(
                nodes + no, sizeof(nodes) - no,
                "%s\"%s\":[%u,%u,%u,%u,%u]", no ? "," : "",
                k_states[s].name, fields[s][0], fields[s][1],
                fields[s][2], fields[s][3], fields[s][4]);
        }
        len = snprintf(payload, sizeof(payload),
                       "{\"mp\":\"%s\",\"n\":%u,\"t_ms\":%lu,\"valid\":1,"
                       "\"pos\":[%.3f,%.3f,%.3f],\"fwd\":[%.3f,%.3f,%.3f],"
                       "\"states\":[%s],\"nodes\":{%s},\"scan\":\"%s\","
                       "\"hits\":%u,\"groups\":%u,\"fails\":%u,"
                       "\"reopens\":%u}",
                       MP_TELLTALE, g_counter, (unsigned long)t_ms,
                       pos[0], pos[1], pos[2], fwd[0], fwd[1], fwd[2],
                       states, nodes, phase, g_hits, g_ngroups,
                       g_fail_count, g_reopen_count);
    } else {
        len = snprintf(payload, sizeof(payload),
                       "{\"mp\":\"%s\",\"n\":%u,\"t_ms\":%lu,\"valid\":0,"
                       "\"scan\":\"%s\",\"hits\":%u,\"groups\":%u,"
                       "\"fails\":%u,\"reopens\":%u}",
                       MP_TELLTALE, g_counter, (unsigned long)t_ms, phase,
                       g_hits, g_ngroups, g_fail_count, g_reopen_count);
    }
    if (len > 0) {
        if (len >= (int)sizeof(payload)) {
            len = (int)sizeof(payload) - 1;
        }
        mp_send(payload, len);
    }
    g_counter++;
}

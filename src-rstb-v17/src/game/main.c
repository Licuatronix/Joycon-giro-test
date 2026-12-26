#include <switch.h>

#include <dirent.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include "o2n/boot.h"
#include "o2n/config.h"
#include "o2n/loader.h"
#include "o2n/log.h"
#include "o2n/mp.h"
#include "o2n/util.h"
#include "o2n/version.h"

/*
 * Main of a game's installed title. It boots straight into the game, like the
 * game's own title would: no menu. The title finds its game files on the SD
 * card through games/<folder>/game.ini, which names this title's program ID.
 * The screen is used only to report a boot that could not start.
 */

extern uint64_t g_o2n_launcher_tid;
extern uint64_t g_o2n_self_start, g_o2n_self_end;

static bool g_console_up;

static void print_line(const char *line, size_t len)
{
    if (!g_console_up) {
        return;
    }
    printf("%.*s\n", (int)(len > 79 ? 79 : len), line);
    consoleUpdate(NULL);
}

static void release_display(void)
{
    if (g_console_up) {
        consoleExit(NULL);
        g_console_up = false;
    }
}

/* Shows a message and waits for a button; the title then closes normally. */
static void message_screen(const char *title, const char *text)
{
    if (!g_console_up) {
        consoleInit(NULL);
        g_console_up = true;
    }
    consoleClear();
    printf("%s\n", title);
    printf("==============================================================================\n");
    printf("%s\n\n", text);
    printf("Log: %s/last.log\n\nPress any button to close.\n", o2n_log_dir());
    consoleUpdate(NULL);
    PadState pad;
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    padInitializeDefault(&pad);
    while (appletMainLoop()) {
        padUpdate(&pad);
        if (padGetButtonsDown(&pad)) {
            break;
        }
        svcSleepThread(16000000ULL);
    }
    consoleExit(NULL);
    g_console_up = false;
}

/* OOT-GONDOG74 v1.7: ini compartidos con el original. This separate title
   (GONDOG_PID) no longer reads its own game-gondog74.ini /
   settings-gondog74.ini: it reads the original's game.ini / settings.ini,
   preferring games/oot/ and falling back to games/oot-test/ (then any
   other folder, as before). The original's game.ini names OOT_PID, which
   this title accepts as its own. Nothing here writes either ini, so no
   key of the original's is ever overwritten; before boot writes anything
   in the shared folder (logs, menu.txt), each ini gets a one-time .bak
   snapshot next to it, and an existing .bak that differs is left alone. */
#define GONDOG_PID 0x0100b21d60000000ULL
#define OOT_PID 0x01003b3f305ea000ULL

static bool try_folder(const char *name, uint64_t pid, char *folder, size_t folder_sz,
                       O2nGameInfo *gi)
{
    char p[O2N_PATH_MAX];
    snprintf(p, sizeof(p), "%s/%s/%s", O2N_GAMES_DIR, name, O2N_GAME_INFO_NAME);
    if (o2n_game_info_load(gi, p) &&
        (gi->title_id == pid || (pid == GONDOG_PID && gi->title_id == OOT_PID))) {
        o2n_strlcpy(folder, name, folder_sz);
        return true;
    }
    return false;
}

/* The folder under games/ whose game.ini names program ID pid. */
static bool find_game(uint64_t pid, char *folder, size_t folder_sz, O2nGameInfo *gi)
{
    if (pid == GONDOG_PID &&
        (try_folder("oot", pid, folder, folder_sz, gi) ||
         try_folder("oot-test", pid, folder, folder_sz, gi))) {
        return true;
    }
    DIR *d = opendir(O2N_GAMES_DIR);
    if (!d) {
        return false;
    }
    bool found = false;
    struct dirent *e;
    while (!found && (e = readdir(d))) {
        if (e->d_name[0] == '.' ||
            (pid == GONDOG_PID &&
             (strcmp(e->d_name, "oot") == 0 || strcmp(e->d_name, "oot-test") == 0))) {
            continue; /* already tried, in order */
        }
        found = try_folder(e->d_name, pid, folder, folder_sz, gi);
    }
    closedir(d);
    return found;
}

static bool files_equal(const char *a, const char *b)
{
    FILE *fa = fopen(a, "rb"), *fb = fopen(b, "rb");
    bool equal = fa && fb;
    while (equal) {
        uint8_t ba[512], bb[512];
        size_t na = fread(ba, 1, sizeof(ba), fa), nb = fread(bb, 1, sizeof(bb), fb);
        equal = na == nb && memcmp(ba, bb, na) == 0;
        if (na < sizeof(ba)) {
            break;
        }
    }
    if (fa) {
        fclose(fa);
    }
    if (fb) {
        fclose(fb);
    }
    return equal;
}

/* One-time <ini>.bak snapshot of a shared ini, before anything writes in
   its folder. An existing .bak is never overwritten, equal or not. */
static void backup_ini(const char *path)
{
    char bak[O2N_PATH_MAX];
    if (snprintf(bak, sizeof(bak), "%s.bak", path) >= (int)sizeof(bak)) {
        return;
    }
    struct stat st;
    if (stat(path, &st) != 0) {
        o2n_log(2, "ini compartidos: %s no existe; sin respaldo", path);
        return;
    }
    if (stat(bak, &st) == 0) {
        o2n_log(2, "ini compartidos: respaldo %s ya existe (%s); no se pisa", bak,
                files_equal(path, bak) ? "igual al ini" : "difiere del ini");
        return;
    }
    FILE *in = fopen(path, "rb"), *out = in ? fopen(bak, "wb") : NULL;
    bool ok = in && out;
    while (ok) {
        uint8_t buf[512];
        size_t n = fread(buf, 1, sizeof(buf), in);
        ok = fwrite(buf, 1, n, out) == n;
        if (n < sizeof(buf)) {
            ok = ok && !ferror(in);
            break;
        }
    }
    if (in) {
        fclose(in);
    }
    if (out && fclose(out) != 0) {
        ok = false;
    }
    o2n_log(2, "ini compartidos: respaldo %s %s", bak,
            ok ? "creado" : "NO se pudo crear (el ini no se toca igual)");
}

int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    svcGetThreadId(&g_o2n_launcher_tid, CUR_THREAD_HANDLE);
    o2n_loader_launcher_image(&g_o2n_self_start, &g_o2n_self_end);
    mkdir(O2N_SD_ROOT, 0777);
    mkdir(O2N_GAMES_DIR, 0777);
    mkdir(O2N_LOG_DIR, 0777);

    u64 pid = 0;
    svcGetInfo(&pid, InfoType_ProgramId, CUR_PROCESS_HANDLE, 0);
    char folder[O2N_NAME_MAX];
    /* Static: with its patch and log tables it is too large for this stack. */
    static O2nGameInfo gi;
    if (!find_game(pid, folder, sizeof(folder), &gi)) {
        char text[400];
        snprintf(text, sizeof(text),
                 "No game files for this title (program ID %016lx).\n\n"
                 "No folder in %s has a %s with that title_id\n"
                 "(for this title: oot/%s or oot-test/%s of the original).\n"
                 "Upload the game with: scripts/sdftp.py push-game <profile>",
                 (unsigned long)pid, O2N_GAMES_DIR, O2N_GAME_INFO_NAME, O2N_GAME_INFO_NAME,
                 O2N_GAME_INFO_NAME);
        message_screen("Ounce2NX " O2N_VERSION, text);
        return 0;
    }

    char game_ini[O2N_PATH_MAX], path[O2N_PATH_MAX];
    snprintf(game_ini, sizeof(game_ini), "%s/%s/%s", O2N_GAMES_DIR, folder,
             O2N_GAME_INFO_NAME);
    snprintf(path, sizeof(path), "%s/%s/%s", O2N_GAMES_DIR, folder, O2N_SETTINGS_NAME);
    O2nConfig cfg;
    o2n_config_load(&cfg, path);
    o2n_config_game_defaults(&cfg, &gi);
    o2n_log_set_level(cfg.log_level);
    o2n_log(2, "OOT-GONDOG74 v1.7 base prueba100 mods romfs + rsizetable justa + "
               "ini compartidos + multiplayer UDP");
    if (pid == GONDOG_PID) {
        o2n_log(2, "ini compartidos: carpeta %s, game.ini %s, settings.ini %s "
                   "(se leen, no se escriben; claves del original intactas)",
                folder, game_ini, path);
        backup_ini(game_ini);
        backup_ini(path);
        o2n_log(2, "mods: %s/%s/mods (si no existe, %s/oot-test/mods); "
                   "multiplayer.ini: %s/%s/multiplayer.ini (si no existe, "
                   "%s/oot-test/multiplayer.ini)",
                O2N_GAMES_DIR, folder, O2N_GAMES_DIR, O2N_GAMES_DIR, folder, O2N_GAMES_DIR);
        o2n_mp_start(folder);
    }

    char err[256];
    O2nBootHooks hooks = {print_line, release_display};
    int rc = o2n_boot(&cfg, &gi, folder, &hooks, err, sizeof(err));
    o2n_mp_stop();
    /* o2n_boot returns only when the game was not entered. */
    char title[200], text[400];
    snprintf(title, sizeof(title), "%s - Ounce2NX %s", gi.name[0] ? gi.name : folder,
             O2N_VERSION);
    if (rc != 0) {
        snprintf(text, sizeof(text), "The game could not start:\n%s", err);
    } else {
        snprintf(text, sizeof(text),
                 "Stopped before the game, as set (boot_stop = %s).\n"
                 "Change it in the Ounce2NX settings app.",
                 o2n_stop_name(cfg.boot_stop));
    }
    message_screen(title, text);
    return 0;
}

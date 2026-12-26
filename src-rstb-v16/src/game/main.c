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

/* The folder under games/ whose game.ini names program ID pid. */
static bool find_game(uint64_t pid, char *folder, size_t folder_sz, O2nGameInfo *gi)
{
    DIR *d = opendir(O2N_GAMES_DIR);
    if (!d) {
        return false;
    }
    bool found = false;
    struct dirent *e;
    while (!found && (e = readdir(d))) {
        if (e->d_name[0] == '.') {
            continue;
        }
        char p[O2N_PATH_MAX];
        /* OOT-GONDOG74 v1.2-mods: title aparte, misma carpeta oot-test,
         * ini propios gondog74 para no tocar la instalacion oficial. */
        snprintf(p, sizeof(p), "%s/%s/%s", O2N_GAMES_DIR, e->d_name,
                 pid == 0x0100b21d60000000ULL ? "game-gondog74.ini"
                                              : O2N_GAME_INFO_NAME);
        if (o2n_game_info_load(gi, p) &&
            (gi->title_id == pid ||
             (pid == 0x0100b21d60000000ULL &&
              gi->title_id == 0x01003b3f305ea000ULL))) {
            o2n_strlcpy(folder, e->d_name, folder_sz);
            found = true;
        }
    }
    closedir(d);
    return found;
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
                 "No folder in %s has a %s with that title_id.\n"
                 "Upload the game with: scripts/sdftp.py push-game <profile>",
                 (unsigned long)pid, O2N_GAMES_DIR, O2N_GAME_INFO_NAME);
        message_screen("Ounce2NX " O2N_VERSION, text);
        return 0;
    }

    char path[O2N_PATH_MAX];
    snprintf(path, sizeof(path), "%s/%s/%s", O2N_GAMES_DIR, folder,
             pid == 0x0100b21d60000000ULL ? "settings-gondog74.ini"
                                          : O2N_SETTINGS_NAME);
    O2nConfig cfg;
    o2n_config_load(&cfg, path);
    o2n_config_game_defaults(&cfg, &gi);
    o2n_log_set_level(cfg.log_level);
    o2n_log(2, "OOT-GONDOG74 v1.6-rstb2 base prueba100 mods romfs + rsizetable + multiplayer UDP");
    if (pid == 0x0100b21d60000000ULL) {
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

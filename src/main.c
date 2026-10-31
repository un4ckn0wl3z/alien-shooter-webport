// Host entry point: init SDL, load the game image, run the recompiled CRT entry.
#include "host.h"
#include "netplay.h"
#include <SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h>
#endif
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif

#define GAME_ENTRY   0x0046de55u
#define APP_PTR      0x00490738u

extern char g_save_dir[512];
int g_fs_dirty;

uint32_t host_ticks(void) { return SDL_GetTicks(); }
void host_yield(void) {
#ifndef __EMSCRIPTEN__
    SDL_Delay(1);
#endif
}
void host_sleep(uint32_t ms) {
#ifndef __EMSCRIPTEN__
    if (ms > 200) ms = 200;
    SDL_Delay(ms);
#else
    (void)ms;
#endif
}

void host_shutdown(void) {
    static int done;
    if (done) return;
    done = 1;
    host_log("shutdown: guest heap used %u KB, peak %u KB\n", heap_used_bytes() >> 10, heap_peak_bytes() >> 10);
    audio_shutdown();
    SDL_Quit();
}

void host_sync_fs(void) {
#ifdef __EMSCRIPTEN__
    if (!g_fs_dirty || net_mode == NET_GUEST) return;   // an online guest's saves live in memory only
    g_fs_dirty = 0;
    EM_ASM(FS.syncfs(false, function (err) { if (err) console.log('save sync failed', err); }););
#endif
}

// one iteration of the game's main loop: app->vtbl[3](app)
static int tact_once(void) {
    uint32_t app = R32(APP_PTR);
    if (!app) return 1;
    Regs save = R;
    R.ecx = app;
    R.esp -= 4; W32(R.esp, RET_MAGIC);
    if (getenv("PORT_DUMP_PLAYERS") && host_frame_count() == (uint32_t)atoi(getenv("PORT_DUMP_PLAYERS"))) {
        static int done;
        if (!done) {
            done = 1;
            host_log("app %08x flags %08x local player %u\n", app, R32(app + 12), R32(app + 572));
            for (int i = 0; i < 4; i++) {
                uint32_t p = R32(app + 576 + 4 * i), vt = p ? R32(p) : 0;
                host_log("player %d obj %08x vtbl %08x flagman %08x +36 %08x\n", i, p, vt, p ? R32(p + 16) : 0, p ? R32(p + 36) : 0);
                if (vt) { host_log("  methods:"); for (int k = 0; k < 12; k++) host_log(" %08x", R32(vt + 4 * k)); host_log("\n"); }
                uint32_t u = p ? R32(p + 16) : 0;
                if (u) { uint32_t uvt = R32(u); host_log("  unit vtbl %08x:", uvt); for (int k = 0; k < 24; k++) host_log(" %08x", R32(uvt + 4 * k)); host_log("\n"); }
            }
        }
    }
    uint64_t t0 = SDL_GetPerformanceCounter();
    call_ind(R32(R32(app) + 12));
    uint32_t r = R.eax;
    static double acc, worst; static uint32_t n;
    double ms = (double)(SDL_GetPerformanceCounter() - t0) * 1000.0 / SDL_GetPerformanceFrequency();
    acc += ms; if (ms > worst) worst = ms;
#ifdef __EMSCRIPTEN__
    EM_ASM({ Module.tacts = (Module.tacts || 0) + 1; Module.lastTactMs = $0; }, ms);
#endif
    if (++n == 600) {
        host_log("perf: tact avg %.2f ms, worst %.1f ms, guest heap %u KB (peak %u KB)\n",
                 acc / n, worst, heap_used_bytes() >> 10, heap_peak_bytes() >> 10);
        acc = worst = 0; n = 0;
    }
    R.esp = save.esp; R.ebx = save.ebx; R.esi = save.esi; R.edi = save.edi; R.ebp = save.ebp;
    return r != 0;
}

#ifdef __EMSCRIPTEN__
static void game_exit(void) {
    host_log("game requested exit\n");
    host_sync_fs();
    emscripten_cancel_main_loop();
    EM_ASM(if (Module.onGameExit) Module.onGameExit(););
}
// Online play: the host runs the game at a fixed 60 frames per second of real time (each frame's input goes out
// as one bundle). A guest runs a frame for each bundle received: when more than a few are waiting (joining
// late, or after a hiccup) it simulates them without drawing, within a time budget per animation frame.
static int background;      // called from the page's worker timer: ticks may be far apart, so catch up more
// Pacing is what makes online play feel smooth or not:
// - a tick whose time is within 2 ms of a frame counts as one, so a 60 Hz display runs exactly one frame per
//   animation frame instead of 0, 2, 1, 0, 2 when the browser's timing jitters;
// - in the foreground at most two frames run per animation frame and time beyond that is dropped (the game
//   slows down a little in a heavy scene): a burst of several heavy frames blocks the page long enough to starve
//   the audio callback, which runs on the same thread, and shows as a jump;
// - a guest keeps a cushion of a few bundles against network jitter: after running dry it waits for three before
//   going on, takes an extra frame when more than six wait, and only far behind (joining, a long hiccup)
//   simulates without drawing.
static int paced_frames(int max) {
    static double last, acc;
    const double F = 1000.0 / 60;
    double now = emscripten_get_now();
    if (!last) last = now;
    acc += now - last; last = now;
    double cap = background ? 1000 : max * F;
    if (acc > cap) acc = cap;
    int n = 0;
    while (acc >= F - 2.0 && n < (background ? 60 : max)) { acc -= F; n++; }
    return n;
}
static int net_frames(void) {
    if (net_mode == NET_HOST) {
        int n = paced_frames(2);
        for (int i = 0; i < n; i++) if (tact_once()) return 1;
        return 0;
    }
    static int dry;
    double t0 = emscripten_get_now();
    if (net_pending() > 30) {
        net_skip_render = 1;
        while (net_pending() > 6 && emscripten_get_now() - t0 < 25) if (tact_once()) return 1;
        net_skip_render = 0;
    }
    int n = paced_frames(2);
    if (net_pending() > 6 && n < 2) n++;
    if (net_pending() == 0) dry = 1;
    if (dry && net_pending() < 3 && !background) n = 0;
    for (int i = 0; i < n && net_pending() > 0; i++) {
        dry = 0;
        if (tact_once()) return 1;
    }
    EM_ASM({ if (Module.onNetStatus) Module.onNetStatus($0, $1); }, net_pending(), net_tact());
    return 0;
}
static void em_frame(void);
// Browsers stop animation frames in hidden tabs; an online game keeps running from the page's worker timer
// (web/shell.html) so a host in the background doesn't freeze everyone else's game.
EMSCRIPTEN_KEEPALIVE void port_background_tick(void) {
    if (net_mode != NET_HOST && net_mode != NET_GUEST) return;
    background = 1;
    em_frame();
    background = 0;
}
static void em_frame(void) {
    if (net_mode == NET_HOST || net_mode == NET_GUEST) {
        if (net_frames()) { game_exit(); return; }
    } else if (tact_once()) {
        game_exit();
        return;
    }
    static uint32_t last_sync;
    uint32_t now = SDL_GetTicks();
    if (now - last_sync > 2000) { last_sync = now; host_sync_fs(); }
}
#endif

// recompiler hook: replaces the tact loop inside WinMain (0x405003..0x405012)
void host_tact_loop(void) {
    host_log("entering main loop\n");
#ifdef __EMSCRIPTEN__
    emscripten_set_main_loop(em_frame, 0, 1);
#else
    while (!tact_once()) {
        if (net_mode == NET_GUEST && !net_pending()) { host_log("netplay: replay finished at frame %u\n", net_tact()); host_shutdown(); exit(0); }
    }
    R.ecx = R32(APP_PTR);
#endif
}

void coop_init(void);
static int file_exists(const char *p) { struct stat st; return stat(p, &st) == 0; }

// ---------------------------------------------------------------- language selection
// "en" = original game text; any other code selects the translation overlay lang/<code> (Thai: "th").
extern char g_lang_dir[512];

static void lang_path(const char *code, char *out, size_t n) {
    out[0] = 0;
#ifdef __EMSCRIPTEN__
    snprintf(out, n, "/lang/%s", code);
#else
    char *base = SDL_GetBasePath();
    const char *roots[] = { base, ".", "..", "../.." };
    for (size_t i = 0; i < sizeof roots / sizeof *roots; i++) {
        if (!roots[i]) continue;
        char p[1024]; snprintf(p, sizeof p, "%s/lang/%s/strings.ini", roots[i], code);
        if (file_exists(p)) { snprintf(out, n, "%s/lang/%s", roots[i], code); break; }
        snprintf(p, sizeof p, "%s/../lang/%s/strings.ini", roots[i], code);
        if (file_exists(p)) { snprintf(out, n, "%s/../lang/%s", roots[i], code); break; }
    }
    SDL_free(base);
#endif
}

static void lang_saved(char *code, size_t n, int write) {
    char p[1024]; snprintf(p, sizeof p, "%s/language.txt", g_save_dir);
    if (write) {
#ifdef _WIN32
        _mkdir(g_save_dir);
#else
        mkdir(g_save_dir, 0777);
#endif
        FILE *f = fopen(p, "w");
        if (f) { fputs(code, f); fclose(f); g_fs_dirty = 1; }
        return;
    }
    code[0] = 0;
    FILE *f = fopen(p, "r");
    if (f) { if (fgets(code, (int)n, f)) code[strcspn(code, "\r\n ")] = 0; fclose(f); }
}

static void choose_language(const char *arg) {
    char code[32] = "";
    if (arg && *arg) snprintf(code, sizeof code, "%s", arg);
    else if (getenv("PORT_LANG")) snprintf(code, sizeof code, "%s", getenv("PORT_LANG"));
    else lang_saved(code, sizeof code, 0);
#ifndef __EMSCRIPTEN__
    if (!code[0]) {
        const SDL_MessageBoxButtonData buttons[] = {
            { SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT, 1, "\xE0\xB8\xA0\xE0\xB8\xB2\xE0\xB8\xA9\xE0\xB8\xB2\xE0\xB9\x84\xE0\xB8\x97\xE0\xB8\xA2" },  // "ภาษาไทย"
            { SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, 0, "English" },
        };
        const SDL_MessageBoxData box = { SDL_MESSAGEBOX_INFORMATION, NULL, "Alien Shooter",
            "\xE0\xB9\x80\xE0\xB8\xA5\xE0\xB8\xB7\xE0\xB8\xAD\xE0\xB8\x81\xE0\xB8\xA0\xE0\xB8\xB2\xE0\xB8\xA9\xE0\xB8\xB2 / Choose a language\n"
            "(change later with --lang th or --lang en)", 2, buttons, NULL };   // "เลือกภาษา"
        int id = 0;
        if (SDL_ShowMessageBox(&box, &id) == 0) snprintf(code, sizeof code, "%s", id == 1 ? "th" : "en");
        else snprintf(code, sizeof code, "en");
    }
#endif
    if (!code[0]) snprintf(code, sizeof code, "en");
    if (strcmp(code, "en")) {
        if (strchr(code, '/') || strchr(code, '\\')) snprintf(g_lang_dir, sizeof g_lang_dir, "%s", code);   // explicit path
        else lang_path(code, g_lang_dir, sizeof g_lang_dir);
        if (!g_lang_dir[0]) host_log("language '%s' not found, using English\n", code);
    }
    lang_saved(code, sizeof code, 1);
    host_log("language: %s (%s)\n", code, g_lang_dir[0] ? g_lang_dir : "original text");
}

// --start <mode>:<level>:<difficulty>, e.g. campaign:3:1. Modes: campaign, addon ("Fight for Life"), addon2
// ("Experiment"), survival; levels count from 1; difficulty 0 easy, 1 normal, 2 hard. It sets the registry values
// the main menu would (game type, level, difficulty) and has the game load that level instead of its logo
// (kernel32.c), skipping the logo and the menus. From the end of that level on the game goes on as usual.
static void apply_start(const char *spec) {
    void reg_set_game_value(const char *name, const char *value);
    int reg_read_game_value(const char *name, char *out, int outsz);
    int fs_resolve(const char *gp, char *out, int outsz, int for_write);
    extern char g_start_map[64];
    char mode[16] = "", map[64], buf[1024];
    int level = 1, diff = 1, type;
    if (sscanf(spec, "%15[a-z0-9]:%d:%d", mode, &level, &diff) < 1) { host_log("start: bad --start '%s'\n", spec); return; }
    if (level < 1 || level > 99) level = 1;
    if (diff < 0 || diff > 2) diff = 1;
    if (!strcmp(mode, "campaign")) { type = 0; snprintf(map, sizeof map, "maps\\level_%02d.map", level); }
    else if (!strcmp(mode, "addon")) { type = 2; snprintf(map, sizeof map, "maps\\addon\\level_%02d.map", level); }
    else if (!strcmp(mode, "addon2")) { type = 3; snprintf(map, sizeof map, "maps\\addon2\\level_%02d.map", level); }
    else if (!strcmp(mode, "survival")) { type = 1; level = -10; snprintf(map, sizeof map, "maps\\survive_01.map"); }
    else { host_log("start: unknown mode '%s'\n", mode); return; }
    if (!fs_resolve(map, buf, sizeof buf, 0)) { host_log("start: %s not found\n", map); return; }
    char v[16];
    snprintf(v, sizeof v, "%d", type); reg_set_game_value("GameType", v);
    snprintf(v, sizeof v, "%d", level); reg_set_game_value("LevelNumber", v);
    snprintf(v, sizeof v, "%d", diff); reg_set_game_value("DifficultyLevel", v);
    reg_set_game_value("PlayerScores", "0");
    if (!reg_read_game_value("PlayerMoney", buf, sizeof buf)) {   // never played here: a new game's kit, as the menu gives
        reg_set_game_value("PlayerMoney", "20");
        reg_set_game_value("PlayerWeapon1", "1");
        reg_set_game_value("PlayerAmmo1", "999999");
        reg_set_game_value("PlayerItem7", "2");
    }
    snprintf(g_start_map, sizeof g_start_map, "%s", map);
    host_log("start: %s (difficulty %d)\n", map, diff);
}

int main(int argc, char **argv) {
    // options: --lang <code>, --blood red|green, --start <mode>:<level>:<difficulty>; positional: [game dir] [save dir]
    const char *lang_arg = NULL, *blood_arg = getenv("PORT_BLOOD"), *start_arg = getenv("PORT_START"), *pos[2] = { NULL, NULL };
    int npos = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--lang") && i + 1 < argc) lang_arg = argv[++i];
        else if (!strcmp(argv[i], "--blood") && i + 1 < argc) blood_arg = argv[++i];
        else if (!strcmp(argv[i], "--start") && i + 1 < argc) start_arg = argv[++i];
        else if (npos < 2) pos[npos++] = argv[i];
    }
#ifdef __EMSCRIPTEN__
    snprintf(g_game_dir, sizeof g_game_dir, "/game");
    snprintf(g_save_dir, sizeof g_save_dir, "/save");
#else
    const char *cands[] = { pos[0], getenv("ALIENSHOOTER_DIR"), ".", "..", "../..", "../../.." };
    for (size_t i = 0; i < sizeof cands / sizeof *cands; i++) {
        if (!cands[i]) continue;
        char p[1024]; snprintf(p, sizeof p, "%s/AlienShooter.exe", cands[i]);
        if (file_exists(p)) { snprintf(g_game_dir, sizeof g_game_dir, "%s", cands[i]); break; }
    }
    if (pos[1]) snprintf(g_save_dir, sizeof g_save_dir, "%s", pos[1]);
#endif
    host_log("game dir: %s, save dir: %s\n", g_game_dir, g_save_dir);
    SDL_SetMainReady();
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_TIMER) != 0) {
        host_log("SDL_Init failed: %s\n", SDL_GetError());
        return 1;
    }
    choose_language(lang_arg);
    // The game shows green blood unless its registry value "Blood" is "1"; it has no menu option for it, so the
    // port sets it from --blood (the level script reads it at every level start).
    if (blood_arg) {
        void reg_set_game_value(const char *name, const char *value);
        int red = !strcmp(blood_arg, "red");
        reg_set_game_value("Blood", red ? "1" : "0");
        host_log("blood: %s\n", red ? "red" : "green");
    }
    if (start_arg && *start_arg) apply_start(start_arg);
    char exe[1024];
    snprintf(exe, sizeof exe, "%s/AlienShooter.exe", g_game_dir);
    if (!runtime_init(exe)) {
        host_log("Cannot load %s. Pass the game directory as the first argument.\n", exe);
        return 1;
    }
    net_init();
    coop_init();
    void profile_init(void);
    profile_init();
    runtime_run_entry(GAME_ENTRY);
    host_shutdown();
    return 0;
}

// Host entry point: init SDL, load the game image, run the recompiled CRT entry.
#include "host.h"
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
    if (!g_fs_dirty) return;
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
static void em_frame(void) {
    if (tact_once()) {
        host_log("game requested exit\n");
        host_sync_fs();
        emscripten_cancel_main_loop();
        EM_ASM(if (Module.onGameExit) Module.onGameExit(););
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
    while (!tact_once()) {}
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

int main(int argc, char **argv) {
    // options: --lang <code>; positional: [game dir] [save dir]
    const char *lang_arg = NULL, *pos[2] = { NULL, NULL };
    int npos = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--lang") && i + 1 < argc) lang_arg = argv[++i];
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
    char exe[1024];
    snprintf(exe, sizeof exe, "%s/AlienShooter.exe", g_game_dir);
    if (!runtime_init(exe)) {
        host_log("Cannot load %s. Pass the game directory as the first argument.\n", exe);
        return 1;
    }
    coop_init();
    runtime_run_entry(GAME_ENTRY);
    host_shutdown();
    return 0;
}

// Host entry point: init SDL, load the game image, run the recompiled CRT entry.
#include "host.h"
#include <SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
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

static int file_exists(const char *p) { struct stat st; return stat(p, &st) == 0; }

int main(int argc, char **argv) {
#ifdef __EMSCRIPTEN__
    snprintf(g_game_dir, sizeof g_game_dir, "/game");
    snprintf(g_save_dir, sizeof g_save_dir, "/save");
#else
    const char *cands[] = { argc > 1 ? argv[1] : NULL, getenv("ALIENSHOOTER_DIR"), ".", "..", "../..", "../../.." };
    for (size_t i = 0; i < sizeof cands / sizeof *cands; i++) {
        if (!cands[i]) continue;
        char p[1024]; snprintf(p, sizeof p, "%s/AlienShooter.exe", cands[i]);
        if (file_exists(p)) { snprintf(g_game_dir, sizeof g_game_dir, "%s", cands[i]); break; }
    }
    if (argc > 2) snprintf(g_save_dir, sizeof g_save_dir, "%s", argv[2]);
#endif
    host_log("game dir: %s, save dir: %s\n", g_game_dir, g_save_dir);
    SDL_SetMainReady();
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_TIMER) != 0) {
        host_log("SDL_Init failed: %s\n", SDL_GetError());
        return 1;
    }
    char exe[1024];
    snprintf(exe, sizeof exe, "%s/AlienShooter.exe", g_game_dir);
    if (!runtime_init(exe)) {
        host_log("Cannot load %s. Pass the game directory as the first argument.\n", exe);
        return 1;
    }
    runtime_run_entry(GAME_ENTRY);
    host_shutdown();
    return 0;
}

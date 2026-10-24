// Co-op: up to 4 players. Player 1 is the local (host) player; players 2-4 are remote guests.
//
// The engine keeps 4 player objects at app+576 (one per army). Each has a hero ("flagman", +16) and a virtual
// Control(input*) method (vtable index 6, 0x43EA10) that drives the hero from an input state laid out like
// app+592. Every frame the engine calls Control for all four players with the local input; players without a
// hero ignore it. So a guest only needs its player object to own a hero (spawned next to the host's, the way
// the level script spawns the player) and its Control call to receive the guest's input instead.
//
// Input state (32 bytes): +0 flags (0x80 left, 0x100 right, 0x400 up, 0x200 down, 0x4000 fire, 0x8000 move to
// cursor, 0x21 left button, 0x44 right button), +4 wheel, +8/+12 cursor world x/y, +16/+20 cursor screen x/y,
// +24 last char, +28 last key.
#include "host.h"
#include "coop.h"
#include <stdio.h>
#include <stdlib.h>
#include <math.h>

#define APP_PTR        0x00490738u
#define CONTROL_FN     0x0043EA10u
#define VID_LOOKUP_FN  0x00405A90u   // app->GetVid(nvid)
#define SET_FLAGMAN_FN 0x0040E600u   // app->SetFlagman(army, unit)
#define HERO_VID       9             // nvid of the soldier the level scripts spawn for the player

#define ACT_CHANGE_COOR    63
#define ACT_GET_PERCENT_HP 89
#define ACT_GET_ARMY       96

typedef struct {
    int active;
    char name[48];
    CoopInput in;
    uint32_t input;          // guest memory input state
    uint32_t dead_since;     // frame the hero died (0 = alive)
    uint32_t hero;           // last hero seen
    float camx, camy;        // this player's camera (top-left, world) when per-player views are on
} Slot;

static Slot slots[COOP_MAX_PLAYERS];
static char local_name[48] = "P1";
static GFunc orig_control;
static int test_mode, test_players;
static int per_player_views;   // render one view per player (web default; PORT_COOP_SPLIT=1 natively)
static int views_active(void) { return per_player_views && coop_player_count() > 1; }

static uint32_t app_obj(void) { return R32(APP_PTR); }
static uint32_t player_obj(int i) { uint32_t app = app_obj(); return app ? R32(app + 576 + 4 * i) : 0; }
static uint32_t flagman(int i) { uint32_t p = player_obj(i); return p ? R32(p + 16) : 0; }
static uint32_t fbits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static uint32_t unit_action(uint32_t unit, uint32_t act, uint32_t a, uint32_t b, uint32_t c) {
    return guest_call_this(R32(R32(unit) + 4), unit, 4, act, a, b, c);
}

static int bal_dirty(void);
static void balance_enemies(void);
uint32_t d3d_backbuffer_size(void);

uint32_t coop_hero(int player) { return flagman(player); }
int coop_player_count(void) {
    int n = 1;
    for (int i = 1; i < COOP_MAX_PLAYERS; i++) if (slots[i].active) n++;
    return n;
}
const char *coop_player_name(int i) { return i == 0 ? local_name : slots[i].name; }

static void spawn_hero(int slot) {
    uint32_t app = app_obj(), h0 = flagman(0);
    if (!app || !h0) return;
    static const float off[COOP_MAX_PLAYERS][2] = { {0, 0}, {40, 20}, {-40, 20}, {0, 40} };
    float x = (float)F32(h0 + 48) + off[slot][0], y = (float)F32(h0 + 52) + off[slot][1], z = (float)F32(h0 + 56);
    uint32_t vid = guest_call_this(VID_LOOKUP_FN, app, 1, HERO_VID);
    if (!vid) return;
    uint32_t unit = guest_call_this(R32(R32(app) + 32), app, 6, vid, fbits(x), fbits(y), fbits(z), 0u, 0u);
    if (!unit) { host_log("coop: could not create a hero for player %d\n", slot + 1); return; }
    guest_call_this(SET_FLAGMAN_FN, app, 2, (uint32_t)slot, unit);
    slots[slot].hero = unit;
    slots[slot].dead_since = 0;
    host_log("coop: player %d (%s) hero %08x at %.0f,%.0f army %u (host army %u)\n", slot + 1, slots[slot].name, unit,
             x, y, unit_action(unit, ACT_GET_ARMY, 0, 0, 0), unit_action(h0, ACT_GET_ARMY, 0, 0, 0));
}

// keep guests' heroes alive and on the host's screen (the camera follows the host)
static void manage_slot(int s) {
    Slot *sl = &slots[s];
    uint32_t h = flagman(s), h0 = flagman(0), app = app_obj();
    uint32_t now = host_frame_count();
    // The engine clears a player's flagman when its hero dies. A guest that had a hero waits ~3 s before
    // respawning next to the host; a guest that never had one (just joined, or a new map) spawns at once.
    if (!h || h != sl->hero) {
        if (sl->hero && !sl->dead_since) { sl->dead_since = now ? now : 1; host_log("coop: player %d died\n", s + 1); }
        if (!h0 || !app) return;
        if (!sl->dead_since || now - sl->dead_since > 180) spawn_hero(s);
        return;
    }
    if (!h0 || !app) return;
    if (views_active()) {
        // with their own camera a guest may roam freely; only a dying hero needs attention
        if ((int32_t)unit_action(h, ACT_GET_PERCENT_HP, 0, 0, 0) <= 0) {
            if (!sl->dead_since) { sl->dead_since = now ? now : 1; host_log("coop: player %d died\n", s + 1); }
            if (now - sl->dead_since > 180) spawn_hero(s);
        }
        return;
    }
    if ((int32_t)unit_action(h, ACT_GET_PERCENT_HP, 0, 0, 0) <= 0) {
        // a guest's dead hero stays linked to its player object; respawn it next to the host after ~3 s
        if (!sl->dead_since) { sl->dead_since = now ? now : 1; host_log("coop: player %d died\n", s + 1); }
        if (now - sl->dead_since > 180) spawn_hero(s);
        return;
    }
    // The camera follows the host, so guests are held inside the screen by an invisible wall at its edges.
    // A hero far outside (after a respawn or a camera jump at level start) is brought next to the host instead.
    uint32_t sz = d3d_backbuffer_size();
    float W = sz >> 16 ? (float)(sz >> 16) : 640, H = sz & 0xffff ? (float)(sz & 0xffff) : 480;
    float camx = (float)F32(app + 80), camy = (float)F32(app + 84), z = (float)F32(h + 56);
    float sx = (float)F32(h + 48) - camx, sy = (float)F32(h + 52) - z - camy;
    if (sx < -250 || sx > W + 250 || sy < -250 || sy > H + 250) {
        unit_action(h, ACT_CHANGE_COOR, (uint32_t)(int)(F32(h0 + 48) + 30), (uint32_t)(int)(F32(h0 + 52) + 30), (uint32_t)(int)F32(h0 + 56));
    } else {
        float cx = sx < 16 ? 16 : sx > W - 16 ? W - 16 : sx, cy = sy < 48 ? 48 : sy > H - 12 ? H - 12 : sy;
        if (cx != sx || cy != sy)
            unit_action(h, ACT_CHANGE_COOR, (uint32_t)(int)(cx + camx), (uint32_t)(int)(cy + camy + z), (uint32_t)(int)z);
    }
}

static void fill_input(int s) {
    Slot *sl = &slots[s];
    uint32_t app = app_obj();
    float camx = (float)F32(app + 80), camy = (float)F32(app + 84);
    CoopInput in = sl->in;
    if (views_active() && (sl->camx || sl->camy)) { camx = sl->camx; camy = sl->camy; }
    if (test_mode) {
        // scripted test pattern: walk right/left and fire ahead of the hero
        uint32_t f = host_frame_count() + 37 * s, h = flagman(s);
        in.flags = ((f / 120) % 2 ? 0x100 : 0x80) | ((f / 60) % 2 ? 0x4000 | 0x21 : 0);
        if (h) { in.x = (int)(F32(h + 48) - camx) + (s == 2 ? -150 : 150); in.y = (int)(F32(h + 52) - camy); }
    }
    W32(sl->input + 0, in.flags);
    W32(sl->input + 4, 0);
    WF32(sl->input + 8, in.x + camx);
    WF32(sl->input + 12, in.y + camy);
    WF32(sl->input + 16, (float)in.x);
    WF32(sl->input + 20, (float)in.y);
    W32(sl->input + 24, in.chr);
    W32(sl->input + 28, in.key);
    sl->in.chr = sl->in.key = 0;     // key presses are one-shot events
}

// Test harness: PORT_TEST_SCRIPT="frame:cmd[:args];..." run in the engine's own update, commands:
//   tp:P:x,y   move player P's hero (0 = host) to world x,y      kill:P   deal lethal damage to player P's hero
//   join:S     bot joins slot S (1..3)                          leave:S  slot S leaves
#define ACT_DAMAGE 85
static void run_test_script(void) {
    static char *spec; static int init;
    if (!init) { init = 1; const char *e = getenv("PORT_TEST_SCRIPT"); if (e) spec = strdup(e); }
    if (!spec) return;
    static uint32_t last = 0xffffffffu;
    uint32_t fr = host_frame_count();
    if (fr == last) return;
    last = fr;
    if (getenv("PORT_TEST_WATCH")) {
        unsigned a = 0, b = 0;
        sscanf(getenv("PORT_TEST_WATCH"), "%u,%u", &a, &b);
        uint32_t app = app_obj();
        if (fr >= a && fr <= b) host_log("watch @%u: key %08x vk %08x flags %08x flagman0 %08x\n", fr, R32(app + 616), R32(app + 620), R32(app + 592), flagman(0));
    }
    char *copy = strdup(spec);
    for (char *tok = strtok(copy, ";"); tok; tok = strtok(NULL, ";")) {
        unsigned f; char cmd[16] = ""; int p = 0, x = 0, y = 0;
        if (sscanf(tok, "%u:%15[^:]:%d:%d,%d", &f, cmd, &p, &x, &y) < 2 || f != fr) continue;
        uint32_t h = (p >= 0 && p < COOP_MAX_PLAYERS) ? flagman(p) : 0;
        if (!strcmp(cmd, "tp") && h) unit_action(h, ACT_CHANGE_COOR, (uint32_t)x, (uint32_t)y, (uint32_t)(int)F32(h + 56));
        else if (!strcmp(cmd, "kill") && h) unit_action(h, ACT_DAMAGE, 999999u, 0u, 0u);
        else if (!strcmp(cmd, "join")) coop_set_slot(p, 1, p == 1 ? "BOT 2" : p == 2 ? "BOT 3" : "BOT 4");
        else if (!strcmp(cmd, "leave")) coop_set_slot(p, 0, NULL);
        host_log("test @%u: %s %d (hero %08x)\n", fr, cmd, p, h);
    }
    free(copy);
}

static void control_wrapper(void) {
    uint32_t self = R.ecx;
    if (self == player_obj(0)) { run_test_script(); R.ecx = self; }
    if (self == player_obj(0) && getenv("PORT_COOP_NETTEST") && host_frame_count() > (uint32_t)atoi(getenv("PORT_COOP_NETTEST"))) {
        // exercise the network input path natively: join slot 1 and hold "right + fire"
        void coop_net_input(int, int, int, int, int, int);
        if (!slots[1].active) coop_set_slot(1, 1, "NET TEST");
        coop_net_input(1, 0x100 | 0x4000 | 0x21, 60000, 30000, 0, 0);
        R.ecx = self;
    }
    if (self == player_obj(0)) {
        if (test_mode && host_frame_count() > (uint32_t)test_mode)
            for (int s = 1; s <= test_players; s++) if (!slots[s].active) coop_set_slot(s, 1, s == 1 ? "BOT 2" : s == 2 ? "BOT 3" : "BOT 4");
        for (int s = 1; s < COOP_MAX_PLAYERS; s++) if (slots[s].active) manage_slot(s);
        if (coop_player_count() > 1 || bal_dirty()) { if (host_frame_count() % 15 == 0) balance_enemies(); }
    } else {
        for (int s = 1; s < COOP_MAX_PLAYERS; s++) {
            if (self == player_obj(s) && slots[s].active && flagman(s)) {
                fill_input(s);
                W32(R.esp + 4, slots[s].input);    // this call drives the guest's hero
            }
        }
    }
    R.ecx = self;     // guest calls made above (spawning, actions) clobber ecx, which carries `this`
    orig_control();
}

void coop_set_input(int slot, const CoopInput *in) { if (slot > 0 && slot < COOP_MAX_PLAYERS) slots[slot].in = *in; }
void coop_set_slot(int slot, int active, const char *name) {
    if (slot <= 0 || slot >= COOP_MAX_PLAYERS) return;
    Slot *sl = &slots[slot];
    if (name) snprintf(sl->name, sizeof sl->name, "%s", name);
    if (active == sl->active) return;
    host_log("coop: player %d %s %s\n", slot + 1, sl->name, active ? "joined" : "left");
    sl->active = active;
    memset(&sl->in, 0, sizeof sl->in);
    if (!active) {
        // park the hero far away and release it from the player object
        uint32_t h = flagman(slot), app = app_obj();
        if (h && app) {
            unit_action(h, ACT_CHANGE_COOR, 0, 0, 0);
            guest_call_this(SET_FLAGMAN_FN, app, 2, (uint32_t)slot, 0u);
        }
        sl->hero = 0;
    }
}
void coop_set_local_name(const char *name) { snprintf(local_name, sizeof local_name, "%s", name); }

// screen position of a player's hero label (above the head); returns 0 when there is no hero
int coop_label_pos(int i, float *x, float *y, int *hp_percent) {
    uint32_t h = flagman(i), app = app_obj();
    if (!h || !app || (i > 0 && !slots[i].active)) return 0;
    *x = (float)(F32(h + 48) - F32(app + 80));
    *y = (float)(F32(h + 52) - F32(h + 56) - F32(app + 84)) - 62.0f;
    int hp = (int32_t)unit_action(h, ACT_GET_PERCENT_HP, 0, 0, 0);
    *hp_percent = hp < 0 ? 0 : hp > 100 ? 100 : hp;
    return 1;
}

// ---------------------------------------------------------------- balance
// More players means more firepower, so enemies get more health: x1.75 / x2.5 / x3.25 for 2 / 3 / 4 players.
// Each enemy's applied factor is remembered by its unit id, so joins and leaves rescale health smoothly.
#define UNIT_LIST_PTR 0x00492B6Cu     // world object; +52 = unit array (count at +4, items at +12)
#define ACT_GET_HP    87
#define ACT_SET_HP    88
#define BAL_TABLE     8192
static struct { uint32_t id, unit; uint16_t k; } bal[BAL_TABLE];
static int coop_balance_on = 1;

static uint16_t factor_for(int players) { return (uint16_t)(100 + 75 * (players - 1)); }

static int last_count = 1;
static int bal_dirty(void) { return last_count != coop_player_count(); }
static void balance_enemies(void) {
    last_count = coop_player_count();
    uint32_t world = R32(UNIT_LIST_PTR);
    if (!world || !coop_balance_on) return;
    uint32_t list = world + 52, n = R32(list + 4), arr = R32(list + 12);
    if (!arr || n > 100000) return;
    if (n > BAL_TABLE / 2) n = BAL_TABLE / 2;
    uint16_t want = factor_for(coop_player_count());
    int scaled = 0;
    // The table is rebuilt from the units alive now, so dead units drop out. A unit is identified by its address
    // plus its sprite type (+28), which also catches a freed slot being reused by a different kind of unit.
    static struct { uint32_t id, unit; uint16_t k; } next[BAL_TABLE];
    memset(next, 0, sizeof next);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t u = R32(arr + 4 * i);
        if (!u || u >= GUEST_SIZE) continue;
        uint32_t id = R32(u + 28);
        uint32_t h = ((u >> 4) * 2654435761u) & (BAL_TABLE - 1), hs = h;
        while (bal[hs].unit && !(bal[hs].id == id && bal[hs].unit == u)) hs = (hs + 1) & (BAL_TABLE - 1);
        uint16_t have = bal[hs].unit ? bal[hs].k : 100;
        uint16_t k = have;
        if (have != want) {
            if (unit_action(u, ACT_GET_ARMY, 0, 0, 0) != 0) {
                int32_t hp = (int32_t)unit_action(u, ACT_GET_HP, 0, 0, 0);
                if (hp > 0) {
                    int32_t nhp = (int32_t)((int64_t)hp * want / have);
                    if (nhp < 1) nhp = 1;
                    unit_action(u, ACT_SET_HP, (uint32_t)nhp, 0, 0);
                    scaled++;
                }
            }
            k = want;
        }
        uint32_t ns = h;
        while (next[ns].unit) ns = (ns + 1) & (BAL_TABLE - 1);
        next[ns].id = id; next[ns].unit = u; next[ns].k = k;
    }
    memcpy(bal, next, sizeof bal);
    if (scaled) host_log("coop: rescaled %d enemies to x%.2f health for %d players\n", scaled, want / 100.0, coop_player_count());
}

// ---------------------------------------------------------------- labels
int text_render(const char *utf8, float px_height, const uint8_t rgb[3], uint8_t **out, int *ow, int *oh);
unsigned d3d_texture_from_rgba(unsigned old, const uint8_t *rgba, int w, int h);
void d3d_draw_overlay(unsigned tex, float x0, float y0, float x1, float y1, float r, float g, float b, float a);

static const uint8_t player_rgb[COOP_MAX_PLAYERS][3] = { {130, 230, 90}, {90, 170, 255}, {255, 210, 70}, {255, 110, 100} };
static struct { char text[64]; unsigned tex; int w, h; } label[COOP_MAX_PLAYERS];

void coop_draw_overlay(void) {
    if (coop_player_count() < 2) return;
    for (int i = 0; i < COOP_MAX_PLAYERS; i++) {
        float x, y; int hp;
        if (!coop_label_pos(i, &x, &y, &hp)) continue;
        char text[64];
        snprintf(text, sizeof text, "P%d %s", i + 1, coop_player_name(i));
        if (strcmp(text, label[i].text) || !label[i].tex) {
            uint8_t *img; int w, h;
            if (!text_render(text, 12.0f, player_rgb[i], &img, &w, &h)) return;
            label[i].tex = d3d_texture_from_rgba(label[i].tex, img, w, h);
            label[i].w = w; label[i].h = h;
            snprintf(label[i].text, sizeof label[i].text, "%s", text);
            free(img);
        }
        float lx = floorf(x - label[i].w / 2.0f), ly = floorf(y - label[i].h);
        d3d_draw_overlay(label[i].tex, lx, ly, lx + label[i].w, ly + label[i].h, 1, 1, 1, 1);
        // health bar under the name
        float bw = 30, bx = floorf(x - bw / 2), by = ly + label[i].h;
        d3d_draw_overlay(0, bx - 1, by - 1, bx + bw + 1, by + 3, 0, 0, 0, 0.7f);
        d3d_draw_overlay(0, bx, by, bx + bw * hp / 100.0f, by + 2,
                         player_rgb[i][0] / 255.0f, player_rgb[i][1] / 255.0f, player_rgb[i][2] / 255.0f, 1);
    }
}

// ---------------------------------------------------------------- per-player cameras
// recompiler hook at 0x4056d6 in the frame driver: "call 0x430870" (render the frame, ecx = graphics object,
// one stack argument). With guests present and per-player views on, the frame is rendered once per player:
// for each guest the camera (and the screen-attached HUD sprites, which SetPosition moves with it) is centred on
// that guest's hero and the engine's local-player index switched to them; each Present is captured into that
// player's view and the views are composed into a grid. The host's camera is restored exactly afterwards.
#define RENDER_FN     0x00430870u
#define SET_CAMERA_FN 0x0040BC20u   // app->SetPosition(centre x, centre y, flags); 0x10000000 = no map clamp
#define GFX_PTR_      0x004B2C64u
void d3d_set_view_grid(int cols);
void d3d_snapshot_view(int k);
void d3d_clear_view(int k);
void d3d_compose_views(void);
void host_render_views(void) {
    uint32_t gfx = R.ecx, arg = R32(R.esp), app = app_obj();
    int multi = views_active() && app;
    d3d_set_view_grid(multi ? 2 : 1);
    if (!multi) {
        guest_call_this(RENDER_FN, gfx, 1, arg);
        R.esp += 4;
        return;
    }
    guest_call_this(RENDER_FN, gfx, 1, arg);
    coop_draw_overlay();
    d3d_snapshot_view(0);
    uint32_t g = R32(GFX_PTR_);
    float scr_w = (float)F32(g + 576), scr_h = (float)F32(g + 580);
    float camx = (float)F32(app + 80), camy = (float)F32(app + 84);
    uint32_t local = R32(app + 572);
    for (int s = 1; s < COOP_MAX_PLAYERS; s++) {
        uint32_t h = flagman(s);
        if (!slots[s].active || !h) { d3d_clear_view(s); continue; }
        float hx = (float)F32(h + 48), hy = (float)(F32(h + 52) - F32(h + 56));
        W32(app + 572, (uint32_t)s);
        guest_call_this(SET_CAMERA_FN, app, 3, fbits(hx), fbits(hy), 0u);
        slots[s].camx = (float)F32(app + 80); slots[s].camy = (float)F32(app + 84);
        guest_call_this(RENDER_FN, gfx, 1, arg);
        coop_draw_overlay();
        d3d_snapshot_view(s);
    }
    guest_call_this(SET_CAMERA_FN, app, 3, fbits(camx + scr_w * 0.5f), fbits(camy + scr_h * 0.5f), 0x10000000u);
    W32(app + 572, local);
    R.esp += 4;                   // the render call is __thiscall with one stack argument
}

void coop_init(void) {
#ifdef __EMSCRIPTEN__
    per_player_views = 1;
#else
    per_player_views = getenv("PORT_COOP_SPLIT") != NULL;
#endif
    coop_balance_on = getenv("PORT_COOP_NO_BALANCE") == NULL;
    orig_control = host_override(CONTROL_FN, control_wrapper);
    for (int s = 0; s < COOP_MAX_PLAYERS; s++) slots[s].input = guest_static_alloc(64);
    const char *t = getenv("PORT_COOP_TEST");     // "frame[,players]": bots join after that frame
    if (t) {
        test_mode = atoi(t) > 0 ? atoi(t) : 1;
        const char *c = strchr(t, ',');
        test_players = c ? atoi(c + 1) : 1;
        if (test_players < 1) test_players = 1;
        if (test_players > COOP_MAX_PLAYERS - 1) test_players = COOP_MAX_PLAYERS - 1;
    }
}

// recompiler hook at 0x43eae8 inside Control(): "call 0x42e2c0" (process the player's on-screen message queue,
// ecx = player+40). The queues of players 2-4 are never set up by the engine, so they are skipped.
void host_player_messages(void) {
    uint32_t q = R.ecx, player = q - 40;
    for (int s = 1; s < COOP_MAX_PLAYERS; s++) {
        if (player == player_obj(s)) {
            static int logged;
            if (!logged && R32(q + 760)) { logged = 1; host_log("coop: skipping message queue of player %d (count %u, array %08x)\n", s + 1, R32(q + 760), R32(q + 768)); }
            return;
        }
    }
    guest_call_this(0x0042E2C0u, q, 0);
}

// ---------------------------------------------------------------- calls from the web page (host side of co-op)
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#define COOP_EXPORT EMSCRIPTEN_KEEPALIVE
#else
#define COOP_EXPORT
#endif
uint32_t d3d_backbuffer_size(void);

COOP_EXPORT void coop_net_join(int slot, const char *name) { coop_set_slot(slot, 1, name); }
COOP_EXPORT void coop_net_leave(int slot) { coop_set_slot(slot, 0, NULL); }
COOP_EXPORT void coop_net_set_local_name(const char *name) { coop_set_local_name(name); }
// nx/ny: cursor position over the streamed picture, 0..65535. key/chr: a key pressed since the last message.
COOP_EXPORT void coop_net_input(int slot, int flags, int nx, int ny, int chr, int key) {
    if (slot <= 0 || slot >= COOP_MAX_PLAYERS) return;
    uint32_t sz = d3d_backbuffer_size();
    int w = sz >> 16 ? (int)(sz >> 16) : 640, h = sz & 0xffff ? (int)(sz & 0xffff) : 480;
    CoopInput in = slots[slot].in;
    in.flags = (uint32_t)flags;
    in.x = (int)((int64_t)nx * w / 65536);
    in.y = (int)((int64_t)ny * h / 65536);
    if (key) { in.key = (uint32_t)key; in.chr = (uint32_t)chr; }   // kept until the next frame consumes it
    slots[slot].in = in;
}

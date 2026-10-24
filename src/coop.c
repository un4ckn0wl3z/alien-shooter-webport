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
#include <ctype.h>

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

// ---------------------------------------------------------------- per-player weapons
// A hero's weapon is its child unit (+64), whose type is the weapon type (vid nvid 10 + slot). But the slot the
// engine treats as "current" lives in the hero *type* (vid+92, VID_LINK), which every soldier of type 9 shares:
// weapon selection refuses to switch unless the child's type equals that link, and ACT_GET_AMMO/ACT_ADD_AMMO use
// it to tell the live ammo counter from the stored ones. With one link for four heroes, only one player could
// switch weapons and ammo pickups went to the wrong slot. So before the engine acts for a guest's hero the link is
// pointed at that hero's own weapon, and afterwards put back to the host's, which the status bar script reads.
#define HERO_ACTION_FN 0x00454800u   // soldier Action(act, a, b, c), vtable slot 1
#define MAX_AMMO_FN    0x0043A200u   // vid->MaxAmmo() (VID_AMMO); 999999 = unlimited
static GFunc orig_hero_action;
static uint32_t host_weapon;          // the host hero's weapon type, kept while the host is dead

static uint32_t vid_ptr(uint32_t nvid) {
    uint32_t app = app_obj();
    return app && nvid < R32(app + 692) ? R32(app + 696 + 4 * nvid) : 0;
}
static uint32_t weapon_type(uint32_t hero) { uint32_t w = hero ? R32(hero + 64) : 0; return w ? R32(w + 28) : 0; }
static void link_weapon(uint32_t type) { uint32_t t = vid_ptr(HERO_VID); if (t && type) W32(t + 92, type); }
static void link_host_weapon(void) {
    uint32_t w = weapon_type(flagman(0));
    if (w) host_weapon = w;
    link_weapon(host_weapon);
}
static int is_guest_hero(uint32_t unit) {
    for (int s = 1; s < COOP_MAX_PLAYERS; s++) if (slots[s].active && unit && unit == flagman(s)) return 1;
    return 0;
}
static void hero_action_wrapper(void) {
    uint32_t self = R.ecx, t = vid_ptr(HERO_VID), w = is_guest_hero(self) ? weapon_type(self) : 0;
    if (!t || !w) { orig_hero_action(); return; }
    uint32_t old = R32(t + 92);
    W32(t + 92, w);
    orig_hero_action();
    W32(t + 92, old);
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
        else if (!strcmp(cmd, "give") && h) { unit_action(h, 54 /*ACT_ADD_ITEM*/, (uint32_t)(260 + x), 0, 0); unit_action(h, 93 /*ACT_ADD_AMMO*/, 500u, (uint32_t)x, 0); }
        else if (!strcmp(cmd, "gkey") && p > 0 && p < COOP_MAX_PLAYERS) { slots[p].in.key = (uint32_t)x; slots[p].in.chr = (uint32_t)x; }
        else if (!strcmp(cmd, "weapons")) {
            uint32_t vid9 = guest_call_this(VID_LOOKUP_FN, app_obj(), 1, HERO_VID), link = vid9 ? R32(vid9 + 92) : 0;
            host_log("weapons: hero type link %08x (nvid %d)", link, link ? (int)R32(link + 4) : -1);
            for (int i = 0; i < COOP_MAX_PLAYERS; i++) {
                uint32_t u = flagman(i), c = u ? R32(u + 64) : 0, cv = c ? R32(c + 28) : 0;
                host_log("  P%d child %08x nvid %d", i + 1, c, cv ? (int)R32(cv + 4) : -1);
                if (!u) continue;
                uint32_t inv = R32(u + 104), n = inv ? R32(inv + 48) : 0, arr = inv ? R32(inv + 56) : 0;
                host_log(" items:");
                for (uint32_t k = 0; k < n && k < 40; k++) host_log(" %d", (int)R32(arr + 4 * k));
                host_log(" ammo:");
                for (int k = 0; k < 10; k++) host_log(" %d", (int)unit_action(u, 92, (uint32_t)k, 0, 0));
                host_log("\n");
            }
            uint32_t app = app_obj(), cnt = R32(app + 628), arr = R32(app + 636);
            host_log("screen sprites: %u\n", cnt);
            for (uint32_t k = 0; k < cnt && k < 200; k++) {
                uint32_t sp = R32(arr + 4 * k), v = R32(sp + 28);
                host_log("  %08x nvid %d at %.0f,%.0f,%.0f\n", sp, v ? (int)R32(v + 4) : -1, F32(sp + 48), F32(sp + 52), F32(sp + 56));
            }
        }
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
    uint32_t hero = 0;
    for (int i = 0; i < COOP_MAX_PLAYERS; i++) if (self == player_obj(i)) hero = flagman(i);
    if (hero && hero != flagman(0)) link_weapon(weapon_type(hero));
    R.ecx = self;     // guest calls made above (spawning, actions) clobber ecx, which carries `this`
    orig_control();
    if (hero && hero != flagman(0)) link_host_weapon();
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
        sl->camx = sl->camy = 0;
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

// ---------------------------------------------------------------- guest HUD
// In a guest's view the status bar parts that belong to the local player (health, weapon column, ammo, armour)
// are hidden for that render pass, and the guest's own health, weapon and ammo are drawn in their place. The top
// bar (score, lives, items) is shared by the team and stays.
#define GFX_PTR_HUD 0x004B2C64u
#define CURSOR_PTR 0x005DA550u       // the mouse cursor sprite, moved with the camera like the status bar
#define UNIT_HIDDEN 0x10000u         // unit+40 flag set by ACT_SET_INVISIBLE
static int view_player;              // whose view is being rendered (0 = host)
static uint32_t hud_hidden[96][2];   // sprite, saved flags
static int hud_nhidden;

static int hud_part_is_personal(uint32_t sp) {
    uint32_t v = R32(sp + 28);
    if (!v) return 0;
    int nvid = (int)R32(v + 4);
    if (nvid == 710 || nvid == 741 || nvid == 745 || (nvid >= 724 && nvid <= 726)) return 1;   // weapons, ammo, health, armour
    return nvid < 10 && F32(sp + 56) >= 500;    // the numbers drawn on those panels sit above them (z >= 500)
}
static void hide_sprite(uint32_t sp) {
    if (!sp || hud_nhidden >= 96) return;
    hud_hidden[hud_nhidden][0] = sp;
    hud_hidden[hud_nhidden][1] = R32(sp + 40);
    hud_nhidden++;
    W32(sp + 40, R32(sp + 40) | UNIT_HIDDEN);
}
static void hide_personal_hud(void) {
    uint32_t app = app_obj(), n = R32(app + 628), arr = R32(app + 636);
    hud_nhidden = 0;
    for (uint32_t k = 0; arr && k < n && k < 200; k++) {
        uint32_t sp = R32(arr + 4 * k);
        if (sp && hud_part_is_personal(sp)) hide_sprite(sp);
    }
    hide_sprite(R32(CURSOR_PTR));                 // the host's mouse cursor; a guest sees their own
}
static void restore_hud(void) {
    while (hud_nhidden > 0) { hud_nhidden--; W32(hud_hidden[hud_nhidden][0] + 40, hud_hidden[hud_nhidden][1]); }
}

// rendered text, cached by content (numbers change often, so the least recently used entry is reused)
typedef struct { char key[160]; unsigned tex; int w, h; uint32_t used; } TextTex;
static TextTex text_cache[48];
static const TextTex *text_tex(const char *s, float px, const uint8_t rgb[3]) {
    static uint32_t tick;
    char key[160];
    snprintf(key, sizeof key, "%02x%02x%02x%.0f|%s", rgb[0], rgb[1], rgb[2], px, s);
    TextTex *lru = &text_cache[0];
    tick++;
    for (int i = 0; i < (int)(sizeof text_cache / sizeof *text_cache); i++) {
        TextTex *t = &text_cache[i];
        if (t->tex && !strcmp(t->key, key)) { t->used = tick; return t; }
        if (t->used < lru->used) lru = t;
    }
    uint8_t *img; int w, h;
    if (!text_render(s, px, rgb, &img, &w, &h)) return NULL;
    lru->tex = d3d_texture_from_rgba(lru->tex, img, w, h);
    free(img);
    lru->w = w; lru->h = h; lru->used = tick;
    snprintf(lru->key, sizeof lru->key, "%s", key);
    return lru;
}
// draws text with its left edge (align 0), centre (1) or right edge (2) at x and its top at y; returns the width
static int draw_text(float x, float y, const char *s, float px, const uint8_t rgb[3], int align) {
    const TextTex *t = text_tex(s, px, rgb);
    if (!t) return 0;
    x = floorf(x - (align == 1 ? t->w / 2.0f : align == 2 ? (float)t->w : 0));
    y = floorf(y);
    d3d_draw_overlay(t->tex, x, y, x + t->w, y + t->h, 1, 1, 1, 1);
    return t->w;
}
static void draw_panel(float x0, float y0, float x1, float y1, const uint8_t rgb[3]) {
    d3d_draw_overlay(0, x0, y0, x1, y1, 0.03f, 0.035f, 0.045f, 0.72f);
    d3d_draw_overlay(0, x0, y0, x0 + 2, y1, rgb[0] / 255.0f, rgb[1] / 255.0f, rgb[2] / 255.0f, 0.95f);
}
static void draw_bar(float x0, float y0, float x1, float y1, float frac, const uint8_t rgb[3]) {
    if (frac < 0) frac = 0;
    if (frac > 1) frac = 1;
    d3d_draw_overlay(0, x0, y0, x1, y1, 0, 0, 0, 0.6f);
    d3d_draw_overlay(0, x0, y0, x0 + (x1 - x0) * frac, y1, rgb[0] / 255.0f, rgb[1] / 255.0f, rgb[2] / 255.0f, 1);
}

static int lang_is_thai(void) { extern char g_lang_dir[512]; return strstr(g_lang_dir, "th") != NULL; }

// weapon names from strings.ini [items] Item260+slot ("WEAPON: shotgun"), as UTF-8
static const char *weapon_name(int slot) {
    static char names[10][96]; static int loaded[10], loaded_thai[10];
    if (slot < 0 || slot > 9) return "";
    int thai = lang_is_thai();
    if (loaded[slot] && loaded_thai[slot] == thai) return names[slot];
    loaded[slot] = 1; loaded_thai[slot] = thai;
    char key[16], raw[256];
    snprintf(key, sizeof key, "Item%d", 260 + slot);
    if (!ini_get("Strings.ini", "items", key, raw, sizeof raw)) {
        // the pistol (slot 1) is never sold, so it has no name in the game's text
        snprintf(names[slot], sizeof names[slot], "%s", slot == 1 ? (thai ? "ปืนพก" : "PISTOL") : "?");
        return names[slot];
    }
    const char *s = strchr(raw, ':');
    s = s ? s + 1 : raw;
    while (*s == ' ') s++;
    char *o = names[slot], *end = names[slot] + sizeof names[slot] - 4;
    for (; *s && o < end; s++) {
        uint8_t c = (uint8_t)*s;
        if (thai && c >= 0xA1 && c <= 0xFB) {        // TIS-620 -> U+0E01..U+0E5B
            unsigned u = 0x0E00 + (c - 0xA0);
            *o++ = (char)(0xE0 | (u >> 12)); *o++ = (char)(0x80 | ((u >> 6) & 0x3F)); *o++ = (char)(0x80 | (u & 0x3F));
        } else if (c < 0x80) {
            *o++ = (char)toupper(c);
        }
    }
    *o = 0;
    return names[slot];
}

#define ACT_GET_HP_    87
#define ACT_HAVE_ITEM  56
#define ACT_GET_AMMO   92
static void draw_guest_hud(int s) {
    uint32_t g = R32(GFX_PTR_HUD), h = flagman(s);
    float W = g ? (float)F32(g + 576) : 640, H = g ? (float)F32(g + 580) : 480;
    const uint8_t *col = player_rgb[s];
    static const uint8_t white[3] = {235, 238, 242}, grey[3] = {120, 126, 134}, red[3] = {235, 70, 60};
    int thai = lang_is_thai();
    char buf[64];

    // health, bottom left
    float x0 = 8, y1 = H - 8, y0 = y1 - 40, x1 = x0 + 150;
    draw_panel(x0, y0, x1, y1, col);
    int hp = h ? (int32_t)unit_action(h, ACT_GET_HP_, 0, 0, 0) : 0;
    int pct = h ? (int32_t)unit_action(h, ACT_GET_PERCENT_HP, 0, 0, 0) : 0;
    if (!h || hp <= 0) {
        uint32_t since = slots[s].dead_since, now = host_frame_count();
        int left = since && now - since < 180 ? (int)((180 - (now - since)) / 60) + 1 : 0;
        if (left) snprintf(buf, sizeof buf, thai ? "เกิดใหม่ใน %d" : "RESPAWN IN %d", left);
        else snprintf(buf, sizeof buf, "%s", thai ? "กำลังเกิดใหม่" : "RESPAWNING");
        draw_text(x0 + 12, y0 + 11, buf, 14, grey, 0);
        return;
    }
    draw_text(x0 + 10, y0 + (thai ? 4 : 6), thai ? "พลังชีวิต" : "HEALTH", thai ? 13 : 10, grey, 0);
    snprintf(buf, sizeof buf, "%d", hp);
    draw_text(x1 - 8, y0 + 3, buf, 18, white, 2);
    draw_bar(x0 + 10, y1 - 10, x1 - 8, y1 - 6, pct / 100.0f, pct < 30 ? red : col);

    // current weapon and ammo, top left under the score bar
    uint32_t wt = weapon_type(h);
    int slot = wt ? (int)R32(wt + 4) - 10 : -1;
    if (slot < 0 || slot > 9) return;
    float wx0 = 8, wy0 = 22, wx1 = wx0 + 170, wy1 = wy0 + 48;
    draw_panel(wx0, wy0, wx1, wy1, col);
    draw_text(wx0 + 10, wy0 + (thai ? 3 : 5), weapon_name(slot), thai ? 13 : 11, col, 0);
    int ammo = (int32_t)unit_action(h, ACT_GET_AMMO, (uint32_t)slot, 0, 0);
    uint32_t wvid = vid_ptr(10 + (uint32_t)slot);
    int maxa = wvid ? (int32_t)guest_call_this(MAX_AMMO_FN, wvid, 0) : 0;
    if (maxa >= 999999) snprintf(buf, sizeof buf, "%s", thai ? "ไม่จำกัด" : "UNLIMITED");
    else snprintf(buf, sizeof buf, "%d", ammo);
    draw_text(wx1 - 8, wy0 + 17, buf, maxa >= 999999 ? (thai ? 13 : 11) : 16, white, 2);
    draw_bar(wx0 + 10, wy1 - 9, wx1 - 8, wy1 - 5, maxa >= 999999 ? 1 : maxa > 0 ? (float)ammo / maxa : 0, col);
    // the weapons this player owns, by their number key; the current one highlighted
    float kx = wx0 + 10;
    for (int k = 1; k <= 10; k++) {
        int ws = k % 10;
        if (!unit_action(h, ACT_HAVE_ITEM, 260u + (uint32_t)ws, 0, 0)) continue;
        snprintf(buf, sizeof buf, "%d", ws);
        kx += draw_text(kx, wy0 + 21, buf, 11, ws == slot ? white : grey, 0) + 5;
    }
    (void)W;
}

void coop_draw_overlay(void) {
    if (coop_player_count() < 2) return;
    if (view_player > 0) draw_guest_hud(view_player);   // first, so the name labels stay on top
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
        // a dead guest (no hero until the respawn) keeps watching where they fell, with the countdown on the HUD
        if (!slots[s].active || (!h && !slots[s].camx && !slots[s].camy)) { d3d_clear_view(s); continue; }
        W32(app + 572, (uint32_t)s);
        if (h) {
            float hx = (float)F32(h + 48), hy = (float)(F32(h + 52) - F32(h + 56));
            guest_call_this(SET_CAMERA_FN, app, 3, fbits(hx), fbits(hy), 0u);
        } else {
            guest_call_this(SET_CAMERA_FN, app, 3, fbits(slots[s].camx + scr_w * 0.5f), fbits(slots[s].camy + scr_h * 0.5f), 0x10000000u);
        }
        slots[s].camx = (float)F32(app + 80); slots[s].camy = (float)F32(app + 84);
        hide_personal_hud();
        guest_call_this(RENDER_FN, gfx, 1, arg);
        restore_hud();
        view_player = s;
        coop_draw_overlay();
        view_player = 0;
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
    orig_hero_action = host_override(HERO_ACTION_FN, hero_action_wrapper);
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

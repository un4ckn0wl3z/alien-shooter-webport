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
#include "netplay.h"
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
    int has_cam;             // camx/camy are set ((0,0) is a real camera position at a map's corner)
    uint32_t weapons, armour;  // online: the guest's loadout from their account (weapon bit mask, armour 1-3)
    int32_t ammo[10];
} Slot;

static Slot slots[COOP_MAX_PLAYERS];
static char local_name[48] = "P1";
static GFunc orig_control;
static int test_mode, test_players;
static uint32_t test_doors[32]; static int n_test_doors;   // doors a guest came near (test harness)
static int per_player_views;   // render all players' views into a 2x2 grid (native test: PORT_COOP_SPLIT=1)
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

// A guest's hero gets the weapons, ammo and armour of the guest's account every time it spawns (as the level
// script equips the host's hero from the host's inventory). Nothing is taken from the account.
#define ACT_ADD_ITEM 54
#define ACT_ADD_AMMO 93
#define ACT_GET_LINK 101
void coop_set_loadout(int slot, uint32_t weapons, uint32_t armour, const int32_t *ammo) {
    if (slot <= 0 || slot >= COOP_MAX_PLAYERS) return;
    slots[slot].weapons = weapons;
    slots[slot].armour = armour > 3 ? 0 : armour;
    for (int i = 0; i < 10; i++) slots[slot].ammo[i] = ammo ? ammo[i] : 0;
}
static void equip(int slot, uint32_t unit) {
    Slot *sl = &slots[slot];
    uint32_t app = app_obj();
    for (int i = 0; i < 10; i++) {
        if (sl->weapons & (1u << i)) unit_action(unit, ACT_ADD_ITEM, 260u + (uint32_t)i, 0, 0);
        int32_t have = (int32_t)unit_action(unit, 92 /*ACT_GET_AMMO*/, (uint32_t)i, 0, 0);
        if ((sl->weapons & (1u << i)) && sl->ammo[i] > have && have < 999999)
            unit_action(unit, ACT_ADD_AMMO, (uint32_t)(sl->ammo[i] - have), (uint32_t)i, 0);
    }
    if (sl->armour && app) {
        // as the level script does: the armour vid (200-202) is created as a child of the hero's body
        uint32_t link = unit_action(unit, ACT_GET_LINK, 0, 0, 0);
        uint32_t vid = guest_call_this(VID_LOOKUP_FN, app, 1, 199u + sl->armour);
        if (link && vid)
            guest_call_this(R32(R32(app) + 32), app, 6, vid, R32(link + 48), R32(link + 52), R32(link + 56), 0u, link);
    }
    if (sl->weapons || sl->armour) host_log("coop: player %d equipped (weapons %03x, armour %u)\n", slot + 1, sl->weapons, sl->armour);
}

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
    equip(slot, unit);
    host_log("coop: player %d (%s) hero %08x at %.0f,%.0f army %u (host army %u)\n", slot + 1, slots[slot].name, unit,
             x, y, unit_action(unit, ACT_GET_ARMY, 0, 0, 0), unit_action(h0, ACT_GET_ARMY, 0, 0, 0));
}

// keep guests' heroes alive and on the host's screen (the camera follows the host)
static void manage_slot(int s) {
    Slot *sl = &slots[s];
    uint32_t h = flagman(s), h0 = flagman(0), app = app_obj();
    uint32_t now = net_tact();
    // The engine clears a player's flagman when its hero dies. A guest that had a hero waits ~3 s before
    // respawning next to the host; a guest that never had one (just joined, or a new map) spawns at once.
    if (!h || h != sl->hero) {
        if (sl->hero && !sl->dead_since) { sl->dead_since = now ? now : 1; host_log("coop: player %d died\n", s + 1); }
        if (!h0 || !app) return;
        if (!sl->dead_since || now - sl->dead_since > 180) spawn_hero(s);
        return;
    }
    if (!h0 || !app) return;
    if (views_active() || net_mode != NET_OFF) {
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
    if (views_active() && sl->has_cam) { camx = sl->camx; camy = sl->camy; }
    if (in.world) {
        // online: the cursor arrives in world coordinates (converted with the guest's own camera)
        W32(sl->input + 0, in.flags);
        W32(sl->input + 4, 0);
        WF32(sl->input + 8, in.wx);
        WF32(sl->input + 12, in.wy);
        WF32(sl->input + 16, in.wx - camx);
        WF32(sl->input + 20, in.wy - camy);
        W32(sl->input + 24, in.chr);
        W32(sl->input + 28, in.key);
        sl->in.chr = sl->in.key = 0;
        return;
    }
    if (test_mode) {
        // scripted test pattern: walk right/left and fire ahead of the hero
        uint32_t f = net_tact() + 37 * s, h = flagman(s);
        in.flags = ((f / 120) % 2 ? 0x100 : 0x80) | ((f / 60) % 2 ? 0x4000 | 0x21 : 0);
        if (h) { in.x = (int)(F32(h + 48) - camx) + (s == 2 ? -150 : 150); in.y = (int)(F32(h + 52) - camy); }
        // aim at the nearest alien within 400 px, firing continuously
        uint32_t world = R32(0x00492B6Cu), n = world ? R32(world + 52 + 4) : 0, arr = world ? R32(world + 52 + 12) : 0;
        double bd = 400.0 * 400.0;
        for (uint32_t k = 0; h && arr && k < n; k++) {
            uint32_t u = R32(arr + 4 * k);
            if (!u || unit_action(u, ACT_GET_ARMY, 0, 0, 0) != 1 || (int32_t)unit_action(u, 87, 0, 0, 0) <= 0) continue;
            double dx = F32(u + 48) - F32(h + 48), dy = F32(u + 52) - F32(h + 52);
            if (dx * dx + dy * dy < bd) {
                bd = dx * dx + dy * dy;
                in.x = (int)(F32(u + 48) - camx); in.y = (int)(F32(u + 52) - F32(u + 56) - camy);
                in.flags = 0x4000 | 0x21;
            }
        }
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
    uint32_t fr = net_tact();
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
        else if (!strcmp(cmd, "hunt") && h) {   // move player P 150 px left of the nearest live enemy
            uint32_t world = R32(0x00492B6Cu), n = world ? R32(world + 52 + 4) : 0, arr = world ? R32(world + 52 + 12) : 0, best = 0;
            double bd = 1e18;
            for (uint32_t k = 0; arr && k < n; k++) {
                uint32_t u = R32(arr + 4 * k);
                if (!u || unit_action(u, ACT_GET_ARMY, 0, 0, 0) == 0 || (int32_t)unit_action(u, 87, 0, 0, 0) <= 0) continue;
                double dx = F32(u + 48) - F32(h + 48), dy = F32(u + 52) - F32(h + 52);
                if (dx * dx + dy * dy < bd) { bd = dx * dx + dy * dy; best = u; }
            }
            if (best) {
                host_log("hunt: enemy %08x nvid %d army %u hp %d at %.0f,%.0f\n", best, (int)R32(R32(best + 28) + 4),
                         unit_action(best, ACT_GET_ARMY, 0, 0, 0), (int32_t)unit_action(best, 87, 0, 0, 0), F32(best + 48), F32(best + 52));
                unit_action(h, ACT_CHANGE_COOR, (uint32_t)(int)(F32(best + 48) - 150), (uint32_t)(int)F32(best + 52), (uint32_t)(int)F32(best + 56));
            }
        }
        else if (!strcmp(cmd, "spawn") && h) {  // create monster type x 150 px right of player P's hero
            uint32_t app = app_obj(), vid = guest_call_this(VID_LOOKUP_FN, app, 1, (uint32_t)x);
            uint32_t u = vid ? guest_call_this(R32(R32(app) + 32), app, 6, vid, fbits((float)F32(h + 48) + 150), fbits((float)F32(h + 52)), fbits((float)F32(h + 56)), 0u, 0u) : 0;
            host_log("spawn: monster %d -> %08x army %u hp %d\n", x, u, u ? unit_action(u, ACT_GET_ARMY, 0, 0, 0) : 0, u ? (int32_t)unit_action(u, 87, 0, 0, 0) : 0);
        }
        else if ((!strcmp(cmd, "goto") || !strcmp(cmd, "near")) && h) {
            // goto:P:nvid  move player P onto the nearest unit of that type; near:P:nvid  log those within 400 px
            uint32_t world = R32(0x00492B6Cu), best = 0;
            double bd = 1e18;
            // world +52: every object (count +4, array +12); +56/+64: the units
            for (int list = 0; world && list < 2; list++)
            for (uint32_t k = 0, n = list ? R32(world + 56) : R32(world + 52 + 4), arr = list ? R32(world + 64) : R32(world + 52 + 12); arr && k < n; k++) {
                uint32_t u = R32(arr + 4 * k), v = u ? R32(u + 28) : 0;
                if (!v || (int)R32(v + 4) != x) continue;
                double dx = F32(u + 48) - F32(h + 48), dy = F32(u + 52) - F32(h + 52), d = dx * dx + dy * dy;
                if (cmd[0] == 'n' && d < 400.0 * 400) host_log("near %d: unit %08x at %.0f,%.0f,%.0f dist %.0f%c", x, u, F32(u + 48), F32(u + 52), F32(u + 56), sqrt(d), 10);
                if (d < bd) { bd = d; best = u; }
            }
            if (cmd[0] == 'g' && best) unit_action(h, ACT_CHANGE_COOR, (uint32_t)(int)F32(best + 48), (uint32_t)(int)F32(best + 52), (uint32_t)(int)F32(h + 56));
            if (cmd[0] == 'g') host_log("goto %d: %s%c", x, best ? "moved" : "none found", 10);
        }
        else if (!strcmp(cmd, "doors")) {   // the doors a guest came near: position and height (< 0 = opening)
            for (int k = 0; k < n_test_doors; k++)
                host_log("door %08x type %d at %.0f,%.0f z %.0f%c", test_doors[k], (int)R32(R32(test_doors[k] + 28) + 4), F32(test_doors[k] + 48), F32(test_doors[k] + 52), F32(test_doors[k] + 56), 10);
        }
        else if (!strcmp(cmd, "objs")) {    // how many world objects of each type
            uint32_t world = R32(0x00492B6Cu), n = world ? R32(world + 52 + 4) : 0, arr = world ? R32(world + 52 + 12) : 0;
            static uint16_t cnt[2048]; memset(cnt, 0, sizeof cnt);
            for (uint32_t k = 0; arr && k < n; k++) { uint32_t u = R32(arr + 4 * k), v = u ? R32(u + 28) : 0; if (v && R32(v + 4) < 2048) cnt[R32(v + 4)]++; }
            host_log("objs:");
            for (int i = 0; i < 2048; i++) if (cnt[i]) host_log(" %d x%d", i, cnt[i]);
            host_log("\n");
        }
        else if (!strcmp(cmd, "stat") && h) {   // stat:P  player P's health, weapons and ammo
            host_log("stat P%d: at %.0f,%.0f,%.0f hp %d weapons", p + 1, F32(h + 48), F32(h + 52), F32(h + 56), (int)unit_action(h, 87 /*ACT_GET_HP*/, 0, 0, 0));
            for (int i = 0; i < 10; i++) if (unit_action(h, 56, 260u + (uint32_t)i, 0, 0)) host_log(" %d:%d", i, (int)unit_action(h, 92, (uint32_t)i, 0, 0));
            host_log("\n");
        }
        else if (!strcmp(cmd, "units")) {   // dump every unit (to compare runs)
            uint32_t world = R32(0x00492B6Cu), n = world ? R32(world + 56) : 0, arr = world ? R32(world + 64) : 0;
            for (uint32_t k = 0; arr && k < n; k++) {
                uint32_t u = R32(arr + 4 * k), v = u ? R32(u + 28) : 0;
                if (!u) continue;
                host_log("unit %u: nvid %d flags %08x pos %.3f %.3f %.3f raw", k, v ? (int)R32(v + 4) : -1, R32(u + 40), F32(u + 48), F32(u + 52), F32(u + 56));
                for (int o = 0; o < 512; o += 4) host_log(" %08x", R32(u + o));
                host_log("\n");
            }
        }
        else if (!strcmp(cmd, "time")) host_log("time: [4905FC]=%08x [[4905FC]]=%08x [4905F8]=%f\n", R32(0x4905FCu), R32(0x4905FCu) < GUEST_SIZE ? R32(R32(0x4905FCu)) : 0, F32(0x4905F8u));
        else if (!strcmp(cmd, "hud")) {     // the screen-attached status bar sprites: type, flags, position, fields
            uint32_t app = app_obj(), n = R32(app + 628), arr = R32(app + 636);
            for (uint32_t k = 0; arr && k < n && k < 200; k++) {
                uint32_t sp = R32(arr + 4 * k), v = sp ? R32(sp + 28) : 0;
                if (!sp) continue;
                char extra[400]; int m = 0;
                for (uint32_t o = 60; o < 160 && m < 380; o += 4) m += snprintf(extra + m, sizeof extra - (size_t)m, " %u:%x", o, R32(sp + o));
                host_log("hud %u sp %08x vid %d flags %08x x %.1f y %.1f z %.1f |%s%c", k, sp, v ? (int)R32(v + 4) : -1, R32(sp + 40),
                         F32(sp + 48), F32(sp + 52), F32(sp + 56), extra, 10);
                if (v && R32(v + 4) < 10) {      // text sprites: what +112/+116 point at
                    for (int o = 112; o <= 116; o += 4) {
                        uint32_t q = R32(sp + (uint32_t)o);
                        if (q < 0x10000 || q >= GUEST_SIZE - 64) continue;
                        host_log("  +%d -> [%08x %08x %08x] '%.*s'%c", o, R32(q - 12), R32(q - 8), R32(q - 4), 24, (const char *)G + q, 10);
                    }
                }
            }
        }
        else if (!strcmp(cmd, "vids")) {    // list sprite types and the file each came from (finds strings in the vid struct)
            uint32_t app = app_obj(), n = R32(app + 692);
            for (uint32_t k = 0; k < n && k < 1200; k++) {
                uint32_t v = R32(app + 696 + 4 * k);
                if (!v || (x && k != (uint32_t)x)) continue;
                for (uint32_t o = 0; o < 1300; o += 4) {
                    uint32_t q = R32(v + o);
                    if (q > 0x10000 && q < GUEST_SIZE - 64 && strstr((const char *)G + q, ".vid") && strlen((const char *)G + q) < 64) {
                        host_log("vid %u +%u %s%c", k, o, (const char *)G + q, 10); break;
                    }
                }
            }
        }
        else if (!strcmp(cmd, "enemies")) {
            uint32_t world = R32(0x00492B6Cu), n = world ? R32(world + 52 + 4) : 0, arr = world ? R32(world + 52 + 12) : 0, alive = 0;
            for (uint32_t k = 0; arr && k < n; k++) {
                uint32_t u = R32(arr + 4 * k);
                if (u && unit_action(u, ACT_GET_ARMY, 0, 0, 0) == 1 && (int32_t)unit_action(u, 87, 0, 0, 0) > 0) {
                    alive++;
                    host_log("  alien %08x hp %d at %.0f,%.0f\n", u, (int32_t)unit_action(u, 87, 0, 0, 0), F32(u + 48), F32(u + 52));
                }
            }
            for (int i = 0; i < COOP_MAX_PLAYERS; i++) if (flagman(i))
                host_log("  P%d at %.0f,%.0f hp %d\n", i + 1, F32(flagman(i) + 48), F32(flagman(i) + 52), (int32_t)unit_action(flagman(i), 87, 0, 0, 0));
            host_log("enemies alive: %u\n", alive);
        }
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
    if (self == player_obj(0)) {
        if (test_mode && net_tact() > (uint32_t)test_mode) {
            static int joined;
            for (int s = 1; s <= test_players; s++) {
                const char *name = s == 1 ? "BOT 2" : s == 2 ? "BOT 3" : "BOT 4";
                if (net_mode != NET_OFF) { if (!(joined & (1 << s))) { joined |= 1 << s; net_host_join(s, name, getenv("PORT_TEST_LOADOUT")); } }   // join through the bundles
                else if (!slots[s].active) coop_set_slot(s, 1, name);
            }
        }
        for (int s = 1; s < COOP_MAX_PLAYERS; s++) if (slots[s].active) manage_slot(s);
        if (coop_player_count() > 1 || bal_dirty()) { if (net_tact() % 15 == 0) balance_enemies(); }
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
// native online test: a test bot's input (walk, aim at the nearest alien and fire), cursor in world
// coordinates, so it travels in the bundles like a real guest's; returns 0 when slot s isn't a bot
int coop_bots(void) { return test_mode != 0; }
int coop_bot_input(int s, uint32_t *flags, float *wx, float *wy) {
    uint32_t h = s > 0 && s < COOP_MAX_PLAYERS ? flagman(s) : 0;
    if (!test_mode || !h || !slots[s].active) return 0;
    uint32_t f = net_tact() + 37 * s;
    *flags = ((f / 120) % 2 ? 0x100 : 0x80) | ((f / 60) % 2 ? 0x4000 | 0x21 : 0);
    *wx = (float)F32(h + 48) + (s == 2 ? -150 : 150);
    *wy = (float)F32(h + 52);
    uint32_t world = R32(0x00492B6Cu), n = world ? R32(world + 52 + 4) : 0, arr = world ? R32(world + 52 + 12) : 0;
    double bd = 400.0 * 400.0;
    for (uint32_t k = 0; arr && k < n; k++) {
        uint32_t u = R32(arr + 4 * k);
        if (!u || unit_action(u, ACT_GET_ARMY, 0, 0, 0) != 1 || (int32_t)unit_action(u, 87, 0, 0, 0) <= 0) continue;
        double dx = F32(u + 48) - F32(h + 48), dy = F32(u + 52) - F32(h + 52);
        if (dx * dx + dy * dy < bd) {
            bd = dx * dx + dy * dy;
            *wx = (float)F32(u + 48); *wy = (float)(F32(u + 52) - F32(u + 56));
            *flags = 0x4000 | 0x21;
        }
    }
    return 1;
}
// online play: a guest's input for this frame, cursor in world coordinates; a key press is kept until Control
// consumes it
void coop_set_input_world(int slot, uint32_t flags, float wx, float wy, uint32_t chr, uint32_t key) {
    if (slot <= 0 || slot >= COOP_MAX_PLAYERS) return;
    CoopInput *in = &slots[slot].in;
    in->world = 1; in->flags = flags; in->wx = wx; in->wy = wy;
    if (key) { in->key = key; in->chr = chr; }
}
// the camera (top-left, world) of the last view drawn for a player; the host's is the engine's own
void coop_view_camera(int slot, float *x, float *y) {
    uint32_t app = app_obj();
    if (slot > 0 && slot < COOP_MAX_PLAYERS && slots[slot].has_cam) { *x = slots[slot].camx; *y = slots[slot].camy; return; }
    *x = app ? (float)F32(app + 80) : 0; *y = app ? (float)F32(app + 84) : 0;
}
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
        sl->camx = sl->camy = 0; sl->has_cam = 0;
        sl->weapons = sl->armour = 0;
        memset(sl->ammo, 0, sizeof sl->ammo);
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

// ---------------------------------------------------------------- aliens hunt every player
// A unit's target search (0x444A80) scans all units for most armies, but for the aliens (army 1) it only ever
// looks at player 1's hero, so in co-op they ignored the guests. With guests present, an alien's search is run
// once per player, with that player's object standing in as player 1 (app+576), and the nearest target found
// wins; when the host is dead the aliens still go for the guests.
void f_444a80(void);
void host_find_target(void) {
    uint32_t self = R.ecx, app = app_obj(), ret = R32(R.esp), esp0 = R.esp;
    if (!app || coop_player_count() < 2 || (R32(self + 40) & 0x1800) != 0x800) { f_444a80(); return; }
    uint32_t p0 = R32(app + 576), best = 0;
    double bd = 0;
    for (int i = 0; i < COOP_MAX_PLAYERS; i++) {
        uint32_t pi = R32(app + 576 + 4 * i);
        if (!pi || !R32(pi + 16) || (i > 0 && !slots[i].active)) continue;
        R.esp = esp0; W32(R.esp, ret); R.ecx = self;   // the search returns (pops the return address) each time
        W32(app + 576, pi);
        f_444a80();
        W32(app + 576, p0);
        uint32_t t = R.eax;
        if (!t) continue;
        double dx = F32(t + 48) - F32(self + 48), dy = F32(t + 52) - F32(self + 52), d = dx * dx + dy * dy;
        if (!best || d < bd) { best = t; bd = d; }
    }
    R.esp = esp0 + 4;
    R.eax = best;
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

// Online, a guest's view uses the game's own status bar instead: inside that view's render pass, whose guest
// memory writes are all undone afterwards (copy-on-write, netplay.c), the bar's sprites are set the way the
// level script's DrawStateBar (Maps/common_statebar.lgc) would set them for the guest's hero: health and ammo
// text, ammo bars, which weapons show, the selected weapon pushed out, the armour picture and its hit points.
// The drawn HUD before this (draw_guest_hud) stays available: PORT_GUEST_HUD=port or coop_set_guest_hud(1).
static int guest_hud_port;            // 1 = the port's own drawn guest HUD (the earlier design)
#define ACT_GET_HP_    87
#define ACT_HAVE_ITEM  56
#define ACT_GET_AMMO   92
#define ACT_SET_TEXT_     120         // var1 = const char ** (the string is copied)
#define ACT_CHANGE_DIR_   60
#define SHIFT_WEAPON      67          // how far the script pushes out the selected weapon's icon and ammo bar
static uint32_t hud_text_buf;          // guest memory for ACT_SET_TEXT: a char * at +0, the characters at +16
static void hud_set_text(uint32_t sp, const char *s) {
    if (!sp) return;
    if (!hud_text_buf) hud_text_buf = guest_static_alloc(64);
    size_t n = strlen(s);
    if (n > 40) n = 40;
    W32(hud_text_buf, hud_text_buf + 16);
    for (size_t i = 0; i <= n; i++) W8(hud_text_buf + 16 + (uint32_t)i, i < n ? (uint8_t)s[i] : 0);
    unit_action(sp, ACT_SET_TEXT_, hud_text_buf, 0, 0);
}
static void set_hidden(uint32_t sp, int hidden) {
    if (sp) W32(sp + 40, hidden ? R32(sp + 40) | UNIT_HIDDEN : R32(sp + 40) & ~UNIT_HIDDEN);
}
static int sprite_vid(uint32_t sp) { uint32_t v = sp ? R32(sp + 28) : 0; return v ? (int)R32(v + 4) : -1; }
// returns 0 if the bar isn't the one the script makes (then the caller falls back to the drawn HUD)
// the status bar sprites the script made (CreateStateBar); 0 if the bar isn't the usual one
typedef struct { uint32_t weap[10], ammo[10], hp_text, ammo_text, armour_text, armour_pict; } HudSprites;
static int hud_find(HudSprites *hs) {
    uint32_t app = app_obj(), n = app ? R32(app + 628) : 0, arr = app ? R32(app + 636) : 0;
    uint32_t *weap = hs->weap, *ammo = hs->ammo, hp_text = 0, ammo_text = 0, armour_text = 0, armour_pict = 0;
    uint32_t w710[16], w745[16]; int n710 = 0, n745 = 0;
    for (uint32_t k = 0; arr && k < n && k < 200; k++) {
        uint32_t sp = R32(arr + 4 * k);
        int v = sprite_vid(sp);
        float z = (float)F32(sp + 56);
        if (v == 710 && n710 < 16) w710[n710++] = sp;
        else if (v == 745 && n745 < 16) w745[n745++] = sp;
        else if (v >= 724 && v <= 726) armour_pict = sp;
        else if (v == 3 && z >= 500 && z < 1000) hp_text = sp;           // by the health panel (741)
        else if (v == 4 && z >= 1000) armour_text = sp;                  // the armour's, created far above
        else if (v == 4 && z >= 500) ammo_text = sp;                     // the selected weapon's ammo
    }
    if (n710 != 10 || n745 != 10 || !hp_text) return 0;
    hs->hp_text = hp_text; hs->ammo_text = ammo_text; hs->armour_text = armour_text; hs->armour_pict = armour_pict;
    // the rows top to bottom are weapon keys 1..9, 0
    for (int pass = 0; pass < 2; pass++) {
        uint32_t *src = pass ? w745 : w710, *dst = pass ? ammo : weap;
        for (int r = 0; r < 10; r++) {
            int best = -1;
            for (int j = 0; j < 10; j++)
                if (src[j] && (best < 0 || F32(src[j] + 52) < F32(src[best] + 52))) best = j;
            dst[(r + 1) % 10] = src[best];
            src[best] = 0;
        }
    }
    return 1;
}
// which weapons show and their ammo bars, for hero h (as CreateStateBar and AddAmmo set them)
static void hud_show_weapons(const HudSprites *hs, uint32_t h) {
    for (int i = 0; i < 10; i++) {
        int owned = unit_action(h, ACT_HAVE_ITEM, 260u + (uint32_t)i, 0, 0) != 0;
        set_hidden(hs->weap[i], !owned); set_hidden(hs->ammo[i], !owned);
        uint32_t wvid = vid_ptr(10 + (uint32_t)i);
        int32_t maxa = wvid ? (int32_t)guest_call_this(MAX_AMMO_FN, wvid, 0) : 0;
        int32_t have = (int32_t)unit_action(h, ACT_GET_AMMO, (uint32_t)i, 0, 0);
        if (owned && maxa > 0) unit_action(hs->ammo[i], ACT_CHANGE_DIR_, (uint32_t)(int32_t)((int64_t)have * 248 / maxa), 0, 0);
    }
}
static int set_native_guest_hud(int s) {
    HudSprites hs;
    uint32_t h = flagman(s);
    if (!hud_find(&hs)) return 0;
    uint32_t *weap = hs.weap, *ammo = hs.ammo, hp_text = hs.hp_text, ammo_text = hs.ammo_text;
    uint32_t armour_text = hs.armour_text, armour_pict = hs.armour_pict;
    char buf[32];
    if (!h || (int32_t)unit_action(h, ACT_GET_HP_, 0, 0, 0) <= 0) {
        // dead, waiting to respawn: health 0 and no armour, as the script shows it, and no weapons (the column
        // would otherwise show the host's)
        hud_set_text(hp_text, "0");
        set_hidden(armour_pict, 1); set_hidden(armour_text, 1); set_hidden(ammo_text, 1);
        for (int i = 0; i < 10; i++) { set_hidden(weap[i], 1); set_hidden(ammo[i], 1); }
        return 1;
    }
    // the selected weapon: the host's is pushed out; move that to the guest's
    int host_sel = 0;
    for (int i = 1; i < 10; i++) if (F32(weap[i] + 48) > F32(weap[host_sel] + 48)) host_sel = i;
    uint32_t wt = weapon_type(h);
    int sel = wt ? (int)R32(wt + 4) - 10 : host_sel;
    if (sel < 0 || sel > 9) sel = host_sel;
    if (sel != host_sel) {
        WF32(weap[host_sel] + 48, F32(weap[host_sel] + 48) - SHIFT_WEAPON);
        WF32(ammo[host_sel] + 48, F32(ammo[host_sel] + 48) - SHIFT_WEAPON);
        WF32(weap[sel] + 48, F32(weap[sel] + 48) + SHIFT_WEAPON);
        WF32(ammo[sel] + 48, F32(ammo[sel] + 48) + SHIFT_WEAPON);
        if (ammo_text) WF32(ammo_text + 52, F32(ammo[sel] + 52) + 3);
    }
    hud_show_weapons(&hs, h);
    snprintf(buf, sizeof buf, "%d", (int32_t)unit_action(h, ACT_GET_HP_, 0, 0, 0));
    hud_set_text(hp_text, buf);
    snprintf(buf, sizeof buf, "%d", (int32_t)unit_action(h, ACT_GET_AMMO, (uint32_t)sel, 0, 0));
    hud_set_text(ammo_text, buf);
    // armour: the guest's own, or none. The script only makes the picture while the host wears armour, so a
    // guest with armour under a host without any sees no armour picture.
    uint32_t armour = 0;
    for (uint32_t link = unit_action(h, ACT_GET_LINK, 0, 0, 0), d = 0; link && d < 16; link = unit_action(link, ACT_GET_LINK, 0, 0, 0), d++) {
        int v = sprite_vid(link);
        if (v >= 200 && v <= 202) { armour = link; break; }
    }
    if (armour && armour_pict) {
        uint32_t pv = vid_ptr(724 + (uint32_t)(sprite_vid(armour) - 200));
        if (pv) W32(armour_pict + 28, pv);
        snprintf(buf, sizeof buf, "%d", (int32_t)unit_action(armour, ACT_GET_HP_, 0, 0, 0));
        hud_set_text(armour_text, buf);
    }
    set_hidden(armour_pict, !armour); set_hidden(armour_text, !armour);
    return 1;
}

// ---------------------------------------------------------------- world objects for every player
// The level scripts give a world object's behaviour to a function per object type (F<type>_<event>, e.g.
// F605_0 for a door, F210_0 for a medkit, F302_0 for an ammo box) that the engine calls for the object
// (0x40F430, app->CallScript(function, unit, ...)). Those functions only ever check the host's hero, Flagman(0):
// a door opens when it is near, an item is picked up when it is near. With guests, while the engine runs such a
// function for an object, Flagman(0) is the player hero nearest to that object, so doors open for anyone and
// items go to whoever reaches them. Not for the players' own heroes, the drone (it follows the host) or the
// gun turret the host can climb into (it moves the host's armour into the team's inventory).
static uint32_t flagman_override;      // Flagman(0) for the script function running now (0 = the real one)
static int script_object_player(uint32_t unit) {
    if (coop_player_count() < 2 || unit < 0x10000u || unit >= GUEST_SIZE - 256) return 0;
    uint32_t v = R32(unit + 28);
    if (v < 0x10000u || v >= GUEST_SIZE - 64) return 0;
    uint32_t nvid = R32(v + 4);
    if (vid_ptr(nvid) != v) return 0;                  // not a unit
    if (nvid == 290 || nvid == 350 || nvid == 357) return 0;
    int best = 0; double bd = -1;
    for (int i = 0; i < COOP_MAX_PLAYERS; i++) {
        uint32_t h = flagman(i);
        if (!h || (i > 0 && !slots[i].active)) continue;
        if (h == unit) return 0;                       // a player's own hero
        if ((int32_t)unit_action(h, ACT_GET_PERCENT_HP, 0, 0, 0) <= 0) continue;
        double dx = F32(h + 48) - F32(unit + 48), dy = F32(h + 52) - F32(unit + 52), d = dx * dx + dy * dy;
        if (bd < 0 || d < bd) { bd = d; best = i; }
    }
    return best;
}
void f_40f430(void);
void host_call_script(void) {        // __thiscall(app; function, unit, a, b), pops 16 bytes
    uint32_t ecx = R.ecx, esp = R.esp, unit = R32(R.esp + 8);
    int s = script_object_player(unit);              // (calls into the engine, which changes ecx)
    R.ecx = ecx; R.esp = esp;
    if (s <= 0) { f_40f430(); return; }
    uint32_t prev = flagman_override, nvid = R32(R32(unit + 28) + 4);
    if ((nvid == 605 || nvid == 607 || nvid == 418) && n_test_doors < 32) {   // for the "doors" test command (and the switch)
        int k; for (k = 0; k < n_test_doors && test_doors[k] != unit; k++) {}
        if (k == n_test_doors) test_doors[n_test_doors++] = unit;
    }
    flagman_override = flagman(s);
    f_40f430();
    flagman_override = prev;
    // a weapon or ammo pickup also updates the status bar from Flagman(0): put the host's weapons back on it
    if ((nvid >= 260 && nvid <= 269) || (nvid >= 300 && nvid <= 309)) {
        HudSprites hs;
        uint32_t h0 = flagman(0), eax = R.eax, esp1 = R.esp;
        if (h0 && hud_find(&hs)) hud_show_weapons(&hs, h0);
        R.eax = eax; R.esp = esp1;
    }
}
void f_40e620(void);
void host_get_flagman(void) {        // __thiscall(app; index), pops 4 bytes
    if (flagman_override && (R32(R.esp + 4) & 3) == 0) { R.eax = flagman_override; R.esp += 8; return; }
    f_40e620();
}

// ---------------------------------------------------------------- sounds heard from your own camera
// A sound placed in the world (a shot, an explosion, a door) gets its volume and stereo pan from its offset to
// the camera centre (0x41D5B0, sound->PlayAt(sfx, dx, dy)); sounds more than ~1500 px away are left out. While
// the game updates, the camera is the host's on every client, so a guest heard the host's surroundings.
// The engine's sound handling feeds back into the game (PlayAt returns a queue slot that units keep, and which
// channel a sound gets depends on its volume and pan), so on a guest's client it runs unchanged and only what
// comes out of the speakers changes: each sound request is worked out again from the guest's camera, and when
// the engine plays it (0x41E560, channel->Play(pan, volume)) the DirectSound shim mixes that buffer at the
// guest's volume and pan instead (the game still reads its own values). A sound the engine left out because
// the host was too far away is played by the shim on its own, where the game never sees it.
#define SND_DISABLED  1000            // sound manager: nonzero = no sound
#define SND_TABLE     8               // the sfx table (72 bytes per sfx; +36 its buffer, byte +32 = 100: never attenuated)
#define SND_COUNT     4
#define SND_QUEUE     12              // 32 requests of 16 bytes: sfx (< 0 = free) +0, pan +8, volume +12
#define SND_MASTER    1028            // volume setting; the requests carry 32 * (setting - 100) hundredths of dB
void dsound_output_override(uint32_t g, int on, int32_t vol_db, int32_t pan_db);   // dsound.c
int dsound_play_own(uint32_t g, int32_t vol_db, int32_t pan_db);
// this frame's requests: the engine's (sfx, pan, volume) and this player's; extra = only this player hears it
static struct { int32_t sfx, epan, evol, pan, vol; int want, extra, used; } snd_req[64];
static int n_snd_req, snd_playing_queue;
void f_41d5b0(void);
void host_play_sound_at(void) {      // __thiscall(sound; sfx, float dx, float dy), pops 12 bytes
    int own = net_mode != NET_OFF ? net_view_slot() : 0;
    uint32_t snd = R.ecx, app = app_obj();
    if (own <= 0 || own >= COOP_MAX_PLAYERS || !slots[own].has_cam || !app || !snd || R32(snd + SND_DISABLED)) { f_41d5b0(); return; }
    int32_t sfx = (int32_t)R32(R.esp + 4);
    float dx = (float)F32(R.esp + 8), dy = (float)F32(R.esp + 12);
    uint32_t before[32][4];
    for (int k = 0; k < 32; k++) for (int j = 0; j < 4; j++) before[k][j] = R32(snd + SND_QUEUE + 16 * k + 4 * j);
    f_41d5b0();
    uint32_t tab = R32(snd + SND_TABLE);
    if (!tab || sfx < 0 || sfx > (int32_t)R32(snd + SND_COUNT) || !R32(tab + 72 * (uint32_t)sfx + 36) || n_snd_req >= 64) return;
    // the engine's sum (0x41D5B0, 0x41D600) from this player's camera (top-left, like the host's at app +80/+84)
    float lx = dx + (float)F32(app + 80) - slots[own].camx, ly = dy + (float)F32(app + 84) - slots[own].camy;
    int32_t ix = (int32_t)lx, iy = (int32_t)ly, ax = ix < 0 ? -ix : ix, ay = iy < 0 ? -iy : iy;
    int32_t base = 32 * ((int32_t)R32(snd + SND_MASTER) - 100);
    int32_t vol = base + (-2 * ax < -2 * ay ? -2 * ax : -2 * ay), pan = 4 * ix;
    if (pan > 10000) pan = 10000;
    if (pan < -10000) pan = -10000;
    int want = vol >= -3000;
    if (G[tab + 72 * (uint32_t)sfx + 32] == 100) vol = base;
    int changed = -1;
    for (int k = 0; k < 32 && changed < 0; k++)
        for (int j = 0; j < 4; j++) if (R32(snd + SND_QUEUE + 16 * k + 4 * j) != before[k][j]) { changed = k; break; }
    if (changed < 0 && !want) return;
    uint32_t q = snd + SND_QUEUE + 16 * (uint32_t)(changed < 0 ? 0 : changed);
    snd_req[n_snd_req].sfx = sfx; snd_req[n_snd_req].pan = pan; snd_req[n_snd_req].vol = vol; snd_req[n_snd_req].want = want;
    snd_req[n_snd_req].extra = changed < 0; snd_req[n_snd_req].used = 0;
    snd_req[n_snd_req].epan = changed < 0 ? 0 : (int32_t)R32(q + 8); snd_req[n_snd_req].evol = changed < 0 ? 0 : (int32_t)R32(q + 12);
    n_snd_req++;
}
void f_41e560(void);
void host_play_channel(void) {       // __thiscall(channel; pan, volume), pops 8 bytes
    uint32_t ch = R.ecx;
    int32_t pan = (int32_t)R32(R.esp + 4), vol = (int32_t)R32(R.esp + 8), sfx = (int32_t)R32(ch + 12);
    f_41e560();
    if (net_mode == NET_OFF) return;
    int k = -1;
    for (int i = 0; snd_playing_queue && i < n_snd_req && k < 0; i++)
        if (!snd_req[i].used && !snd_req[i].extra && snd_req[i].sfx == sfx && snd_req[i].epan == pan && snd_req[i].evol == vol) k = i;
    if (k >= 0) snd_req[k].used = 1;
    dsound_output_override(R32(ch + 4), k >= 0, k >= 0 && snd_req[k].want ? snd_req[k].vol : -10000, k >= 0 ? snd_req[k].pan : 0);
}
void f_41d770(void);
void host_play_sound_queue(void) {   // __thiscall(sound), no stack arguments
    uint32_t snd = R.ecx;
    snd_playing_queue = 1;
    f_41d770();
    snd_playing_queue = 0;
    uint32_t tab = snd ? R32(snd + SND_TABLE) : 0;
    for (int i = 0; tab && i < n_snd_req; i++)
        if (snd_req[i].extra) dsound_play_own(R32(tab + 72 * (uint32_t)snd_req[i].sfx + 36), snd_req[i].vol, snd_req[i].pan);
    n_snd_req = 0;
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

static void draw_guest_hud(int s, int countdown_only) {
    uint32_t g = R32(GFX_PTR_HUD), h = flagman(s);
    float W = g ? (float)F32(g + 576) : 640, H = g ? (float)F32(g + 580) : 480;
    const uint8_t *col = player_rgb[s];
    if (countdown_only && h && (int32_t)unit_action(h, ACT_GET_HP_, 0, 0, 0) > 0) return;   // the game's own bar shows the rest
    static const uint8_t white[3] = {235, 238, 242}, grey[3] = {120, 126, 134}, red[3] = {235, 70, 60};
    int thai = lang_is_thai();
    char buf[64];

    // health, bottom left (with the game's own bar, only the respawn countdown, centred above the bar's panels)
    float x0 = countdown_only ? floorf(W / 2 - 75) : 8, y1 = H - (countdown_only ? 60 : 8), y0 = y1 - 40, x1 = x0 + 150;
    draw_panel(x0, y0, x1, y1, col);
    int hp = h ? (int32_t)unit_action(h, ACT_GET_HP_, 0, 0, 0) : 0;
    int pct = h ? (int32_t)unit_action(h, ACT_GET_PERCENT_HP, 0, 0, 0) : 0;
    if (!h || hp <= 0) {
        uint32_t since = slots[s].dead_since, now = net_tact();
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

static int in_view_pass;             // online: labels and HUD are drawn with this client's own view, not at Present
static int guest_hud_native_now;     // this view pass uses the game's own status bar (only a respawn countdown is drawn)
void coop_draw_overlay(void) {
    if (net_mode != NET_OFF && !in_view_pass) return;
    if (coop_player_count() < 2) return;
    if (view_player > 0) draw_guest_hud(view_player, guest_hud_native_now);   // first, so the name labels stay on top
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
// Online, each client draws only its own player's view. The engine's camera move (SetPosition) can't be used
// for a guest's view: it relinks the moved status bar and cursor sprites in the spatial grid, which reorders
// the grid cells and so changes what later area queries see. Instead the camera fields and those sprites are
// shifted by direct writes, the Direct3D view is shifted in the shim, and everything is written back exactly
// after drawing, so drawing leaves the game state identical on every client.
typedef struct { uint32_t u, x, y; } SavedSprite;
static SavedSprite saved_sp[256];
static int nsaved;
static void shift_sprite_chain(uint32_t u, float dx, float dy) {
    for (int depth = 0; u && u < GUEST_SIZE && nsaved < 256 && depth < 8; u = R32(u + 64), depth++) {
        SavedSprite *sv = &saved_sp[nsaved++];
        sv->u = u; sv->x = R32(u + 48); sv->y = R32(u + 52);
        WF32(u + 48, F32(u + 48) + dx);
        WF32(u + 52, F32(u + 52) + dy);
    }
}
void d3d_shift_view(float dx, float dy);
void d3d_unshift_view(void);
static void render_own_view(uint32_t gfx, uint32_t arg, int s) {
    uint32_t app = app_obj(), h = s > 0 ? flagman(s) : 0, g = R32(GFX_PTR_);
    if (s <= 0 || !app || !g || !slots[s].active || (!h && !slots[s].has_cam)) {
        // the host, or a guest whose hero hasn't spawned yet: the engine's own view
        guest_call_this(RENDER_FN, gfx, 1, arg);
        in_view_pass = 1; coop_draw_overlay(); in_view_pass = 0;
        return;
    }
    // the camera top-left SetPosition would choose: centred on the hero, kept inside the map
    float camx = (float)F32(app + 80), camy = (float)F32(app + 84), nx, ny;
    if (h) {
        nx = (float)(F32(h + 48) - F32(g + 576) * 0.5f);
        ny = (float)(F32(h + 52) - F32(h + 56) - F32(g + 580) * 0.5f);
        float x0 = (float)(F32(app + 64) - F32(g + 596)), x1 = (float)(F32(app + 68) - F32(g + 600));
        float y0 = (float)(F32(app + 72) - F32(g + 604)), y1 = (float)(F32(app + 76) - F32(g + 608));
        if (nx < x0) nx = x0;
        if (nx > x1) nx = x1;
        if (ny < y0) ny = y0;
        if (ny > y1) ny = y1;
    } else {
        nx = slots[s].camx; ny = slots[s].camy;     // dead: keep watching where they fell
    }
    float dx = nx - camx, dy = ny - camy;
    uint32_t saved[5] = { R32(app + 80), R32(app + 84), R32(app + 600), R32(app + 604), R32(app + 572) };
    WF32(app + 80, nx); WF32(app + 84, ny);
    WF32(app + 600, F32(app + 600) + dx); WF32(app + 604, F32(app + 604) + dy);
    W32(app + 572, (uint32_t)s);
    nsaved = 0;
    uint32_t n = R32(app + 628), arr = R32(app + 636);
    for (uint32_t k = 0; arr && k < n && k < 200; k++) shift_sprite_chain(R32(arr + 4 * k), dx, dy);
    shift_sprite_chain(R32(CURSOR_PTR), dx, dy);
    d3d_shift_view(dx, dy);
    slots[s].camx = nx; slots[s].camy = ny; slots[s].has_cam = 1;
    // the guest's values on the game's own status bar (online, where this pass is undone), else the drawn HUD
    guest_hud_native_now = net_mode != NET_OFF && !guest_hud_port && set_native_guest_hud(s);
    if (guest_hud_native_now) { hud_nhidden = 0; hide_sprite(R32(CURSOR_PTR)); }
    else hide_personal_hud();
    guest_call_this(RENDER_FN, gfx, 1, arg);
    restore_hud();
    view_player = s; in_view_pass = 1;
    coop_draw_overlay();
    view_player = 0; in_view_pass = 0; guest_hud_native_now = 0;
    d3d_unshift_view();
    for (int i = 0; i < nsaved; i++) { W32(saved_sp[i].u + 48, saved_sp[i].x); W32(saved_sp[i].u + 52, saved_sp[i].y); }
    W32(app + 80, saved[0]); W32(app + 84, saved[1]); W32(app + 600, saved[2]); W32(app + 604, saved[3]); W32(app + 572, saved[4]);
}

static int test_skip_every;          // NET_TEST: skip drawing every Nth frame (PORT_NET_SKIP)
void host_render_views(void) {
    uint32_t gfx = R.ecx, arg = R32(R.esp), app = app_obj();
    if (net_mode != NET_OFF) {
        int skip = net_skip_render || (test_skip_every > 0 && net_tact() % (uint32_t)test_skip_every == 0);
        // Every client runs the host's view through the engine, because drawing feeds back into the game (the
        // engine's software depth buffer, effects updated while drawn). A guest doesn't show that picture; it
        // then draws its own view in a pass whose guest memory writes are undone.
        int own = net_view_slot();
        net_stack_save();
        if (own <= 0) {
            if (!skip) render_own_view(gfx, arg, 0);
            else guest_call_this(RENDER_FN, gfx, 1, arg);
        } else {
            extern int d3d_draw_off;
            d3d_draw_off = 1;
            guest_call_this(RENDER_FN, gfx, 1, arg);
            d3d_draw_off = 0;
            if (!skip) { net_cow_begin(); render_own_view(gfx, arg, own); net_cow_end(); }
        }
        net_stack_restore();
        R.esp += 4;
        return;
    }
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
        if (!slots[s].active || (!h && !slots[s].has_cam)) { d3d_clear_view(s); continue; }
        W32(app + 572, (uint32_t)s);
        if (h) {
            float hx = (float)F32(h + 48), hy = (float)(F32(h + 52) - F32(h + 56));
            guest_call_this(SET_CAMERA_FN, app, 3, fbits(hx), fbits(hy), 0u);
        } else {
            guest_call_this(SET_CAMERA_FN, app, 3, fbits(slots[s].camx + scr_w * 0.5f), fbits(slots[s].camy + scr_h * 0.5f), 0x10000000u);
        }
        slots[s].camx = (float)F32(app + 80); slots[s].camy = (float)F32(app + 84); slots[s].has_cam = 1;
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
    per_player_views = getenv("PORT_COOP_SPLIT") != NULL;
    if (getenv("PORT_GUEST_HUD")) guest_hud_port = !strcmp(getenv("PORT_GUEST_HUD"), "port");   // else as the page set it
    if (getenv("PORT_NET_SKIP")) test_skip_every = atoi(getenv("PORT_NET_SKIP"));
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

// ---------------------------------------------------------------- calls from the web page
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#define COOP_EXPORT EMSCRIPTEN_KEEPALIVE
#else
#define COOP_EXPORT
#endif
uint32_t d3d_backbuffer_size(void);

COOP_EXPORT void coop_net_set_local_name(const char *name) { coop_set_local_name(name); }
COOP_EXPORT void coop_set_guest_hud(int port_drawn) { guest_hud_port = port_drawn != 0; }   // 1 = the drawn guest HUD

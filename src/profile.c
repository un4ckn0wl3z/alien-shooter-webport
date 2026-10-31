// Account inventory: a signed-in player's money, weapons, ammo and items belong to their lobby account.
//
// The game keeps them in registry keys under its RegPath (PlayerMoney, PlayerWeapon0-9, PlayerAmmo0-9,
// PlayerItem0-11): every level start reads them, every level end and the shop write them. While a profile is
// active, those keys are read from and written to it instead (the registry is still written, as before), and
// the page syncs it with the server (server/inventory.js), which merges in purchases made in the web shop.
// The main menu's New Game and Load copy or reset these keys; those writes are ignored, because the inventory
// is the account's, not a save slot's.
//
// Online, guests use the host's profile as it was when the game started (it travels in the boot package) and
// never sync it, so every client reads the same values.
#include "host.h"
#include "netplay.h"
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#define PROFILE_EXPORT EMSCRIPTEN_KEEPALIVE
#else
#define PROFILE_EXPORT
#endif

#define NW 10
#define NI 12
#define NV (1 + 2 * NW + NI)     // money, weapons, ammo, items
#define APP_PTR 0x00490738u

static int active, readonly, dirty;
static int32_t val[NV];
char g_current_map[64];            // file name of the map loaded last (kernel32.c)

static int key_index(const char *name) {
    if (!strcasecmp(name, "PlayerMoney")) return 0;
    int n;
    if (!strncasecmp(name, "PlayerWeapon", 12) && isdigit((unsigned char)name[12])) { n = atoi(name + 12); return n < NW ? 1 + n : -1; }
    if (!strncasecmp(name, "PlayerAmmo", 10) && isdigit((unsigned char)name[10])) { n = atoi(name + 10); return n < NW ? 1 + NW + n : -1; }
    if (!strncasecmp(name, "PlayerItem", 10) && isdigit((unsigned char)name[10])) { n = atoi(name + 10); return n < NI ? 1 + 2 * NW + n : -1; }
    return -1;
}
static int is_game_key(const char *keypath) {   // the RegPath itself, not a save slot under it
    size_t n = strlen(keypath), m = strlen("\\SOFTWARE\\SigmaTeam\\AlienShooter");
    return n >= m && !strcasecmp(keypath + n - m, "\\SOFTWARE\\SigmaTeam\\AlienShooter");
}
static int in_main_menu(void) {
    return !g_current_map[0] || !strcasecmp(g_current_map, "mainmenu.map") || !strcasecmp(g_current_map, "logo.map");
}

// registry shim (misc.c): 1 when the value comes from the profile
int profile_reg_get(const char *keypath, const char *name, char *out, int outsz) {
    if (!active || !is_game_key(keypath)) return 0;
    int k = key_index(name);
    if (k < 0) return 0;
    snprintf(out, (size_t)outsz, "%d", val[k]);
    return 1;
}
void profile_reg_set(const char *keypath, const char *name, const char *data) {
    // An online guest's copy of the host's inventory (readonly) takes the game's writes like the host's does, or
    // the next level would start from other values on that client (a desync); it is just never synced to an
    // account.
    if (!active || !is_game_key(keypath) || in_main_menu()) return;
    int k = key_index(name);
    if (k < 0) return;
    int32_t v = (int32_t)atol(data);
    if (v != val[k]) { host_log("profile: %s %d -> %d (%s)%c", name, val[k], v, g_current_map, 10); val[k] = v; if (!readonly) dirty = 1; }
}

// how much ammo each weapon holds (VID_AMMO, as 0x43A200 computes it), read without running game code
static int32_t max_ammo(int w) {
    uint32_t app = R32(APP_PTR);
    if (!app || (uint32_t)(10 + w) >= R32(app + 692)) return 0;
    uint32_t vid = R32(app + 696 + 4 * (uint32_t)(10 + w)), link = vid ? R32(vid + 92) : 0;
    if (!vid) return 0;
    uint32_t src = link && R32(link + 624) && R32(link + 64) ? link : vid, p = R32(src + 1116);
    return p ? (int32_t)R32(p + 40) : 0;
}

static const char *parse_array(const char *p, const char *key, int32_t *dst, int n) {
    char pat[32]; snprintf(pat, sizeof pat, "\"%s\"", key);
    const char *s = strstr(p, pat);
    if (!s || !(s = strchr(s, '['))) return NULL;
    s++;
    for (int i = 0; i < n; i++) {
        while (*s == ' ' || *s == ',') s++;
        if (*s == ']') break;
        dst[i] = (int32_t)strtol(s, (char **)&s, 10);
    }
    return s;
}

// ---------------------------------------------------------------- calls from the web page
// the account's inventory, as the server stores it ({"money":..,"weapons":[..],"ammo":[..],"items":[..]})
PROFILE_EXPORT void profile_set(const char *json, int ro) {
    int32_t v[NV]; memset(v, 0, sizeof v);
    const char *m = strstr(json, "\"money\"");
    if (m && (m = strchr(m, ':'))) v[0] = (int32_t)strtol(m + 1, NULL, 10);
    parse_array(json, "weapons", v + 1, NW);
    parse_array(json, "ammo", v + 1 + NW, NW);
    parse_array(json, "items", v + 1 + 2 * NW, NI);
    memcpy(val, v, sizeof val);
    active = 1; readonly = ro; dirty = 0;
    host_log("profile: %s inventory, money %d\n", ro ? "host's" : "account", val[0]);
}
// first time for this account: start from this browser's own inventory (or a new game's)
int reg_read_game_value(const char *name, char *out, int outsz);   // misc.c
PROFILE_EXPORT void profile_seed(void) {
    char buf[64];
    for (int k = 0; k < NV; k++) {
        char name[32];
        if (k == 0) snprintf(name, sizeof name, "PlayerMoney");
        else if (k <= NW) snprintf(name, sizeof name, "PlayerWeapon%d", k - 1);
        else if (k <= 2 * NW) snprintf(name, sizeof name, "PlayerAmmo%d", k - 1 - NW);
        else snprintf(name, sizeof name, "PlayerItem%d", k - 1 - 2 * NW);
        val[k] = reg_read_game_value(name, buf, sizeof buf) ? (int32_t)atol(buf) : 0;
    }
    if (!reg_read_game_value("PlayerMoney", buf, sizeof buf)) {   // never played here: a new game's kit
        val[0] = 20; val[1 + 1] = 1; val[1 + NW + 1] = 999999; val[1 + 2 * NW + 7] = 2;
    }
    active = 1; readonly = 0; dirty = 1;
    host_log("profile: new account inventory from this browser, money %d\n", val[0]);
}
PROFILE_EXPORT int profile_take_dirty(void) { int d = dirty; dirty = 0; return d; }
PROFILE_EXPORT int profile_is_dirty(void) { return dirty; }
PROFILE_EXPORT void profile_mark_dirty(void) { if (active && !readonly) dirty = 1; }   // a sync failed: try again
PROFILE_EXPORT const char *profile_get(void) {
    static char out[1024];
    int n = snprintf(out, sizeof out, "{\"money\":%d,\"weapons\":[", val[0]);
    for (int i = 0; i < NW; i++) n += snprintf(out + n, sizeof out - (size_t)n, "%s%d", i ? "," : "", val[1 + i] ? 1 : 0);
    n += snprintf(out + n, sizeof out - (size_t)n, "],\"ammo\":[");
    for (int i = 0; i < NW; i++) n += snprintf(out + n, sizeof out - (size_t)n, "%s%d", i ? "," : "", val[1 + NW + i]);
    n += snprintf(out + n, sizeof out - (size_t)n, "],\"items\":[");
    for (int i = 0; i < NI; i++) n += snprintf(out + n, sizeof out - (size_t)n, "%s%d", i ? "," : "", val[1 + 2 * NW + i]);
    n += snprintf(out + n, sizeof out - (size_t)n, "]");
    int known = 0;
    for (int i = 0; i < NW; i++) if (max_ammo(i)) known = 1;
    if (known) {
        n += snprintf(out + n, sizeof out - (size_t)n, ",\"maxAmmo\":[");
        for (int i = 0; i < NW; i++) n += snprintf(out + n, sizeof out - (size_t)n, "%s%d", i ? "," : "", max_ammo(i));
        n += snprintf(out + n, sizeof out - (size_t)n, "]");
    }
    snprintf(out + n, sizeof out - (size_t)n, "}");
    return out;
}

// native test: PORT_PROFILE='{"money":..,"weapons":[..],..}' plays with that account inventory
void profile_init(void) {
    const char *p = getenv("PORT_PROFILE");
    if (p && *p) profile_set(p, getenv("PORT_PROFILE_RO") != NULL);   // _RO: as an online guest holds the host's
}

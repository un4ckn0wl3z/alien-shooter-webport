// Online play: every player runs the whole game in their own browser, and only input travels (lockstep).
//
// The engine is deterministic given its input and clock: it even ships a demo recorder (0x40E660) that stores
// just the game time and the input block. So the host plays normally, and after each frame's message pump
// (hook at 0x405199, the tact's call to the frame function) packs this frame's input into a bundle:
//   - the host's input block (app+592, 32 bytes: flags, wheel, cursor, last char/key), which drives the menus,
//     the scripts and player 1's hero;
//   - each guest's latest input (flags, cursor in world coordinates, a pending key press);
//   - join/leave events, applied at this frame on every client.
// The host sends the bundle to the lobby server, which relays it to the guests and keeps a log of all bundles.
// A guest simulates frame N only once it has bundle N, overwriting its own input block with the host's, so
// every client computes the same game. A guest that joins later boots from the host's starting save files and
// replays the log at full speed (without drawing) until it catches up.
//
// What would make clients differ is kept out of the simulation: timeGetTime() follows the frame number (the
// engine seeds rand() with it at each map load), window focus changes are ignored, and each client draws its
// own player's camera and HUD in a render pass that puts every moved sprite back exactly (coop.c).
// Every 60th frame the host puts a checksum of the game state into the bundle; a guest that computes a
// different value reports a desync.
#include "host.h"
#include "coop.h"
#include "netplay.h"
#include <stdio.h>
#include <stdlib.h>
#include <stddef.h>
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#define NET_EXPORT EMSCRIPTEN_KEEPALIVE
#else
#define NET_EXPORT
#endif

#define APP_PTR        0x00490738u
#define FRAME_FN       0x0040F210u   // app frame function: clock, input reset, map change, message pump
#define RNG_STATE      0x0048D120u   // CRT rand() state
#define GAME_TIME      0x004905FCu   // game time (ms, scaled by game speed; stops while paused)
#define UNIT_LIST_PTR  0x00492B6Cu   // world object; +52 = unit array (count at +4, items at +12)
#define INPUT_OFF      592
#define INPUT_SIZE     32
#define CRC_EVERY      60

int net_mode, net_local, net_skip_render;
static uint32_t tact;
static FILE *record;
static uint32_t checks_ok;             // guest: checksums that matched the host's
uint32_t net_checks_ok(void) { return checks_ok; }                 // native test: the bundles a run produced (PORT_NET_RECORD), to replay as a guest
static int view_slot;                // NET_TEST: draw this player's view (tests that drawing doesn't change the game)

#pragma pack(push, 1)
typedef struct { uint32_t flags; float wx, wy; uint8_t chr, key, pad[2]; } NetInput;
// type 1 = join (with the guest's loadout from their account: weapons as a bit mask, ammo, armour 0-3), 2 = leave
typedef struct { uint8_t type, slot; char name[30]; uint16_t weapons; uint8_t armour, pad; int32_t ammo[10]; } NetEvent;
typedef struct {
    uint32_t frame;
    uint32_t crc;                    // state checksum at this frame (every CRC_EVERY frames), else 0
    uint8_t input[INPUT_SIZE];       // the host's input block
    NetInput guest[COOP_MAX_PLAYERS - 1];
    uint8_t nev;
    NetEvent ev[4];
} Bundle;
#pragma pack(pop)
#define BUNDLE_HEAD offsetof(Bundle, ev)

uint32_t net_tact(void) { return tact; }

// Game code can read stack locals it never set, and so see whatever earlier calls left below the stack
// pointer. Drawing (each client draws a different view) and the port's own calls into the game outside the
// frame leave different leftovers on each client, so the area below the stack pointer is saved before them
// and written back after.
#define STACK_SAVE (512 * 1024)
static uint8_t stack_copy[4][STACK_SAVE];
static uint32_t stack_at[4];
static int stack_depth;
void net_stack_save(void) {
    if (net_mode == NET_OFF || stack_depth >= 4) { stack_depth++; return; }
    uint32_t lo = R.esp - STACK_SAVE;
    stack_at[stack_depth] = lo;
    memcpy(stack_copy[stack_depth], G + lo, STACK_SAVE);
    stack_depth++;
}
void net_stack_restore(void) {
    if (--stack_depth < 0) { stack_depth = 0; return; }
    if (net_mode == NET_OFF || stack_depth >= 4) return;
    memcpy(G + stack_at[stack_depth], stack_copy[stack_depth], STACK_SAVE);
}
int net_view_slot(void) { return net_mode == NET_TEST ? view_slot : net_local; }

// ---------------------------------------------------------------- clock
// 60 frames per second of game clock. A loop that waits for the clock inside one frame would never end, so a
// value read very many times in one frame creeps forward (by the same amount on every client).
static uint32_t clock_reads, clock_bump, clock_tact;
uint32_t net_clock(void) {
    if (clock_tact != tact) { clock_tact = tact; clock_reads = 0; }
    if (++clock_reads > 1000000) { clock_reads = 0; clock_bump++; }
    return 100000u + (uint32_t)((uint64_t)tact * 1000 / 60) + clock_bump;
}

// ---------------------------------------------------------------- state checksum
static uint32_t crc_mix(uint32_t h, uint32_t v) {
    for (int i = 0; i < 4; i++) { h ^= (v >> (8 * i)) & 0xff; h *= 16777619u; }
    return h;
}
static uint32_t state_crc(uint32_t *units) {
    uint32_t h = 2166136261u;
    h = crc_mix(h, R32(RNG_STATE));
    h = crc_mix(h, R32(GAME_TIME));
    uint32_t world = R32(UNIT_LIST_PTR), n = world ? R32(world + 56) : 0, arr = world ? R32(world + 64) : 0;
    if (n > 200000) n = 0;
    h = crc_mix(h, n);
    for (uint32_t i = 0; arr && i < n; i++) {
        uint32_t u = R32(arr + 4 * i);
        if (!u || u >= GUEST_SIZE) continue;
        uint32_t vid = R32(u + 28);
        h = crc_mix(h, vid ? R32(vid + 4) : 0);
        h = crc_mix(h, R32(u + 40));
        h = crc_mix(h, R32(u + 48));
        h = crc_mix(h, R32(u + 52));
        h = crc_mix(h, R32(u + 56));
    }
    if (units) *units = n;
    return h ? h : 1;
}

// ---------------------------------------------------------------- host side
static NetInput latest[COOP_MAX_PLAYERS];     // each guest's latest input; chr/key stay until sent once
static NetEvent pending_ev[16];
static int npending_ev;

static NetEvent *queue_event(int type, int slot, const char *name) {
    static NetEvent spare;
    if (npending_ev >= 16) return &spare;
    NetEvent *e = &pending_ev[npending_ev++];
    memset(e, 0, sizeof *e);
    e->type = (uint8_t)type; e->slot = (uint8_t)slot;
    if (name) snprintf(e->name, sizeof e->name, "%s", name);
    return e;
}

// ---------------------------------------------------------------- guest side: received bundles
static uint8_t *queue; static size_t qlen, qcap, qpos;
static int nqueued;

static void apply_bundle(const Bundle *b) {
    for (int i = 0; i < b->nev && i < 4; i++) {
        const NetEvent *e = &b->ev[i];
        char name[31]; memcpy(name, e->name, 30); name[30] = 0;
        if (e->type == 1) { coop_set_slot(e->slot, 1, name); coop_set_loadout(e->slot, e->weapons, e->armour, e->ammo); }
        else if (e->type == 2) coop_set_slot(e->slot, 0, NULL);
    }
    for (int s = 1; s < COOP_MAX_PLAYERS; s++) {
        const NetInput *g = &b->guest[s - 1];
        coop_set_input_world(s, g->flags, g->wx, g->wy, g->chr, g->key);
    }
}

static void desync(uint32_t frame, uint32_t want, uint32_t have, uint32_t units) {
    static int reported;
    host_log("netplay: DESYNC at frame %u: host %08x, here %08x (%u units)\n", frame, want, have, units);
    if (reported++) return;
#ifdef __EMSCRIPTEN__
    EM_ASM({ if (Module.onNetDesync) Module.onNetDesync($0); }, frame);
#endif
}

// recompiler hook at 0x405199 in the tact: "call 0x40F210" (the frame function, ecx = app)
void host_frame_input(void) {
    uint32_t self = R.ecx;
    tact++;
    uint32_t r = guest_call_this(FRAME_FN, self, 0);
    R.eax = r;
    if (net_mode == NET_OFF || r) return;
    uint32_t app = R32(APP_PTR);
    Bundle b;
    memset(&b, 0, sizeof b);
    if (net_mode == NET_GUEST) {
        if (qpos + BUNDLE_HEAD > qlen) { host_log("netplay: no input for frame %u\n", tact); return; }
        memcpy(&b, queue + qpos, BUNDLE_HEAD);
        size_t len = BUNDLE_HEAD + (size_t)b.nev * sizeof(NetEvent);
        memcpy(&b, queue + qpos, len);
        qpos += len; nqueued--;
        if (qpos == qlen) qpos = qlen = 0;
        if (b.frame != tact) host_log("netplay: bundle for frame %u arrived at frame %u\n", b.frame, tact);
        if (b.crc) { uint32_t units, mine = state_crc(&units); if (mine != b.crc) desync(tact, b.crc, mine, units); else checks_ok++; }
        memcpy(G + app + INPUT_OFF, b.input, INPUT_SIZE);
    } else {
        b.frame = tact;
        if (tact % CRC_EVERY == 0) {
            uint32_t units;
            b.crc = state_crc(&units);
            if (net_mode == NET_TEST) host_log("crc @%u %08x units %u heap %u\n", tact, b.crc, units, heap_used_bytes());
        }
        memcpy(b.input, G + app + INPUT_OFF, INPUT_SIZE);
        for (int s = 1; s < COOP_MAX_PLAYERS; s++) {
            NetInput *g = &latest[s];
            uint32_t f; float wx, wy;
            if (coop_bots()) {                  // native test bots (the stack copies cost 1 MB per player)
                net_stack_save();
                if (coop_bot_input(s, &f, &wx, &wy)) { g->flags = f; g->wx = wx; g->wy = wy; }
                net_stack_restore();
            }
            b.guest[s - 1] = *g;
            g->chr = g->key = 0;
        }
        while (npending_ev > 0 && b.nev < 4) {
            b.ev[b.nev++] = pending_ev[0];
            memmove(pending_ev, pending_ev + 1, sizeof pending_ev[0] * (size_t)--npending_ev);
        }
#ifdef __EMSCRIPTEN__
        if (net_mode == NET_HOST)
            EM_ASM({ if (Module.netOnBundle) Module.netOnBundle(HEAPU8.slice($0, $0 + $1)); }, &b, (int)(BUNDLE_HEAD + b.nev * sizeof(NetEvent)));
#endif
        if (record) { fwrite(&b, 1, BUNDLE_HEAD + b.nev * sizeof(NetEvent), record); fflush(record); }
    }
    apply_bundle(&b);
    R.ecx = self;
    R.eax = r;
}

int net_pending(void) { return nqueued; }

void net_push_bundles(const uint8_t *data, int len);
// Native tests: PORT_NET_TEST=1 runs as a host with the virtual clock and logs checksums (PORT_NET_RECORD=file
// also writes the bundles); PORT_NET_REPLAY=file runs as a guest from those bundles, drawing PORT_NET_VIEW's view.
void net_init(void) {
    const char *t = getenv("PORT_NET_TEST"), *replay = getenv("PORT_NET_REPLAY");
    if (getenv("PORT_NET_VIEW")) view_slot = atoi(getenv("PORT_NET_VIEW"));
    if (replay && *replay) {
        FILE *f = fopen(replay, "rb");
        if (!f) { host_log("netplay: cannot read %s\n", replay); return; }
        fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
        uint8_t *data = malloc((size_t)n + 1);
        if (fread(data, 1, (size_t)n, f) != (size_t)n) n = 0;
        fclose(f);
        net_push_bundles(data, (int)n);
        free(data);
        net_mode = NET_GUEST;
        net_local = view_slot;
        host_log("netplay: replaying %d bundles from %s as player %d\n", nqueued, replay, net_local + 1);
        return;
    }
    if (t && *t && *t != '0') {
        net_mode = NET_TEST;
        if (getenv("PORT_NET_RECORD")) record = fopen(getenv("PORT_NET_RECORD"), "wb");
        host_log("netplay: determinism test (virtual clock, checksums every %d frames, drawing player %d's view)\n", CRC_EVERY, view_slot + 1);
    }
}

// ---------------------------------------------------------------- calls from the web page
// mode 1 = host, 2 = guest; called before the game starts
NET_EXPORT void net_configure(int mode, int slot) {
    net_mode = mode == 1 ? NET_HOST : mode == 2 ? NET_GUEST : NET_OFF;
    net_local = slot;
    host_log("netplay: %s, player %d\n", net_mode == NET_HOST ? "hosting" : net_mode == NET_GUEST ? "guest" : "off", slot + 1);
}
// host: a guest joined / left (applied at the next frame on every client). loadout: "weapon mask,armour,ammo0,..,
// ammo9" from the guest's account, or empty
NET_EXPORT void net_host_join(int slot, const char *name, const char *loadout) {
    if (slot <= 0 || slot >= COOP_MAX_PLAYERS) return;
    memset(&latest[slot], 0, sizeof latest[slot]);
    NetEvent *e = queue_event(1, slot, name);
    if (loadout && *loadout) {
        char *p = (char *)loadout;
        e->weapons = (uint16_t)strtol(p, &p, 10);
        if (*p == ',') e->armour = (uint8_t)strtol(p + 1, &p, 10);
        for (int i = 0; i < 10 && *p == ','; i++) e->ammo[i] = (int32_t)strtol(p + 1, &p, 10);
    }
}
NET_EXPORT void net_host_leave(int slot) { if (slot > 0 && slot < COOP_MAX_PLAYERS) queue_event(2, slot, NULL); }
// host: a guest's input (cursor already in world coordinates)
NET_EXPORT void net_host_input(int slot, int flags, float wx, float wy, int chr, int key) {
    if (slot <= 0 || slot >= COOP_MAX_PLAYERS) return;
    NetInput *g = &latest[slot];
    g->flags = (uint32_t)flags; g->wx = wx; g->wy = wy;
    if (key) { g->key = (uint8_t)key; g->chr = (uint8_t)chr; }
}
// guest: bundles from the host, in order (a message may hold several back to back)
NET_EXPORT void net_push_bundles(const uint8_t *data, int len) {
    if (len <= 0) return;
    if (qlen + (size_t)len > qcap) {
        if (qpos) { memmove(queue, queue + qpos, qlen - qpos); qlen -= qpos; qpos = 0; }
        if (qlen + (size_t)len > qcap) { qcap = (qlen + (size_t)len) * 2 + 65536; queue = realloc(queue, qcap); }
    }
    memcpy(queue + qlen, data, (size_t)len);
    qlen += (size_t)len;
    for (int off = 0; off + (int)BUNDLE_HEAD <= len; ) {
        int nev = data[off + BUNDLE_HEAD - 1];
        off += (int)BUNDLE_HEAD + nev * (int)sizeof(NetEvent);
        nqueued++;
    }
}
NET_EXPORT int net_queued(void) { return nqueued; }
NET_EXPORT int net_frame(void) { return (int)tact; }
// guest: this player's input; the cursor is converted from screen to world coordinates with the camera this
// client last drew, and handed back to the page to send to the host
NET_EXPORT void net_guest_input(int flags, int sx, int sy, int chr, int key) {
    float camx = 0, camy = 0;
    coop_view_camera(net_local, &camx, &camy);
#ifdef __EMSCRIPTEN__
    EM_ASM({ if (Module.netSendInput) Module.netSendInput($0, $1, $2, $3, $4); }, flags, (double)(sx + camx), (double)(sy + camy), chr, key);
#else
    (void)flags; (void)chr; (void)key; (void)sx; (void)sy;
#endif
}

// ---------------------------------------------------------------- undoable pass (a guest's own view)
// While g_cow is set, the first write to each 4 KB page of guest memory saves the page; net_cow_end() copies
// the pages back (and the allocator's host-side state), so drawing a guest's own view leaves the game as the
// host's view left it.
int g_cow;
uint8_t cow_seen[GUEST_SIZE >> 12];
static uint32_t *cow_pages;
static uint8_t *cow_data;
static size_t cow_n, cow_cap;
void heap_state_save(void);
void heap_state_restore(void);
void cow_page(uint32_t page) {
    if (cow_n == cow_cap) {
        cow_cap = cow_cap ? cow_cap * 2 : 2048;
        cow_pages = realloc(cow_pages, cow_cap * sizeof *cow_pages);
        cow_data = realloc(cow_data, cow_cap * 4096);
    }
    cow_seen[page] = 1;
    cow_pages[cow_n] = page;
    memcpy(cow_data + cow_n * 4096, G + ((size_t)page << 12), 4096);
    cow_n++;
}
void cow_range(uint32_t a, uint32_t n) {
    if (!n) return;
    for (uint32_t p = a >> 12, q = (a + n - 1) >> 12; p <= q && p < (GUEST_SIZE >> 12); p++) if (!cow_seen[p]) cow_page(p);
}
void net_cow_begin(void) { cow_n = 0; heap_state_save(); g_cow = 1; }
void net_cow_end(void) {
    g_cow = 0;
    for (size_t i = cow_n; i-- > 0; ) {
        memcpy(G + ((size_t)cow_pages[i] << 12), cow_data + i * 4096, 4096);
        cow_seen[cow_pages[i]] = 0;
    }
    cow_n = 0;
    heap_state_restore();
}

// the engine's game clock (ms; it stops while the game is paused), for the page and for tests
NET_EXPORT int net_game_time(void) { return (int)R32(GAME_TIME); }

// Co-op (up to 4 players) interface.
#pragma once
#include <stdint.h>

#define COOP_MAX_PLAYERS 4

typedef struct {
    uint32_t flags;      // input flags, see coop.c
    int x, y;            // cursor in game screen coordinates
    uint32_t chr, key;   // last character / virtual key
    int world;           // online: the cursor is wx, wy in world coordinates instead
    float wx, wy;
} CoopInput;

void coop_init(void);
void coop_set_slot(int slot, int active, const char *name);   // slot 1..3 = players 2..4
void coop_set_input(int slot, const CoopInput *in);
void coop_set_local_name(const char *name);
int coop_player_count(void);
const char *coop_player_name(int player);
uint32_t coop_hero(int player);
int coop_label_pos(int player, float *x, float *y, int *hp_percent);
void coop_draw_overlay(void);
void coop_set_input_world(int slot, uint32_t flags, float wx, float wy, uint32_t chr, uint32_t key);
void coop_view_camera(int slot, float *x, float *y);
int coop_bots(void);
int coop_bot_input(int slot, uint32_t *flags, float *wx, float *wy);
void net_host_join(int slot, const char *name, const char *loadout);   // netplay.c
void coop_set_loadout(int slot, uint32_t weapons, uint32_t armour, const int32_t *ammo);

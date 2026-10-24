// Co-op (up to 4 players) interface.
#pragma once
#include <stdint.h>

#define COOP_MAX_PLAYERS 4

typedef struct {
    uint32_t flags;      // input flags, see coop.c
    int x, y;            // cursor in game screen coordinates
    uint32_t chr, key;   // last character / virtual key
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

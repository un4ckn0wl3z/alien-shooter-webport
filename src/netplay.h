// Online play (lockstep) interface, see netplay.c.
#pragma once
#include <stdint.h>

enum { NET_OFF, NET_HOST, NET_GUEST, NET_TEST };

extern int net_mode;          // NET_OFF: normal play; NET_TEST: native determinism test (virtual clock, checksums)
extern int net_local;         // this player's slot (0 = host)
extern int net_skip_render;   // set while a guest catches up: frames are simulated without drawing

void net_init(void);
uint32_t net_clock(void);     // timeGetTime() while online: derived from the frame number
uint32_t net_tact(void);      // frames simulated since start (every mode)
int net_pending(void);        // guest: input bundles received and not yet simulated
int net_view_slot(void);      // whose camera this client draws (the local player; NET_TEST: PORT_NET_VIEW)
void net_stack_save(void);    // keep calls outside the game frame from leaving traces on the guest stack
void net_stack_restore(void);
void net_cow_begin(void);     // start a pass whose guest memory writes are undone by net_cow_end()
void net_cow_end(void);

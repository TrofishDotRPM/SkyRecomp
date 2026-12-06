// Co-op objects (runtime/hle/coop_object.c): pots, crates and barrels one player breaks, broken in the other's game too.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#include "../cpu.h"

void coop_object_init(uint8_t (*stage)(void));  // once (stage: a hash of this player's stage)
void coop_object_set_on(bool on);               // connected, with a save in play: breaks here are sent
void coop_object_receive(const uint8_t *d, int size);  // a COOP_BLOB_OBJECT message (any thread)
void coop_object_tick(Cpu *c);                  // the game's thread, once a frame with a save in play

#pragma once

#include <cstdint>

namespace crackdown::cheats {

// Once per frame on the game thread: applies the refills that turning a cheat on asks for.
void RunGameTick(uint8_t* base);

// Whether the last frame had a single-player session with a controlled player, so the cheats can act.
bool Available();

// The Character the local player controls, or 0.
uint32_t LocalPlayerCharacter(uint8_t* base);

// Fills the clip and reserve of the weapons a character holds (thrown weapons excluded).
void RefillCharacterWeapons(uint8_t* base, uint32_t character);

}  // namespace crackdown::cheats

namespace crackdown {
// Test-only co-op god mode (crowd_capacity.cpp): true when `character` is one of the two co-op players and
// crackdown_coop_godmode is on.
bool CoopGodmode(uint8_t* base, uint32_t character);
}  // namespace crackdown

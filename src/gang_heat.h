#pragma once

#include <cstdint>

namespace rex::ui {
class IUISystem;
}  // namespace rex::ui

namespace crackdown {

// The local player's heat with the gang that is angriest at them, worked out each simulation step
// (gang_aggression.cpp): 0..5 stars, 5 meaning the gang is at its max rating; `hunting` while any gang has its
// enforcer squads out after the local player.
struct GangHeat {
  int stars = 0;
  bool hunting = false;
  int agency_stars = 0;  // heat with the Agency's Peacekeepers (gang 1), same scale
  bool agency_hunting = false;
};
GangHeat LocalGangHeat();

// Adds the star row under the game's own hunt icons (gang_heat_hud.cpp).
void CreateGangHeatHud(rex::ui::IUISystem& ui);

// Removes it again; call before the UI system is released.
void DestroyGangHeatHud();

}  // namespace crackdown

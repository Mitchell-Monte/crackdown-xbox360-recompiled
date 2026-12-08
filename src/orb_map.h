#pragma once

namespace rex::ui {
class ImGuiDrawer;
}  // namespace rex::ui

namespace crackdown::orb_map {

// Adds the overlay that marks uncollected agility and hidden orbs on the minimap and the pause menu's map.
void CreateOverlay(rex::ui::ImGuiDrawer* drawer);

// Whether the in-game HUD (the minimap) is on screen: drawn lately, with no screen change fading over it.
bool HudShowing();

}  // namespace crackdown::orb_map

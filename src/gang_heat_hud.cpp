// Gang heat stars: a row of five stars under the game's own hunt warning (the two red icons at the top right of the
// HUD), lit by the local player's heat with the angriest gang (LocalGangHeat, gang_aggression.cpp). Drawn in the same
// style as those icons: red (220, 1, 1) with a white rim and a soft white glow, unlit stars dim and see-through. While
// a gang is hunting the player the lit stars pulse. Shown only while the HUD is (orb_map::HudShowing), and only with
// some heat, so it stays out of menus, cutscenes and calm streets. With Agency heat on, a blue row under it shows the
// local player's heat with the Agency's Peacekeepers.

#include "gang_heat.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>

#include <imgui.h>

#include <rex/ui/ui_system.h>

#include "aspect_ratio.h"
#include "orb_map.h"
#include "orb_map_rules.h"
#include "setting_access.h"
#include "settings.h"

namespace crackdown {
namespace {

// Layout units (1280 x 720). The hunt icons are centred at about (1088, 71) and (1161, 71) with a radius of 29; the
// row sits centred under them.
constexpr float kRowCentreX = 1124.5f;
constexpr float kRowY = 119.0f;
constexpr float kRowGap = 26.0f;  // the Agency's row under the gang row
constexpr float kSpacing = 25.0f;
constexpr float kOuterRadius = 11.0f;
constexpr float kInnerRadius = 4.6f;

using Star = std::array<ImVec2, 10>;

Star StarPoints(ImVec2 centre, float outer_x, float outer_y) {
  Star points;
  constexpr float kPi = 3.14159265f;
  for (int i = 0; i < 10; ++i) {
    const float angle = -kPi / 2.0f + float(i) * kPi / 5.0f;
    const float r = (i % 2 == 0) ? 1.0f : kInnerRadius / kOuterRadius;
    points[i] = ImVec2(centre.x + std::cos(angle) * outer_x * r, centre.y + std::sin(angle) * outer_y * r);
  }
  return points;
}

ImU32 WithAlpha(int r, int g, int b, float alpha) {
  return IM_COL32(r, g, b, int(std::clamp(alpha, 0.0f, 1.0f) * 255.0f + 0.5f));
}

class GangHeatHud final : public rex::ui::DialogBase {
 public:
  bool Draw(ImGuiIO& io) override {
    DrawStars(io);
    return true;
  }

 private:
  void DrawStars(ImGuiIO& io) {
    if (!crackdown::Settings().show_gang_stars.Get()) return;
    const GangHeat heat = LocalGangHeat();
    const bool gang_row = heat.stars > 0;
    const bool agency_row = heat.agency_stars > 0 && crackdown::Settings().agency_heat.Get();
    if ((!gang_row && !agency_row) || !orb_map::HudShowing()) return;
    const AspectRatio aspect = ParseAspectRatio(crackdown::Settings().aspect_ratio.Get());
    const orb_map::LayoutToWindow window = orb_map::MapLayoutToWindow(
        io.DisplaySize.x, io.DisplaySize.y, float(CanvasWidth(aspect)), float(kCanvasHeight),
        SettingBool("present_letterbox"));
    if (window.scale_x <= 0.0f || window.scale_y <= 0.0f) return;
    ImDrawList* draw = ImGui::GetBackgroundDrawList();
    // Gang heat in the hunt icons' red; the Agency's heat in blue, on the row under it (or in its place).
    if (gang_row) DrawRow(draw, window, kRowY, heat.stars, heat.hunting, {220, 1, 1}, {60, 0, 0});
    if (agency_row) {
      DrawRow(draw, window, gang_row ? kRowY + kRowGap : kRowY, heat.agency_stars, heat.agency_hunting, {30, 110, 255},
              {0, 20, 70});
    }
  }

  struct Rgb {
    int r, g, b;
  };

  static void DrawRow(ImDrawList* draw, const orb_map::LayoutToWindow& window, float row_y, int stars, bool hunting,
                      Rgb lit_colour, Rgb unlit_colour) {
    // Hunting: lit stars throb about once a second, like the game's own warning flash.
    float pulse = 1.0f;
    if (hunting) {
      const double t = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
      pulse = 0.72f + 0.28f * float(0.5 + 0.5 * std::sin(t * 6.2831853 * 1.1));
    }
    const float sx = window.scale_x, sy = window.scale_y;
    const float rim = std::max(1.0f, 1.6f * sy);
    for (int i = 0; i < 5; ++i) {
      const float lx = kRowCentreX + (float(i) - 2.0f) * kSpacing;
      const ImVec2 centre(window.left + lx * sx, window.top + row_y * sy);
      const Star body = StarPoints(centre, kOuterRadius * sx, kOuterRadius * sy);
      if (i < stars) {
        // Soft white glow, then the coloured body and a white rim.
        const Star glow = StarPoints(centre, (kOuterRadius + 3.0f) * sx, (kOuterRadius + 3.0f) * sy);
        draw->AddPolyline(glow.data(), int(glow.size()), WithAlpha(255, 255, 255, 0.18f * pulse), ImDrawFlags_Closed,
                          3.0f * sy);
        draw->AddConcavePolyFilled(body.data(), int(body.size()),
                                   WithAlpha(lit_colour.r, lit_colour.g, lit_colour.b, 0.95f * pulse));
        draw->AddPolyline(body.data(), int(body.size()), WithAlpha(255, 255, 255, 0.95f * pulse), ImDrawFlags_Closed,
                          rim);
      } else {
        draw->AddConcavePolyFilled(body.data(), int(body.size()),
                                   WithAlpha(unlit_colour.r, unlit_colour.g, unlit_colour.b, 0.45f));
        draw->AddPolyline(body.data(), int(body.size()), WithAlpha(255, 255, 255, 0.40f), ImDrawFlags_Closed, rim);
      }
    }
  }
};

GangHeatHud g_overlay;
rex::ScopeGuard g_guard;

}  // namespace

void CreateGangHeatHud(rex::ui::IUISystem& ui) { g_guard = ui.AddDialog(g_overlay); }

void DestroyGangHeatHud() { g_guard = {}; }

}  // namespace crackdown

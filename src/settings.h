#pragma once

#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>

#include <cstdint>

#include "field_of_view_math.h"
#include "getting_busy.h"
#include "setting_access.h"
#include "trg/settings.h"
#include "ui_fit.h"

#include "window_placement.h"

namespace crackdown {

// The port's own settings. Players' files keep the v0.10 names (crackdown_frame_rate and so on); setting_access.cpp maps
// them to these.
class CrackdownSettings : public rex::SettingOwner {
 public:
  CrackdownSettings() : SettingOwner("crackdown") {}

  REX_SETTING(bool, launcher, true, "Show the launcher before the game starts (hold Shift at start to force it)");
  REX_SETTING(bool, skip_launcher, false, "Skip the launcher once (set when the launcher restarts the game)");
  REX_SETTING(bool, skip_intro, false, "Start directly at the title screen");
  REX_SETTING(bool, free_aim, false, "Free Aim: LT aims without locking on to targets");
  REX_SETTING(bool, pc_driving, false, "PC-style driving: the driving keys replace their other bindings while driving");
  REX_SETTING(std::string, keybind_next_weapon, "WheelUp,WheelDown", "Keys that switch equipment during gameplay");
  REX_SETTING(std::string, keybind_drive_accelerate, "W", "PC-style driving keys that accelerate");
  REX_SETTING(std::string, keybind_drive_reverse, "S", "PC-style driving keys that brake and reverse");
  REX_SETTING(std::string, keybind_drive_left, "A", "PC-style driving keys that steer left");
  REX_SETTING(std::string, keybind_drive_right, "D", "PC-style driving keys that steer right");
  REX_SETTING(bool, getting_busy_enabled, true,
              "Getting Busy Bonus Pack: its weapons, Agency vehicles and activities, which Free-For-All carries");
  REX_SETTING(rex::i32, frame_rate, 60,
              "Frame rate: 30 (the console's), 60, 90, 120, 144, 165, 240, or 0 for unlimited; other values use 60");
  REX_SETTING(bool, show_fps, true, "Show the frame rate in the window title");
  REX_SETTING(bool, show_render_resolution, false, "Show the render resolution in the window title");
  REX_SETTING(bool, show_frame_counter, false, "Show the frame rate in the corner (F2 toggles it while playing)");
  REX_SETTING(std::string, msaa_mode, "2x",
              "Multisampling: off (single-sample render targets), 2x, or 4x (draws the game's 2x targets with 4x MSAA "
              "for GPUs or drivers whose native 2x MSAA misrenders)",
              rex::Allowed("off", "2x", "4x"));
  REX_SETTING(rex::i32, log_max_file_size_mb, 30,
              "Size at which a session log stops taking routine lines, 0 for no limit", rex::Range{0, 1024});
  REX_SETTING(bool, detailed_logging, true, "Keep logs for normal sessions (crash logs are always preserved)");
  REX_SETTING(std::string, graphics_adapter, "auto",
              "Graphics card: the index the backend's adapter setting takes; anything else uses the first adapter");
  REX_SETTING(std::string, aspect_ratio, "16:9",
              "Aspect ratio the game renders in: 16:9, 16:10, 21:9, 32:9, 4:3, 5:4, or auto for the display's shape");
  REX_SETTING(rex::i32, field_of_view, fov::kOriginalDegrees,
              "Field of view of the game camera: degrees across a 4:3 picture; 70 is the original view",
              rex::Range{fov::kMinDegrees, fov::kMaxDegrees});
  REX_SETTING(std::string, language, "en-US",
              "Language of the game, the launcher and the overlays: en-US, pt-BR, fr-FR and so on");
  REX_SETTING(rex::i32, launcher_x, 0, "Launcher window left edge, written by the launcher");
  REX_SETTING(rex::i32, launcher_y, 0, "Launcher window top edge, written by the launcher");
  REX_SETTING(rex::i32, launcher_width, 0, "Launcher window restored width, written by the launcher");
  REX_SETTING(rex::i32, launcher_height, 0, "Launcher window restored height, written by the launcher");
  REX_SETTING(bool, launcher_maximized, false, "Launcher window was maximized when closed");
  REX_SETTING(bool, launcher_fullscreen, false, "Launcher was left in its own F11 fullscreen, written by the launcher");
  REX_SETTING(std::string, window_size_units, "",
              "Units of ui.window_width and ui.window_height: physical, or empty for the old logical pixels that the "
              "next start converts");
  REX_SETTING(bool, launcher_handoff, false, "Process was started via a launcher-to-game handoff");
  REX_SETTING(rex::i32, relaunch_attempt, 0, "Bounded relaunch attempt counter to prevent relaunch loops");
  REX_SETTING(bool, sharp_hud_text, true,
              "Redraw the HUD's Latin text from Arial at the render resolution; off enlarges the game's own glyphs");
  REX_SETTING(std::string, button_prompts, "auto", "Controller button prompts: auto, xbox or playstation",
              rex::Allowed("auto", "xbox", "playstation"));
  REX_SETTING(rex::i32, debug_frame_dips, 0, "Debug: milliseconds of artificial frame dips");
  REX_SETTING(bool, native_audio_mixer_priority, true, "Raise the audio mixer thread priority");
  REX_SETTING(rex::i32, resolution_scale, 1,
              "Draw resolution scale applied to both axes of gpu.resolution_scale_x and _y", rex::Range{1, 8},
              rex::kRequiresRestart);
  REX_SETTING(bool, cheat_infinite_health, false, "Infinite Health cheat");
  REX_SETTING(rex::i32, cheat_movement_speed, 0, "Movement Speed cheat: 0 (Off), 2, 4, 6, 8 or 10");
  REX_SETTING(rex::i32, cheat_jump_height, 0, "Jump Height cheat: 0 (Off), 2, 4, 6, 8, 10, 15, 20, 25 or 30");
  REX_SETTING(bool, cheat_no_fall_damage, false, "No Fall Damage cheat");
  REX_SETTING(bool, cheat_infinite_ammo, false, "Infinite Ammo cheat");
  REX_SETTING(bool, cheat_infinite_grenades, false, "Infinite Grenades cheat");
  REX_SETTING(bool, cheat_infinite_vehicle_health, false, "Infinite Vehicle Health cheat");
  REX_SETTING(rex::i32, cheat_vehicle_speed, 0, "Vehicle Speed cheat: 0 (Off), 2, 4 or 6");
  REX_SETTING(rex::i32, cheat_agility_orbs_on_map, 0,
              "Uncollected agility orbs: 0 (Off), 1 (Minimap) or 2 (Minimap and world map)");
  REX_SETTING(rex::i32, cheat_hidden_orbs_on_map, 0,
              "Uncollected hidden orbs: 0 (Off), 1 (Minimap) or 2 (Minimap and world map)");
  REX_SETTING(bool, online_enabled, false, "Online play: friends, and the game's own co-op sessions over the internet");
  REX_SETTING(std::string, online_name, "Player", "Name other players see during online play");
  REX_SETTING(bool, online_lobby_visible, false, "Lists this player in the public online Lobby while Online play is on");
  REX_SETTING(bool, online_ping_display, false, "Shows the round trip to the other player during an online session");
  REX_SETTING(std::string, online_connection_test, "",
              "Configuration of the last Connection test finished with Online play on, written by the launcher; empty: "
              "none since Online play was turned on");
  // Co-op Edition. World settings must match on both co-op copies.
  REX_SETTING(rex::i32, bench_seconds, 0,
              "Testing: automated benchmark length in seconds once in the world (0 off; needs crackdown_test_autocoop to reach the world)");
  REX_SETTING(rex::i32, bench_warmup, 20,
              "Testing: benchmark warm-up seconds before recording");
  REX_SETTING(std::string, bench_out, "bench_result.txt",
              "Testing: benchmark summary file");
  REX_SETTING(rex::i32, bench_teleport_every, 20,
              "Testing: repeat the bench teleport every N seconds (0 once)");
  REX_SETTING(std::string, bench_teleport, "",
              "Testing: x,y,z the player is moved to when the benchmark starts (empty: stay)");
  REX_SETTING(bool, coop_diag, false,
              "Testing: co-op desync diagnostics (state rings dumped on error 8, [CAMH] and [STALLMOVE] lines)");
  REX_SETTING(bool, coop_resync, true,
              "Co-op: each copy keeps the other copy's player in step with that copy's own simulation");
  REX_SETTING(bool, coop_test_ammo, false,
              "Testing: in co-op both players' held weapons refill every second, on the same step on both copies");
  REX_SETTING(rex::i32, coop_resync_test_tick, 0,
              "Testing: on this tick copy A turns its copy of player 2 by 0.3 rad (a forced desync)");
  REX_SETTING(bool, coop_reseat, false,
              "Co-op: re-seat the other copy's player in the physics world when fixes stop sticking");
  REX_SETTING(bool, coop_sync_lockon, true,
              "Co-op: the other copy's player locks on to what its owner locked on to");
  REX_SETTING(bool, coop_keep_players_active, true,
              "Co-op: never put a player character to sleep for being far from this copy's camera");
  REX_SETTING(rex::i32, crowd_cap, 1500,
              "Pedestrian pool size: 1500 (original) to 6000. Both co-op copies must match.");
  REX_SETTING(rex::i32, crowd_cap_debug, 0,
              "Crowd cap debug bits (testing only)");
  REX_SETTING(rex::i32, crowd_box_side, 40,
              "Co-op crowd box: half width (m)", rex::Range{5, 200});
  REX_SETTING(rex::i32, crowd_box_up, 40,
              "Co-op crowd box: half height (m)", rex::Range{5, 200});
  REX_SETTING(rex::i32, crowd_box_behind, 15,
              "Co-op crowd box: metres behind the player", rex::Range{0, 200});
  REX_SETTING(rex::i32, crowd_box_ahead, 60,
              "Co-op crowd box: metres ahead of the player", rex::Range{5, 400});
  REX_SETTING(rex::i32, crowd_cam_sx, 80,
              "Co-op synced crowd camera: horizontal scale x100 (game uses 144; smaller = wider)", rex::Range{20, 300});
  REX_SETTING(rex::i32, crowd_cam_sy, 80,
              "Co-op synced crowd camera: vertical scale x100 (game uses 256; smaller = taller)", rex::Range{20, 400});
  REX_SETTING(bool, crowd_box_restore, true,
              "Co-op: crowd job (detail selection) uses the synced camera; draw stages get the real one");
  REX_SETTING(bool, crowd_coop_box, false,
              "Co-op: replace the crowd's camera boxes with one built from synced data (experimental; visible pedestrian-shadow artefacts on the horizon)");
  REX_SETTING(bool, crowd_coop_sync, true,
              "Co-op: crowd detail ranked from the players, not each copy's camera (keeps the crowd in sync)");
  REX_SETTING(bool, coop_godmode, false,
              "Testing: in co-op neither player takes damage (must be set on both copies)");
  REX_SETTING(rex::i32, crowd_slots, 400,
              "Crowd: detailed pedestrian slots (game: 200; must match on both co-op copies)", rex::Range{200, 1000});
  REX_SETTING(bool, crowd_closer_only, true,
              "Crowd: only the nearest pedestrians get detailed (AI) slots, so the slots stop being re-dealt every frame");
  REX_SETTING(rex::i32, crowd_detail_budget, 0,
              "Crowd: detailed slots the closer-only rule aims to use (0 = all but 15)", rex::Range{0, 1000});
  REX_SETTING(rex::i32, coop_pull_count, 0,
              "Testing: pedestrians pulled to the co-op players");
  REX_SETTING(rex::i32, coop_pull_tick, 900,
              "Testing: first crowd pull tick");
  REX_SETTING(rex::i32, coop_pull_every, 150,
              "Testing: crowd pull repeat ticks");
  REX_SETTING(std::string, coop_teleport, "",
              "Testing: co-op teleport target x,y,z (both copies)");
  REX_SETTING(rex::i32, coop_teleport_tick, 1800,
              "Testing: first co-op teleport tick");
  REX_SETTING(rex::i32, coop_teleport_every, 9000,
              "Testing: co-op teleport repeat ticks (0 once)");
  REX_SETTING(std::string, solo_teleport, "",
              "Testing: solo teleport target x,y,z (at the co-op teleport ticks)");
  REX_SETTING(rex::i32, crowd_density, 100,
              "Pedestrian density in percent of the original: 25 to 2000 (above 500 needs crackdown_crowd_cap above 1500)");
  REX_SETTING(rex::i32, traffic_density, 100,
              "Traffic density in percent of the original: 25 to 1000");
  REX_SETTING(rex::i32, traffic_cars, 0,
              "Traffic: cars the city keeps on the road (0 = use crackdown_traffic_density; the game stops near 32; must match on both co-op copies)", rex::Range{0, 1000});
  REX_SETTING(rex::i32, object_pool_scale, 100,
              "Object pools (cars and their drivers) in percent of the original budget: 100 to 500 (must match on both co-op copies)", rex::Range{100, 500});
  REX_SETTING(rex::i32, vehicle_instances, 0,
              "Vehicles that can exist at once: 0 keeps the original 32, else 32 to 255 (256 wraps a byte count to 0 and stops traffic; needs a restart, must match on both co-op copies)", rex::Range{0, 255});
  REX_SETTING(rex::i32, traffic_radius, 0,
              "Traffic cars stay alive within this many metres of the camera: 0 keeps the original 100 (must match on both co-op copies)", rex::Range{0, 400});
  REX_SETTING(bool, debug_watch_knockdown, false,
              "Diagnostic: log the guest code that changes the players' knockdown fields");
  REX_SETTING(bool, debug_watch_aim, false,
              "Diagnostic: log each distinct guest writer of the players' body aim point (+5760) and facing (+5712)");
  REX_SETTING(rex::i32, explosion_size, 100,
              "Explosion reach and push in percent of the original: 50 to 2500 (2500 = Nuclear)");
  REX_SETTING(rex::i32, gang_aggression, 100,
              "Gang aggression in percent (100 = original, up to 1000): kills raise gang heat that much faster and gangs keep hunting you that much longer. Both co-op copies must match.");
  REX_SETTING(rex::i32, agency_test_heat_tick, 0,
              "Testing: at this simulation tick both players get 3 stars of Agency heat (0 = off)");
  REX_SETTING(rex::i32, gang_test_hunt_tick, 0,
              "Testing: at this simulation tick every gang starts hunting both players (0 = off)");
  REX_SETTING(bool, gang_ram, true,
              "Above 100% gang aggression, enforcer drivers break traffic laws and ram instead of chase");
  REX_SETTING(bool, agency_armor, false,
              "Testing: Agency squads at 4-5 stars ride SUVs, military SUVs and APCs (broken: they never spawn)");
  REX_SETTING(rex::i32, gpu_ring_mb, 0,
              "GPU command ring in MB: 0 keeps the original 7, else 7 to 56 (needs a restart)", rex::Range{0, 56});
  REX_SETTING(rex::i32, harpoon_bolt_seconds, 300,
              "Harpoon bolts disappear this many seconds after they are fired (0 = never, as retail). Both co-op copies must match.");
  REX_SETTING(bool, bench_profile, false,
              "Testing: sample the busy threads' stacks while the benchmark records (writes <out>.profile.txt)");
  REX_SETTING(bool, test_autoplay, false,
              "Testing: co-op autoplay (walk, lock on, fire)");
  REX_SETTING(std::string, test_autocoop, "",
              "Testing: menu script run on the pad from the title screen");
  REX_SETTING(rex::i32, test_autoplay_tick, 1800,
              "Testing: autoplay start tick");
  REX_SETTING(bool, show_gang_stars, true,
              "Show gang heat as 0-5 stars under the HUD's hunt warning");
  REX_SETTING(bool, agency_heat, true,
              "Agency heat: civilian and Peacekeeper kills anger the Agency, whose Peacekeeper squads hunt you from 3 stars (blue stars)");
  REX_SETTING(rex::i32, controller, -1,
              "Controller this copy listens to: -1 any, else 0-3 in connection order (co-op on one PC)", rex::Range{-1, 3});
};

// The one instance. The app registers it with the registry in OnConfigure and unregisters it on release.
CrackdownSettings& Settings();


// Allowing tearing is VSync Off. Each platform's presenter has its own setting for it.
#if defined(_WIN32)
inline constexpr char kTearingSetting[] = "d3d12_allow_variable_refresh_rate_and_tearing";
#else
inline constexpr char kTearingSetting[] = "vulkan_allow_present_mode_immediate";
#endif
inline constexpr char kFullscreenKey[] = "fullscreen";

// The cheats the launcher saved become the values the game starts with.
void SyncSavedCheats();

// Makes the file loadable (ReXGlue discards a whole file for one invalid line), then loads it.
void LoadPlayerSettings(const std::filesystem::path& path);

// Removes a renderer choice the runtime cannot select from `file`, keeping the original as a .bak.
void MigrateRendererSetting(const std::filesystem::path& file);

// Renames the flat setting names ReXGlue retired in `file` (retired_settings.h), keeping the original as a .bak.
void MigrateRetiredSettings(const std::filesystem::path& file);

// Moves `file` to the current setting names and drops the settings nothing reads, keeping the original as a .bak.
void MigrateStoredSettings(const std::filesystem::path& file);

// Sets gpu.xenos.native_2x_msaa and gpu.xenos.single_sample_surfaces from the launcher's Multisampling choice.
void ApplyMultisampling(rex::SettingLayer layer = rex::SettingLayer::kRuntime);

// Sets the guest video mode to the Aspect Ratio's canvas, whatever the window size. 16:9 Original sets none. Auto takes
// the display's shape: the monitor when `fullscreen` (by default the current setting), else the window. The video mode
// is read when the title starts, so a later change applies in the next process.
void ApplyAspectRatio(rex::SettingLayer layer = rex::SettingLayer::kRuntime,
                      std::optional<bool> fullscreen = std::nullopt);

// The canvas width this session renders, and the camera aspect it needs, or nullopt for the game's own 16:9 camera.
// Both follow the last ApplyAspectRatio.
int ActiveCanvasWidth();
std::optional<double> ActiveCameraAspect();
// The 16:9 fit of the HUD and XUI frame for that canvas; none for 16:9 Original.
UiFit ActiveUiFit();

// Converts a player file's Window size from logical to physical pixels once; see MigrateWindowSizeUnits.
void MigrateWindowSizeSetting(const std::filesystem::path& path);

// Keeps the player's fullscreen, window size and monitor settings before the launcher sets its own window's.
void RememberPlayerWindow();
// The player's value of a setting, which for the window settings is the one RememberPlayerWindow kept.
std::string PlayerSettingText(std::string_view key);

// Makes the backend's render target path the host one when Internal render resolution is below 100%. The path is
// init-only, so call it while the app configures.
void ApplyInternalRenderPath(rex::SettingLayer layer = rex::SettingLayer::kRuntime);
// Sets gpu.resolution_scale_x and _y, which the backend reads once at start, from the launcher's Render resolution.
void ApplyResolutionScale(rex::SettingLayer layer = rex::SettingLayer::kRuntime);

// Sets the backend's adapter from the launcher's Graphics card choice, which becomes the first adapter when it names none
// that is present. The adapter is init-only, so call it while the app configures.
void ApplyGraphicsAdapter(rex::SettingLayer layer = rex::SettingLayer::kRuntime);

// Shrinks the requested client size, physical pixels, until it and the window frame fit the work area of the display
// the `monitor` setting names. Call before the window exists.
void FitWindowToDisplay();

// The launcher window placement loaded from the player file.
WindowPlacement SavedLauncherPlacement();
bool SavedLauncherFullscreen();

// Edits stay pending until Save() or Apply(), so nothing reaches the window while the launcher is open.
class GameSettings final : public trg::SettingsStore {
 public:
  // The settings file is TOML, so toggles are written as true and false.
  GameSettings() {
    true_value = "true";
    false_value = "false";
  }

  // Takes the settings in effect now as the saved state.
  void Capture(const std::filesystem::path& player_file, const std::filesystem::path& shipped_config);
  // Takes the settings that were not registered at Capture (the Xenos graphics cvars). Call once after
  // SetupPresentation and before the launcher is shown.
  void CaptureLateRegistered();

  std::string Get(std::string_view key, std::string_view def = {}) const override;
  void Set(std::string_view key, std::string value) override;
  bool Save() override;
  // Writes the given values at once. Pending edits stay pending, and Reset never touches them.
  bool SaveNow(const SettingValues& values);
  // Writes one setting now and keeps its saved and pending values in step.
  bool SaveNow(std::string_view key, std::string value);
  void ResetToDefaults() override;

  // Sets the running game's cvars that differ from the pending values, except the window mode.
  void Apply() const;
  // Sets the window mode from the pending value. Call once the launcher is no longer fullscreen.
  void ApplyDisplayMode() const;

  // Records the window settings this process creates its window with.
  void MarkWindowCreated();
  // Whether the pending window size, monitor, VSync or graphics card needs a new process.
  bool WindowChanged() const;
  // Records the pending settings the runtime is built with.
  void MarkRuntimeBuilt();
  // Whether a pending game setting differs from the one the runtime was built with.
  bool RuntimeChanged() const;

 private:
  std::filesystem::path player_file_;
  std::filesystem::path shipped_config_;
  std::map<std::string, std::string> saved_;
  std::map<std::string, std::string> pending_;
  std::map<std::string, std::string> window_created_;
  std::map<std::string, std::string> runtime_built_;
  std::set<std::string> unregistered_;
};

}  // namespace crackdown

#include "achievements_input.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>
#include <bit>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <utility>

#include <rex/ppc/hook.h>
#include <rex/memory/mapped_ptr.h>
#include <rex/logging/log_category.h>

#include "achievements_overlay_rules.h"
#include "cheat_hooks.h"
#include "cheat_menu_input.h"
#include "controller_pin.h"
#include "guest_hooks.h"
#include "pinned_pad_call.h"
#include "guest_layout.h"
#include "guest_memory.h"
#include "skip_intro.h"

#include "input_context.h"
#include "settings.h"

namespace crackdown {
void BenchInput(uint8_t* base, uint32_t state);
namespace {

constexpr uint32_t kInputStateGamepadOffset = 4;
constexpr uint32_t kInputStateGamepadSize = 12;
constexpr uint32_t kThumbLeftYOffset = 6;

std::mutex g_gate_mutex;
AchievementsOverlayGate g_gate;  // guarded by g_gate_mutex
std::function<void()> g_close_request;
std::atomic<float> g_scroll_axis{0.0f};

uint16_t LoadBE16(uint8_t* base, uint32_t addr) {
  uint16_t value;
  std::memcpy(&value, rex::memory::GuestPtr<const uint8_t*>(base, addr), sizeof(value));
  return std::byteswap(value);
}

void StoreBE16(uint8_t* base, uint32_t addr, uint16_t value) {
  value = std::byteswap(value);
  std::memcpy(rex::memory::GuestPtr<uint8_t*>(base, addr), &value, sizeof(value));
}

// Test-only autoplay: from crackdown_test_autoplay_tick of a live co-op session, the local pad walks, turns, jumps,
// holds lock-on and fires in bursts, so a playtest needs no hands and no window focus.
void Autoplay(uint8_t* base, uint32_t state) {
  if (!crackdown::Settings().test_autoplay.Get() || guest::Load32(base, Layout().coop_session) == 0) return;
  const uint32_t timing = guest::Load32(base, Layout().timing_object);
  if (!guest::Plausible(timing) ||
      int64_t(guest::Load32(base, timing + 16)) < crackdown::Settings().test_autoplay_tick.Get()) {
    return;
  }
  static uint32_t frame = 0;
  const uint32_t f = frame++;
  const uint32_t g = state + kInputStateGamepadOffset;
  const uint16_t jump = (f % 150) < 4 ? 0x1000 : 0;        // A: jump now and then
  const uint16_t grenade = (f % 90) >= 76 && (f % 90) < 84 ? 0x0200 : 0;  // right bumper, between bursts
  StoreBE16(base, g, uint16_t(jump | grenade));
  base[g + 2] = 255;                                // left trigger: lock on
  base[g + 3] = (f % 90) < 70 ? 255 : 0;            // right trigger: fire in bursts
  const uint32_t phase = (f / 120) % 3;
  StoreBE16(base, g + 4, uint16_t(int16_t(phase == 0 ? -9000 : phase == 1 ? 9000 : 0)));
  StoreBE16(base, g + 6, uint16_t(int16_t((f / 240) % 2 ? 14000 : -6000)));
  StoreBE16(base, g + 8, uint16_t(int16_t(7000)));
  StoreBE16(base, g + 10, 0);
}

// Synthetic menu keystrokes for the auto-start (the menus read XInputGetKeystroke, not the pad state).
std::atomic<bool> g_autocoop_done{false};
std::mutex g_keys_mutex;
std::vector<std::pair<uint16_t, uint16_t>> g_keys;  // (virtual key, flags) waiting for the game's keystroke reads

uint16_t PadVirtualKey(uint16_t mask) {
  switch (mask) {
    case 0x1000: return 0x5800;  // VK_PAD_A
    case 0x2000: return 0x5801;  // VK_PAD_B
    case 0x4000: return 0x5802;  // VK_PAD_X
    case 0x8000: return 0x5803;  // VK_PAD_Y
    case 0x0001: return 0x5810;  // VK_PAD_DPAD_UP
    case 0x0002: return 0x5811;  // VK_PAD_DPAD_DOWN
    case 0x0004: return 0x5812;  // VK_PAD_DPAD_LEFT
    case 0x0008: return 0x5813;  // VK_PAD_DPAD_RIGHT
    case 0x0010: return 0x5814;  // VK_PAD_START
    default: return 0;
  }
}

// Test-only auto-start: crackdown_test_autocoop is a comma list run on the local pad from the title screen on:
// S (start) A B X Y U D L R (dpad) press a button, waitN pauses N seconds, mark:NAME creates ..\autocoop\NAME and
// until:NAME waits for it (the two copies share the parent folder, so A can wait for B to join and B for A to launch).
// The clock only runs while the game polls the pad (at most 100 ms per poll), so load stalls do not eat presses.
std::filesystem::path AutoCoopDir() { return std::filesystem::current_path().parent_path() / "autocoop"; }

void AutoCoop(uint8_t* base, uint32_t state) {
  static std::vector<std::string> steps;
  static bool parsed = false;
  static size_t index = 0;
  static double clock = 0, step_end = 0, hold_end = 0;
  static uint16_t held = 0;
  static std::chrono::steady_clock::time_point last;
  if (!parsed) {
    parsed = true;
    std::stringstream in(crackdown::Settings().test_autocoop.Get());
    for (std::string tok; std::getline(in, tok, ',');) {
      if (!tok.empty()) steps.push_back(tok);
    }
  }
  if (steps.empty()) return;
  if (index >= steps.size() && held == 0) {
    if (last.time_since_epoch().count() != 0) {
      const auto now = std::chrono::steady_clock::now();
      clock += std::min(0.1, std::chrono::duration<double>(now - last).count());
      last = now;
    }
    if (clock < step_end) return;
    g_autocoop_done.store(true, std::memory_order_relaxed);
    return;
  }
  if (!crackdown::TitleStartReached()) return;
  const auto now = std::chrono::steady_clock::now();
  if (last.time_since_epoch().count() != 0) {
    clock += std::min(0.1, std::chrono::duration<double>(now - last).count());
  }
  last = now;
  const uint32_t g = state + kInputStateGamepadOffset;
  if (held != 0) {
    if (clock < hold_end) {
      StoreBE16(base, g, LoadBE16(base, g) | held);
      return;
    }
    held = 0;
  }
  if (clock < step_end || index >= steps.size()) return;
  const std::string& tok = steps[index];
  std::error_code ec;
  if (tok.rfind("wait", 0) == 0) {
    step_end = clock + std::atof(tok.c_str() + 4);
  } else if (tok.rfind("mark:", 0) == 0) {
    std::filesystem::create_directories(AutoCoopDir(), ec);
    std::ofstream(AutoCoopDir() / tok.substr(5)).put('1');
  } else if (tok.rfind("until:", 0) == 0) {
    if (!std::filesystem::exists(AutoCoopDir() / tok.substr(6), ec)) return;
  } else {
    static constexpr std::pair<char, uint16_t> kButtons[] = {{'S', 0x0010}, {'A', 0x1000}, {'B', 0x2000},
                                                               {'X', 0x4000}, {'Y', 0x8000}, {'U', 0x0001},
                                                               {'D', 0x0002}, {'L', 0x0004}, {'R', 0x0008}};
    for (const auto& [name, mask] : kButtons) {
      if (tok.size() == 1 && tok[0] == name) held = mask;
    }
    if (held != 0) {
      StoreBE16(base, g, LoadBE16(base, g) | held);
      {
        std::lock_guard lock(g_keys_mutex);
        g_keys.push_back({PadVirtualKey(held), 0x0001});  // XINPUT_KEYSTROKE_KEYDOWN
        g_keys.push_back({PadVirtualKey(held), 0x0002});  // XINPUT_KEYSTROKE_KEYUP
      }
      hold_end = clock + 0.15;
      step_end = clock + 0.45;
    }
  }
  REXLOG_INFO("[AUTOCOOP] step {} {} at {:.1f}s", index, tok, clock);
  ++index;
}

// Test-only: log each pad read around the autoplay start, to see when each copy feeds its input.
void LogPadRead(PPCContext& ctx, uint8_t* base, uint32_t user, uint32_t state) {
  static int logged = 0;
  if (!crackdown::Settings().test_autoplay.Get() || logged >= 300 || guest::Load32(base, Layout().coop_session) == 0) return;
  const uint32_t timing = guest::Load32(base, Layout().timing_object);
  if (!guest::Plausible(timing)) return;
  const int64_t tick = guest::Load32(base, timing + 16);
  const int64_t start = crackdown::Settings().test_autoplay_tick.Get();
  if (tick < start - 3 || tick > start + 12) return;
  ++logged;
  const uint32_t g = state + kInputStateGamepadOffset;
  REXLOG_INFO("[PADREAD] tick {} user {} r3 {:X} buttons {:04X} lt {} rt {} lx {} ly {} rx {}", tick, user,
              ctx.r3.u32, state ? LoadBE16(base, g) : 0, state ? base[g + 2] : 0, state ? base[g + 3] : 0,
              state ? int16_t(LoadBE16(base, g + 4)) : 0, state ? int16_t(LoadBE16(base, g + 6)) : 0,
              state ? int16_t(LoadBE16(base, g + 8)) : 0);
}

// Diagnostics for "the camera turns by itself": once a second, the right stick the game was handed (pad 0), so a
// [CAMLOOK] turn with the mouse at 0 can be told apart from stick drift or a misread stick.
void NoteRightStick(uint8_t* base, uint32_t state) {
  struct Stats {
    int reads = 0, moved = 0, rx_min = 0, rx_max = 0, ry_min = 0, ry_max = 0, logs = 0;
    std::chrono::steady_clock::time_point since = std::chrono::steady_clock::now();
  };
  static Stats s;
  const uint32_t g = state + kInputStateGamepadOffset;
  const int rx = static_cast<int16_t>(LoadBE16(base, g + 8));
  const int ry = static_cast<int16_t>(LoadBE16(base, g + 10));
  if (s.reads == 0) s.rx_min = s.rx_max = rx, s.ry_min = s.ry_max = ry;
  ++s.reads;
  if (rx != 0 || ry != 0) ++s.moved;
  s.rx_min = std::min(s.rx_min, rx), s.rx_max = std::max(s.rx_max, rx);
  s.ry_min = std::min(s.ry_min, ry), s.ry_max = std::max(s.ry_max, ry);
  const auto now = std::chrono::steady_clock::now();
  if (now - s.since < std::chrono::seconds(1)) return;
  if (s.moved > 0 && s.logs < 5000) {
    ++s.logs;
    REXLOG_INFO("[PADLOOK] 1 s: right stick x {}..{} y {}..{} (off centre in {} of {} reads)", s.rx_min, s.rx_max,
                s.ry_min, s.ry_max, s.moved, s.reads);
  }
  s.reads = s.moved = 0;
  s.since = now;
}

void FilterGuestInput(PPCContext& ctx, uint8_t* base, uint32_t user, uint32_t state) {
  if (state && ctx.r3.u32 == 0 && user == 0) NoteRightStick(base, state);
  if (!state || ctx.r3.u32 != 0) {
    LogPadRead(ctx, base, user, state);
    return;
  }
  if (user == 0) {
    AutoCoop(base, state);
    Autoplay(base, state);
    BenchInput(base, state);
  }
  LogPadRead(ctx, base, user, state);
  const uint16_t buttons = LoadBE16(base, state + kInputStateGamepadOffset);
  const int thumb_y = static_cast<int16_t>(LoadBE16(base, state + kInputStateGamepadOffset + kThumbLeftYOffset));
  AchievementsOverlayGate::Verdict verdict;
  {
    std::lock_guard lock(g_gate_mutex);
    verdict = g_gate.Poll(user, buttons, thumb_y);
  }
  g_scroll_axis.store(verdict.scroll, std::memory_order_relaxed);
  if (verdict.close && g_close_request) g_close_request();
  if (verdict.hide_input) {
    std::memset(rex::memory::GuestPtr<uint8_t*>(base, state + kInputStateGamepadOffset), 0, kInputStateGamepadSize);
  } else if (verdict.clear_b) {
    StoreBE16(base, state + kInputStateGamepadOffset, buttons & ~kXinputButtonB);
  }
}

}  // namespace

// Runs one of the game's XInput wrappers (r3 user) on the pad pinned to this copy.
void CallForPinnedPad(PPCContext& ctx, uint8_t* base, hooks::GuestFunction original) {
  const int slot = PinnedPadSlot(crackdown::Settings().controller.Get(), ctx.r3.u32);
  if (slot < 0) {
    ctx.r3.u64 = kErrorDeviceNotConnected;
    return;
  }
  ctx.r3.u64 = uint32_t(slot);
  original(ctx, base);
}

namespace {

bool AutoCoopFinishedImpl() { return g_autocoop_done.load(std::memory_order_relaxed); }

bool PopKey(uint16_t& vk, uint16_t& flags) {
  std::lock_guard lock(g_keys_mutex);
  if (g_keys.empty()) return false;
  vk = g_keys.front().first;
  flags = g_keys.front().second;
  g_keys.erase(g_keys.begin());
  return true;
}

}  // namespace

bool AutoCoopFinished() { return AutoCoopFinishedImpl(); }

void SetAchievementsCloseRequest(std::function<void()> request) { g_close_request = std::move(request); }

void SetAchievementsModal(bool modal) {
  {
    std::lock_guard lock(g_gate_mutex);
    g_gate.SetOpen(modal);
  }
  g_scroll_axis.store(0.0f, std::memory_order_relaxed);
}

float AchievementsScrollAxis() { return g_scroll_axis.load(std::memory_order_relaxed); }

bool AchievementsHoldInput() {
  std::lock_guard lock(g_gate_mutex);
  return g_gate.HoldsInput();
}

}  // namespace crackdown

// The game's XInputGetState wrapper: r3 is the user, r4 the state, and it passes flags 0 to XamInputGetState.
// The game's XInputGetCapabilities and XInputSetState wrappers (r3 user).
void crackdown::hooks::PinnedPadCall(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  crackdown::CallForPinnedPad(ctx, base, original);
}

void crackdown::hooks::FilterPadState(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  const uint32_t user = ctx.r3.u32;
  const uint32_t state = ctx.r4.u32;
  if (user == 0) {
    crackdown::input_context::BeforeTitlePadRead(base);
  }
  crackdown::CallForPinnedPad(ctx, base, original);
  if (state && ctx.r3.u32 == 0) {
    crackdown::cheats::FilterMenuInput(base, user, state);
  }
  if (user == 0) {
    crackdown::cheats::RunGameTick(base);
  }
  crackdown::FilterGuestInput(ctx, base, user, state);
}

// The game's XInputGetKeystroke wrapper (r3 user, r4 reserved, r5 XINPUT_KEYSTROKE): when the real queue is empty,
// hand out the auto-start's synthetic presses.
void crackdown::TitleKeystroke(PPCContext& ctx, uint8_t* base, hooks::GuestFunction original) {
  const uint32_t out = ctx.r5.u32;
  crackdown::CallForPinnedPad(ctx, base, original);
  if (ctx.r3.u32 == 0 && out && crackdown::Settings().controller.Get() >= 0) base[out + 6] = 0;  // the title's user
  if (ctx.r3.u32 == 0 || !out) return;
  uint16_t vk = 0, flags = 0;
  if (!crackdown::PopKey(vk, flags) || vk == 0) return;
  crackdown::StoreBE16(base, out + 0, vk);
  crackdown::StoreBE16(base, out + 2, 0);
  crackdown::StoreBE16(base, out + 4, flags);
  base[out + 6] = 0;
  base[out + 7] = 0;
  ctx.r3.u64 = 0;
}

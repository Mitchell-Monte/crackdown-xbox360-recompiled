// Explosion size: scales every explosion's reach and push.
//
// cExplosionManager::CreateExplosion (TU6 sub_823B3B10) picks the explosion's cExplosionLevelInfo with
// `lwzx r25,r11,r24` (manager[72 + level]); levels 1-10 grow from a grenade-sized blast to the largest. The
// info is plain data the explosion copies when it starts:
//   +36 blast radius (targets farther away are skipped)     4.9 .. 11.2
//   +48 push at the centre (lerped down over +52)           610 .. 700
//   +52 force radius / falloff distance                       7 .. 16
//   +56 character effect radius                               4 .. 9.5
//   +40/+44 damage at centre/edge (left alone)
// A codegen midasm hook right after that load scales the three radii and the push by crackdown_explosion_size
// before anything reads them. The originals are kept per info, so the info always holds original * size and a
// changed setting or a reloaded info is handled. The hook runs on the game thread inside the explosion, so both
// copies of a co-op game change the same data at the same simulated moment (both must use the same setting).

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <unordered_map>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ppc.h>
#include <rex/system/kernel_state.h>

#include "guest_memory.h"

REXCVAR_DEFINE_INT32(crackdown_explosion_size, 100, "Crackdown",
                     "Explosion reach and push in percent of the original: 50 to 2500 (2500 = Nuclear)");

namespace crackdown {
namespace {

constexpr uint32_t kLevelInfoVtable = 0x820A3338;  // TU6 cExplosionLevelInfo
constexpr std::array<uint32_t, 4> kScaledOffsets = {36, 48, 52, 56};
constexpr size_t kPushIndex = 1;
// The push is capped: far larger impulses can throw bodies hard enough for the physics to produce non-finite
// positions. The radii take the full factor.
constexpr float kMaxPushFactor = 8.0f;

struct Scaled {
  std::array<float, 4> original{};
  std::array<float, 4> written{};
};

std::mutex g_mutex;
std::unordered_map<uint32_t, Scaled> g_infos;
std::atomic<int> g_logged_percent{-1};

float LoadF(uint8_t* base, uint32_t addr) {
  uint32_t raw = guest::Load32(base, addr);
  float value;
  std::memcpy(&value, &raw, 4);
  return value;
}

void StoreF(uint8_t* base, uint32_t addr, float value) {
  uint32_t raw;
  std::memcpy(&raw, &value, 4);
  guest::Store32(base, addr, raw);
}

}  // namespace

constexpr int kNuclearPercent = 2500;

int ExplosionSizePercent() { return std::clamp(REXCVAR_GET(crackdown_explosion_size), 50, kNuclearPercent); }

}  // namespace crackdown

// Codegen midasm hook after `lwzx r25,r11,r24` in the explosion creator: r25 is the explosion's level info.
void crackdown_explosion_size_scale(PPCRegister& info_register) {
  using namespace crackdown;
  const uint32_t info = uint32_t(info_register.u64);
  if (!guest::Plausible(info)) {
    return;
  }
  uint8_t* base = rex::system::kernel_state()->memory()->virtual_membase();
  if (guest::Load32(base, info) != kLevelInfoVtable) {
    return;
  }
  const int percent = ExplosionSizePercent();
  const float factor = float(percent) / 100.0f;

  std::lock_guard lock(g_mutex);
  auto [it, inserted] = g_infos.try_emplace(info);
  Scaled& scaled = it->second;
  for (size_t i = 0; i < kScaledOffsets.size(); ++i) {
    const float current = LoadF(base, info + kScaledOffsets[i]);
    // A fresh info, or one the game rewrote since: what it holds now is the original.
    if (inserted || current != scaled.written[i]) {
      scaled.original[i] = current;
    }
    const float wanted = scaled.original[i] * (i == kPushIndex ? std::min(factor, kMaxPushFactor) : factor);
    if (std::isfinite(wanted) && wanted != current) {
      StoreF(base, info + kScaledOffsets[i], wanted);
    }
    scaled.written[i] = std::isfinite(wanted) ? wanted : current;
  }
  if (g_logged_percent.exchange(percent) != percent) {
    REXLOG_INFO("Explosion size {}%: blast radius {:.1f} -> {:.1f}, push {:.0f} -> {:.0f}", percent,
                scaled.original[0], scaled.written[0], scaled.original[1], scaled.written[1]);
  }
}

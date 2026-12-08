// Crowd and traffic density: scale how many pedestrians and traffic cars the city spawns.
//
// The crowd system's per-zone spawn controller (sub_82334828, TU6 sub_82369A38) computes
//   factor = zone density * constant * controller scale (+1656), clamped to a maximum
//   target = int(zone capacity * factor)
// and spawns or despawns members until the zone holds `target`. The same function runs for two controller
// objects: mode (+1546) 1 spawns pedestrians (sub_82365D30, pool count at crowd_manager + 9024), any other
// mode spawns crowd cars from type-3 templates (sub_82369D78 -> sub_823685D0, in crowdCarRTW). A codegen
// midasm hook right after `fmuls f0,f13,f0` (capacity * factor) scales the product by
// crackdown_crowd_density / 100 for pedestrian controllers and crackdown_traffic_density / 100 otherwise,
// before it is converted to an integer. Despawning uses the same target, so lower settings thin them too.
//
// The pedestrian pool holds crackdown_crowd_cap members (1500 originally, src/crowd_capacity.cpp); when it is full the game recycles the oldest one. Both copies of a
// co-op game simulate the crowd in lockstep, so both must use the same values.

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ppc.h>
#include <rex/system/kernel_state.h>

#include "guest_hooks.h"
#include "guest_layout.h"
#include "guest_memory.h"
#include "settings.h"

REXCVAR_DEFINE_INT32(crackdown_crowd_density, 100, "Crackdown",
                     "Pedestrian density in percent of the original: 25 to 2000 (above 500 needs crackdown_crowd_cap above 1500)");
REXCVAR_DEFINE_INT32(crackdown_traffic_density, 100, "Crackdown",
                     "Traffic density in percent of the original: 25 to 1000");
REXCVAR_DEFINE_INT32(crackdown_traffic_cars, 0, "Crackdown",
                     "Traffic: cars the city keeps on the road (0 = use crackdown_traffic_density; the game stops near 32; "
                     "must match on both co-op copies)").range(0, 1000);

namespace crackdown {

int CrowdDensityPercent() { return std::clamp(REXCVAR_GET(crackdown_crowd_density), 25, 2000); }
int TrafficDensityPercent() { return std::clamp(REXCVAR_GET(crackdown_traffic_density), 25, 1000); }

namespace {
constexpr uint32_t kControllerModeOffset = 1546;
constexpr uint16_t kPedestrianMode = 1;

struct ModeStats {
  std::atomic<uint64_t> calls{0};
  std::atomic<uint32_t> controller{0};
  std::atomic<uint32_t> mode{0};
  std::atomic<float> original{0.0f};
  std::atomic<float> scaled{0.0f};
};
ModeStats g_peds;
ModeStats g_cars;
std::atomic<int64_t> g_last_log_ms{0};

uint16_t LoadBE16(uint8_t* base, uint32_t addr) {
  return uint16_t(guest::Load8(base, addr) << 8 | guest::Load8(base, addr + 1));
}

// The pedestrian pool is a fixed 1500 (inline in the crowd manager), and city streets already hold ~1300 at
// 100%, so a higher density alone mostly hits the cap. Above 100% the controller's zone radii shrink so the
// covered area is 100/percent of the original: about the same number of people stand in a smaller area, so the
// streets around the player get percent/100 times as dense. The zone update (sub_823698B8 / sub_8236A310) drops
// zones beyond +1620 (outer radius squared) and classes the rest near/far against +1628 (near radius squared).
// Both shrink by the same factor: shrinking only the outer one below the near one stopped all spawning.
// Runs on the game thread inside the zone update, so co-op copies stay identical.
constexpr std::array<uint32_t, 2> kRadiusSquaredOffsets = {1620, 1628};
constexpr bool kConcentrateCrowd = false;
std::mutex g_radius_mutex;
struct Radius {
  std::array<float, 2> original{};
  std::array<float, 2> written{};
};
std::unordered_map<uint32_t, Radius> g_radius;

void ConcentrateCrowd(uint8_t* base, uint32_t controller, int percent) {
  // Disabled: shrinking the zone radii (outer alone, or outer and near together) stops all pedestrian spawning
  // (every zone target 0, 0 pedestrians), verified twice in co-op. The density multiplier alone is used.
  if (kConcentrateCrowd == false) {
    return;
  }
  std::lock_guard lock(g_radius_mutex);
  auto [it, inserted] = g_radius.try_emplace(controller);
  Radius& radius = it->second;
  std::array<float, 2> current{};
  for (size_t i = 0; i < current.size(); ++i) {
    current[i] = guest::LoadFloat(base, controller + kRadiusSquaredOffsets[i]);
    if (!std::isfinite(current[i]) || current[i] <= 0.0f) {
      return;
    }
  }
  for (size_t i = 0; i < current.size(); ++i) {
    if (inserted || current[i] != radius.written[i]) {
      radius.original[i] = current[i];
    }
  }
  const float area = percent > 100 ? 100.0f / float(percent) : 1.0f;
  bool changed = false;
  for (size_t i = 0; i < current.size(); ++i) {
    const float wanted = radius.original[i] * area;
    if (wanted != current[i]) {
      guest::StoreFloat(base, controller + kRadiusSquaredOffsets[i], wanted);
      changed = true;
    }
    radius.written[i] = wanted;
  }
  if (changed) {
    REXLOG_INFO("Crowd density {}%: crowd radii outer {:.0f} -> {:.0f}, near {:.0f} -> {:.0f}", percent,
                std::sqrt(radius.original[0]), std::sqrt(radius.written[0]), std::sqrt(radius.original[1]),
                std::sqrt(radius.written[1]));
  }
}

// Traffic. The population manager's update (TU6 sub_82578E38) sizes city traffic as
//   target = int(min(32 - cars in use, tuning[+29]) * tuning.f[+44])        about 15 cars
// loads it with `lwz r8,80(r1)` (0x82579160), subtracts the cars of each kind already out, and caps each kind
// with the tuning bytes +32/+33/+34 (8/4/4); tuning byte +24 is how many spawn attempts one update makes.
// The vehicle pool's free count caps it again. A hook after that load multiplies the target by
// crackdown_traffic_density / 100, and the caps and attempts are scaled to match (kept as originals, so the
// tuning always holds original * factor). Runs on the game thread inside the update, like the crowd.
constexpr uint32_t kPopulationTuning = 0x830CCBD0;  // TU6
// +29 is the base of the civilian count (sub_82578C00: zone level x time of day x +29), so a fixed car count scales
// it too (+29 = 30 gives about 16 civilian cars).
constexpr std::array<uint32_t, 5> kTrafficTuningBytes = {24, 29, 32, 33, 34};
std::mutex g_traffic_mutex;
std::array<uint8_t, 5> g_traffic_original{};
std::array<uint8_t, 5> g_traffic_written{};
bool g_traffic_seen = false;
std::atomic<int64_t> g_traffic_last_log_ms{0};

void ScaleTrafficTuning(uint8_t* base, int percent) {
  std::lock_guard lock(g_traffic_mutex);
  for (size_t i = 0; i < kTrafficTuningBytes.size(); ++i) {
    const uint8_t current = guest::Load8(base, kPopulationTuning + kTrafficTuningBytes[i]);
    if (!g_traffic_seen || current != g_traffic_written[i]) {
      g_traffic_original[i] = current;
    }
    // With a fixed car count: the caps +32/+33/+34 are for the gang and Agency kinds, which spawn first; opened up
    // they took every free vehicle and left no civilian cars, so they stay as shipped and the rest goes to civilians.
    // Spawn attempts per update go to 10x.
    const int cars = REXCVAR_GET(crackdown_traffic_cars);
    const int orig = int(g_traffic_original[i]);
    int wanted;
    if (cars > 0) {
      wanted = kTrafficTuningBytes[i] == 24   ? std::min(orig * 10, 255)
               : kTrafficTuningBytes[i] == 29 ? std::clamp(orig * cars / 20, orig, 255)
                                              : orig;
    } else {
      wanted = kTrafficTuningBytes[i] == 29 ? orig : std::clamp(orig * percent / 100, orig, 255);
    }
    if (wanted != current) {
      *rex::memory::GuestPtr<uint8_t*>(base, kPopulationTuning + kTrafficTuningBytes[i]) = uint8_t(wanted);
    }
    g_traffic_written[i] = uint8_t(wanted);
  }
  g_traffic_seen = true;
}

// About every 10 s while the city is live: per controller kind, how often zones were evaluated and the last
// zone's target before and after scaling, plus how many pedestrians exist.
void LogStatus(uint8_t* base) {
  const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now().time_since_epoch())
                          .count();
  int64_t prev = g_last_log_ms.load(std::memory_order_relaxed);
  if (now - prev < 10000 || !g_last_log_ms.compare_exchange_strong(prev, now)) {
    return;
  }
  const uint32_t active = guest::Load32(base, Layout().crowd_manager + 9024);
  REXLOG_INFO("Crowd density {}%: {} zone updates (controller {:08X} mode {}), last target {:.1f} -> {:.1f}, "
              "pedestrians {}",
              CrowdDensityPercent(), g_peds.calls.load(), g_peds.controller.load(), g_peds.mode.load(),
              g_peds.original.load(), g_peds.scaled.load(), active);
  REXLOG_INFO("Traffic density {}%: {} zone updates (controller {:08X} mode {}), last target {:.1f} -> {:.1f}",
              TrafficDensityPercent(), g_cars.calls.load(), g_cars.controller.load(), g_cars.mode.load(),
              g_cars.original.load(), g_cars.scaled.load());
}
}  // namespace

}  // namespace crackdown

// Codegen midasm hook after `fmuls f0,f13,f0`: f0 is the zone's target member count before rounding and r29
// the spawn controller.
void crackdown_crowd_density_scale(PPCRegister& target, PPCRegister& controller) {
  using namespace crackdown;
  uint8_t* base = rex::system::kernel_state()->memory()->virtual_membase();
  const uint32_t object = uint32_t(controller.u64);
  const uint16_t mode = LoadBE16(base, object + kControllerModeOffset);
  const bool pedestrians = mode == kPedestrianMode;
  const int percent = pedestrians ? CrowdDensityPercent() : TrafficDensityPercent();
  const float original = float(target.f64);
  float scaled = original;
  if (percent != 100) {
    // Keep single precision, as the guest's fmuls result is.
    scaled = original * (float(percent) / 100.0f);
    target.f64 = double(scaled);
  }
  if (pedestrians) {
    ConcentrateCrowd(base, object, percent);
  }
  ModeStats& stats = pedestrians ? g_peds : g_cars;
  ++stats.calls;
  stats.controller = object;
  stats.mode = mode;
  stats.original = original;
  stats.scaled = scaled;
  LogStatus(base);
}

// Codegen midasm hook after `lwz r8,80(r1)` in the population manager update (TU6 0x82579160): r8 is the
// number of traffic cars the city wants before the cars already out are subtracted.
void crackdown_traffic_target_scale(PPCRegister& target) {
  using namespace crackdown;
  uint8_t* base = rex::system::kernel_state()->memory()->virtual_membase();
  const int percent = TrafficDensityPercent();
  ScaleTrafficTuning(base, percent);
  const int32_t original = int32_t(target.u32);
  int32_t scaled = original;
  const int32_t cars = REXCVAR_GET(crackdown_traffic_cars);
  if (cars > 0) {
    // A fixed number of cars instead of a multiple of the stock target, which falls to 0 once about 32 are out.
    scaled = cars;
    target.u64 = uint64_t(uint32_t(scaled));
  } else if (percent != 100 && original > 0) {
    scaled = std::min(original * percent / 100, 255);
    target.u64 = uint64_t(uint32_t(scaled));
  }
  const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now().time_since_epoch())
                          .count();
  int64_t prev = g_traffic_last_log_ms.load(std::memory_order_relaxed);
  if (now - prev >= 10000 && g_traffic_last_log_ms.compare_exchange_strong(prev, now)) {
    REXLOG_INFO("Traffic density {}%: city traffic target {} -> {} cars", percent, original, scaled);
  }
}

namespace crackdown {
std::string RingPoolUsage(uint8_t* base);  // " 0x82C3FB40 n/cap ..." for every vehicle ring pool
}

// Codegen midasm hook before `cmplw cr6,r31,r3` in the same update (TU6 0x82579188): r31 and r3 are the free counts
// of the two vehicle pools that cap the spawn, r29 the cars still wanted after the ones out (r28/r27 two of the
// kinds). Logged about every 10 s, to see what stops the traffic once the target is raised.
void crackdown_traffic_pool_free(PPCRegister& r3, PPCRegister& r27, PPCRegister& r28, PPCRegister& r29,
                                 PPCRegister& r31) {
  static std::atomic<int64_t> last{0};
  static std::atomic<int> logs{0};
  const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now().time_since_epoch())
                          .count();
  int64_t prev = last.load(std::memory_order_relaxed);
  if (now - prev < 10000 || !last.compare_exchange_strong(prev, now) || logs.fetch_add(1) >= 2000) return;
  uint8_t* base = rex::system::kernel_state()->memory()->virtual_membase();
  REXLOG_INFO("[TRAFFIC] still wanted {} (kinds out {} / {}), vehicle pools free {} and {}; ring pools used:{}",
              int32_t(r29.u32), r28.u32, r27.u32, int32_t(r31.u32), int32_t(r3.u32), crackdown::RingPoolUsage(base));
}

// Civilian cars a zone still wants (TU6 sub_82578C00(?, kind r4, zone table r5, civilians out r6, cap r7, scale f1)):
// floor(zone density x constant x kind factor x f1 x tuning +29) minus the civilians out, kept to a byte (clrlwi 24)
// and capped by r7. With a big crackdown_traffic_cars the +29 tuning (up to 255) pushes the zone target past 255, the
// byte wraps to a small number and traffic stops near 70 cars. Same arithmetic here, saturating at 255 instead.
void crackdown::hooks::CivilianCarTarget(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  if (REXCVAR_GET(crackdown_traffic_cars) <= 0) {
    original(ctx, base);
    return;
  }
  const uint32_t r9 = guest::Load32(base, kPopulationTuning + 88) * 968 + ctx.r5.u32 + 96;
  const uint32_t level = guest::Load8(base, r9 + 964);
  if (level == 0) {
    ctx.r3.u64 = 0;
    return;
  }
  const float density = float(guest::Load8(base, r9 + level * 40 + 288));
  const float kind = guest::LoadFloat(base, kPopulationTuning + 92 + ((ctx.r4.u32 << 2) & 0x3FC));
  const float constant = guest::LoadFloat(base, 0x8206F434);
  const float tuning = float(guest::Load8(base, kPopulationTuning + 29));
  float v = density * constant;
  v = v * kind;
  v = float(double(v) * ctx.f1.f64);
  v = v * tuning;
  const int32_t target = int32_t(float(std::floor(double(v))));
  int32_t left = target - int32_t(ctx.r6.u32 & 0xFF);
  left = std::clamp(left, 0, 255);
  const uint32_t cap = ctx.r7.u32;
  ctx.r3.u64 = (cap & 0xFF) >= uint32_t(left) ? uint32_t(left) : cap;
}

// ---- Bigger object pools (traffic) ----
// The object pool manager (TU6 0x82E79AD8) keeps a budget per object type: sub_823D3418(manager r3, type r4) returns
// the type's capacity (record +4), and both the traffic spawner (free count sub_823D3840 = capacity - in use) and the
// creation gate (sub_823D3790, from sub_823DAE30) check it. Around 30 traffic cars fill the smaller pool. Scaling the
// capacity lets more be made; the instances are created on demand. Both co-op copies must use the same value.
REXCVAR_DEFINE_INT32(crackdown_object_pool_scale, 100, "Crackdown",
                     "Object pools (cars and their drivers) in percent of the original budget: 100 to 500 "
                     "(must match on both co-op copies)").range(100, 500);

void crackdown::hooks::ObjectPoolCapacity(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  const uint32_t type = ctx.r4.u32;
  original(ctx, base);
  const int scale = std::clamp(REXCVAR_GET(crackdown_object_pool_scale), 100, 500);
  const uint32_t capacity = ctx.r3.u32;
  if (scale != 100 && capacity > 0 && capacity < 100000) {
    ctx.r3.u64 = uint64_t(capacity) * uint64_t(scale) / 100;
  }
  // Each type once: which pools there are and what they hold.
  static std::mutex mutex;
  static std::unordered_map<uint32_t, uint32_t> seen;
  std::lock_guard lock(mutex);
  if (seen.size() < 200 && seen.emplace(type, capacity).second) {
    REXLOG_INFO("[POOL] type 0x{:08X} capacity {} -> {}", type, capacity, ctx.r3.u32);
  }
}

// ---- Traffic spawn spots (probe) ----
// Each spawn attempt (sub_82579350, tuning +24 attempts per update) pops one random road spot from a shortlist of at
// most 32 (sub_8257B930; list = manager +132 + 136 * index + 4, count at +128, filled by the virtual sub_8257BA58) and
// tests it in sub_82579520: place the car on the spot (sub_8257C2F8), not in view (sub_82146F60, unless sub_82577000),
// heading (sub_82576900), room around it (sub_82578AD8). Counted here to see which test keeps cars off the road.
namespace {
struct SpotStats {
  std::atomic<uint32_t> pushes{0}, push_full{0}, tries{0}, empty{0}, place_fail{0}, visible{0}, heading{0},
      room{0}, ok{0}, list_sum{0}, built{0}, no_car{0}, no_driver{0}, f_calls{0}, f_full{0}, f_steal_null{0}, f_null{0};
};
SpotStats g_spots;
thread_local bool t_in_spot = false;
thread_local bool t_in_car = false;
struct Life {
  std::chrono::steady_clock::time_point born;
  uint32_t flag224;
};
std::mutex g_life_mutex;
std::unordered_map<uint32_t, Life> g_life;  // traffic car -> when built, its +224 then
struct TypeStats {
  uint32_t calls = 0, nulls = 0, create = 0;
  uint32_t factory = 0;
};
std::mutex g_type_mutex;
std::unordered_map<uint32_t, TypeStats> g_types;

void LogSpots(uint8_t* base) {
  static std::atomic<int64_t> last{0};
  static std::atomic<int> logs{0};
  const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now().time_since_epoch())
                          .count();
  int64_t prev = last.load(std::memory_order_relaxed);
  if (now - prev < 10000 || !last.compare_exchange_strong(prev, now) || logs.fetch_add(1) >= 2000) return;
  auto take = [](std::atomic<uint32_t>& v) { return v.exchange(0); };
  const uint32_t tries = take(g_spots.tries), sum = take(g_spots.list_sum);
  REXLOG_INFO(
      "[SPOTS] 10 s: spots listed {} (dropped, list full {}), tries {} (avg list {:.1f}): empty list {}, "
      "no place {}, in view {}, heading {}, no room {}, spawned {} -> built {} (no car {}, no driver {}); factory {} (pool full {}, nothing to recycle {}, null {})",
      take(g_spots.pushes), take(g_spots.push_full), tries, tries ? double(sum) / tries : 0.0, take(g_spots.empty),
      take(g_spots.place_fail), take(g_spots.visible), take(g_spots.heading), take(g_spots.room),
      take(g_spots.ok), take(g_spots.built), take(g_spots.no_car), take(g_spots.no_driver), take(g_spots.f_calls), take(g_spots.f_full), take(g_spots.f_steal_null), take(g_spots.f_null));
  std::lock_guard lock(g_type_mutex);
  for (auto& [type, t] : g_types) {
    if (t.nulls) REXLOG_INFO("[SPOTS]   type 0x{:08X} (factory 0x{:08X} cap {}, create sub_{:08X}): {} of {} gave nothing", type,
                               t.factory, t.factory ? crackdown::guest::Load32(base, t.factory + 4) : 0, t.create, t.nulls, t.calls);
    t.calls = t.nulls = 0;
  }
}
}  // namespace

void crackdown::hooks::TrafficSpotPush(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  if (ctx.r5.u8 != 0) {
    const uint32_t list = ctx.r3.u32 + 4 + 136 * guest::Load32(base, ctx.r3.u32 + 276);
    (guest::Load32(base, list + 128) >= 32 ? g_spots.push_full : g_spots.pushes).fetch_add(1);
  }
  original(ctx, base);
}

void crackdown::hooks::TrafficSpotTry(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  const uint32_t list = ctx.r3.u32 + 132 + 136 * guest::Load32(base, ctx.r5.u32 + 20) + 4;
  const uint32_t count = guest::Load32(base, list + 128);
  g_spots.tries.fetch_add(1);
  g_spots.list_sum.fetch_add(count);
  if (count == 0) g_spots.empty.fetch_add(1);
  t_in_spot = true;
  original(ctx, base);
  t_in_spot = false;
  if (ctx.r3.u8 != 0) g_spots.ok.fetch_add(1);
  LogSpots(base);
}

void crackdown::hooks::TrafficSpotPlace(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  original(ctx, base);
  if (t_in_spot && ctx.r3.u8 == 0) g_spots.place_fail.fetch_add(1);
}

void crackdown::hooks::TrafficSpotVisible(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  original(ctx, base);
  if (t_in_spot && ctx.r3.u8 != 0) g_spots.visible.fetch_add(1);
}

void crackdown::hooks::TrafficSpotHeading(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  original(ctx, base);
  if (t_in_spot && ctx.r3.u8 == 0) g_spots.heading.fetch_add(1);
}

void crackdown::hooks::TrafficSpotRoom(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  original(ctx, base);
  if (t_in_spot && ctx.r3.u8 == 0) g_spots.room.fetch_add(1);
}

// sub_8257D2C8 builds the car (sub_8257D188) and its driver (sub_8257D1F0); a failed driver deletes the car again.
void crackdown::hooks::TrafficBuild(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  original(ctx, base);
  if (ctx.r3.u32 != 0) g_spots.built.fetch_add(1);
  if (ctx.r3.u32 != 0) {
    std::lock_guard lock(g_life_mutex);
    if (g_life.size() > 5000) g_life.clear();
    g_life[ctx.r3.u32] = {std::chrono::steady_clock::now(), guest::Load32(base, ctx.r3.u32 + 224)};
  }
}

void crackdown::hooks::TrafficBuildCar(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  t_in_car = true;
  original(ctx, base);
  t_in_car = false;
  if (ctx.r3.u32 == 0) g_spots.no_car.fetch_add(1);
}

void crackdown::hooks::TrafficBuildDriver(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  const bool first = ctx.r8.u8 == 0;
  original(ctx, base);
  if (first && ctx.r3.u32 == 0) g_spots.no_driver.fetch_add(1);
}

// Inside the car build: the object factory sub_823DAE30, its room check sub_823D3790 and its recycle pick sub_82143080.
void crackdown::hooks::TrafficFactory(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  const uint32_t desc = ctx.r4.u32;
  original(ctx, base);
  if (!t_in_car) return;
  g_spots.f_calls.fetch_add(1);
  const bool null = ctx.r3.u32 == 0;
  if (null) g_spots.f_null.fetch_add(1);
  // Per object type: which factory makes it (vtable +44) and how often it gives nothing.
  const uint32_t info = guest::Load32(base, desc + 4);
  if (info == 0) return;
  const uint32_t type = guest::Load32(base, info + 56);
  std::lock_guard lock(g_type_mutex);
  auto& t = g_types[type];
  ++t.calls;
  t.nulls += null;
  if (t.create == 0) {
    // Same lookup as sub_823D3550: the factory whose +28 key matches the type key.
    const uint32_t m = guest::Load32(base, 0x82E79AD8);
    const uint32_t begin = guest::Load32(base, m + 0x2C094), end = guest::Load32(base, m + 0x2C098);
    for (uint32_t p = begin; begin && p < end; p += 4) {
      const uint32_t factory = guest::Load32(base, p);
      if (guest::Load32(base, guest::Load32(base, factory + 28)) == guest::Load32(base, type)) {
        t.create = guest::Load32(base, guest::Load32(base, factory) + 44);
        t.factory = factory;
        break;
      }
    }
  }
}

void crackdown::hooks::TrafficFactoryRoom(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  original(ctx, base);
  if (t_in_car && ctx.r3.u8 == 0) g_spots.f_full.fetch_add(1);
}

void crackdown::hooks::TrafficFactoryRecycle(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  original(ctx, base);
  if (t_in_car && ctx.r3.u32 == 0) g_spots.f_steal_null.fetch_add(1);
}

// The vehicle factory create (sub_8254D250): model handle check (vtable +52), cached instance (sub_823DB688 ->
// sub_823DB740), streamed (sub_823DB988 -> sub_823D2C30), or new (sub_823DB828, evicting a cached one when it fails).
namespace {
thread_local bool t_in_vehicle = false;
thread_local bool t_in_deferred = false;
thread_local bool t_in_reset = false;
std::mutex g_kill_mutex;
std::unordered_map<uint32_t, std::array<uint32_t, 8>> g_kill_chains;  // object -> chain that queued its kill
std::atomic<uint32_t> g_reset_made{0}, g_reset_null{0}, g_vehicle_init{0};
std::atomic<uint32_t> g_veh[8];  // calls, null, cached, cached null, streamed, new, new null, deferred null
void VehicleCount(int i) { g_veh[i].fetch_add(1); }
}  // namespace

void crackdown::hooks::VehicleCreate(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  const bool outer = !t_in_vehicle;
  t_in_vehicle = true;
  original(ctx, base);
  if (!outer) return;
  t_in_vehicle = false;
  if (!t_in_car) return;
  VehicleCount(0);
  if (ctx.r3.u32 == 0) VehicleCount(1);
  static std::atomic<int64_t> last{0};
  const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now().time_since_epoch())
                          .count();
  int64_t prev = last.load(std::memory_order_relaxed);
  if (now - prev < 10000 || !last.compare_exchange_strong(prev, now)) return;
  uint32_t v[8];
  for (int i = 0; i < 8; ++i) v[i] = g_veh[i].exchange(0);
  REXLOG_INFO("[SPOTS] vehicle create {} (gave nothing {}): cached {} (null {}), streamed {}, new {} (null {}), "
              "deferred null {}",
              v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7]);
}

void crackdown::hooks::VehicleCached(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  original(ctx, base);
  if (t_in_vehicle && t_in_car && ctx.r3.u32 != 0) VehicleCount(2);
}

void crackdown::hooks::VehicleCachedTake(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  original(ctx, base);
  if (t_in_vehicle && t_in_car && ctx.r3.u32 == 0) VehicleCount(3);
}

void crackdown::hooks::VehicleStreamed(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  original(ctx, base);
  if (t_in_vehicle && t_in_car && ctx.r3.u8 != 0) VehicleCount(4);
}

void crackdown::hooks::VehicleNew(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  original(ctx, base);
  if (!(t_in_vehicle && t_in_car)) return;
  VehicleCount(5);
  if (ctx.r3.u32 == 0) VehicleCount(6);
}

void crackdown::hooks::VehicleDeferred(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  const uint32_t desc = ctx.r4.u32;
  t_in_deferred = true;
  if (t_in_reset) TraceBegin();
  original(ctx, base);
  t_in_deferred = false;
  if (t_in_reset) {
    const uint32_t obj = guest::Load32(base, desc);
    (obj ? g_reset_made : g_reset_null).fetch_add(1);
    const uint32_t info = guest::Load32(base, desc + 4);
    const uint32_t type = info ? guest::Load32(base, info + 56) : 0;
    if (obj) {  // TEMP: vtable + init per type
      static std::mutex m; static std::unordered_map<uint32_t, int> seen; std::lock_guard l(m);
      if (seen[type]++ == 0) REXLOG_INFO("[POOL] made type 0x{:08X}: obj 0x{:08X} vtable 0x{:08X} init sub_{:08X} ctor-info 0x{:08X}", type, obj, guest::Load32(base, obj), guest::Load32(base, guest::Load32(base, obj) + 0x44), info);
    }
    static std::atomic<int> type_logs{0};
    if (!obj) TraceDump("parked create failed");
    if (!obj && type_logs.fetch_add(1) < 6) {
      REXLOG_INFO("[POOL] parked object failed: type 0x{:08X} info 0x{:08X}", type, info);
      const uint32_t m = guest::Load32(base, 0x82E79AD8);
      const uint32_t begin = guest::Load32(base, m + 0x2C094), end = guest::Load32(base, m + 0x2C098);
      for (uint32_t p = begin; type && begin && p < end; p += 4) {
        const uint32_t f = guest::Load32(base, p);
        if (guest::Load32(base, guest::Load32(base, f + 28)) != guest::Load32(base, type)) continue;
        const uint32_t vt = guest::Load32(base, f), t = guest::Load32(base, f + 56);
        const uint32_t s = t ? guest::Load32(base, t) : 0;
        REXLOG_INFO("[POOL]   factory 0x{:08X} vtable 0x{:08X} cap {} slot alloc sub_{:08X} slots {}", f, vt,
                    guest::Load32(base, f + 4), guest::Load32(base, vt + 68), s ? guest::Load32(base, s + 4) : 0);
        break;
      }
    }
    if (obj && g_vehicle_init == 0) {
      g_vehicle_init = guest::Load32(base, guest::Load32(base, obj) + 68);
      REXLOG_INFO("[POOL] parked vehicle 0x{:08X} vtable 0x{:08X} init sub_{:08X}", obj, guest::Load32(base, obj),
                  g_vehicle_init.load());
    }
  }
  if (t_in_vehicle && t_in_car && guest::Load32(base, desc) == 0) VehicleCount(7);
}

// ---- Vehicle instance cap ----
// Pooled factories (sub_823DB4F8, cap in r5 stored at factory +4) keep live + parked instances under that cap; a new
// one is only made (sub_823DB988 -> sub_823D2C30) while there is room. Built at boot with caps 32 (vehicles), 166 and
// 152. With the cap at 32, traffic stalls near 30 cars however many spots and pool budget it gets.
REXCVAR_DEFINE_INT32(crackdown_vehicle_instances, 0, "Crackdown",
                     "Vehicles that can exist at once: 0 keeps the original 32, else 32 to 255 (256 wraps a byte count to 0 and stops traffic; needs a restart, "
                     "must match on both co-op copies)")
    .range(0, 255);

namespace {
std::atomic<uint32_t> g_vehicle_factory{0};

// Static ring pools of vehicle components, each sized for 32 vehicles (32 x k items): +4 cap, +8 used, +12 take and
// +16 give cursors of a ring of free pointers at +20 (inline at +32), items from +24 (inline after the ring). Each has
// its own take function (sub_82384100 .. sub_82384868) and all give back through sub_8237E5F0. More than 32 vehicles
// need them bigger, so they move to the heap while still untouched (at the vehicle factory's construction).
// 0x82C3FB40 (8000 x 12 bytes, take inline in sub_8237DE90 which writes through null when it is empty, give
// sub_8237DF78, exit sweep sub_82384E40) ran dry after ~7 min with ~190 cars and crashed.
// The last five (found by scanning the image for this inline layout; 0x82C94000 is taken inline in sub_82383058, which
// also writes through null when empty) have the exit sweeps sub_82386038, sub_8266C680, sub_8266CF00, sub_8266D238,
// sub_8266D388.
struct RingPool {
  uint32_t address, cap, item_size;
};
constexpr RingPool kVehiclePools[] = {
    {0x82C3FB40, 8000, 12}, {0x82C5EF60, 128, 144}, {0x82C63980, 1408, 36}, {0x82C715A0, 32, 112}, {0x82C72440, 32, 112},
    {0x82C732E0, 32, 920},  {0x82C7A680, 64, 32},   {0x82C7AFA0, 640, 28}, {0x82C7FFC0, 512, 28},
    {0x82C83FE0, 2048, 28}, {0x82C94000, 12000, 16}, {0x82CF76E0, 1000, 48}, {0x82D04270, 3712, 144},
    {0x82D8AD20, 128, 80}, {0x82D8D740, 128, 112},
};
std::atomic<uint32_t> g_pools_moved{0};  // bit per kVehiclePools entry
}  // namespace

std::string crackdown::RingPoolUsage(uint8_t* base) {
  std::string s;
  for (const RingPool& pool : kVehiclePools) {
    s += fmt::format(" {:08X} {}/{}", pool.address, guest::Load32(base, pool.address + 8),
                     guest::Load32(base, pool.address + 4));
  }
  return s;
}

namespace {

void GrowVehiclePools(uint8_t* base, uint32_t vehicles) {
  using namespace crackdown;
  for (size_t p = 0; p < std::size(kVehiclePools); ++p) {
    const RingPool& pool = kVehiclePools[p];
    const uint32_t a = pool.address;
    const uint32_t cap = guest::Load32(base, a + 4), used = guest::Load32(base, a + 8);
    const uint32_t take = guest::Load32(base, a + 12), give = guest::Load32(base, a + 16);
    const uint32_t ring = guest::Load32(base, a + 20), items = guest::Load32(base, a + 24);
    const uint32_t inline_items = a + 32 + pool.cap * 4;
    if (cap != pool.cap || used != 0 || take != 0 || give != 0 || ring != a + 32 || items != inline_items ||
        guest::Load32(base, ring + 4) != items + pool.item_size) {
      REXLOG_WARN("[POOL] ring pool 0x{:08X} not as expected (cap {} used {} cursors {}/{} ring 0x{:08X} items "
                  "0x{:08X}); left alone",
                  a, cap, used, take, give, ring, items);
      continue;
    }
    const uint32_t n = pool.cap / 32 * vehicles;
    const uint32_t ring_bytes = (n * 4 + 127) & ~127u;
    const uint32_t block =
        rex::system::kernel_state()->memory()->SystemHeapAlloc(ring_bytes + n * pool.item_size, 0x1000);  // zeroed
    if (block == 0) {
      REXLOG_WARN("[POOL] ring pool 0x{:08X}: no memory for {}; left alone", a, n);
      continue;
    }
    const uint32_t new_items = block + ring_bytes;
    for (uint32_t i = 0; i < n; ++i) guest::Store32(base, block + 4 * i, new_items + i * pool.item_size);
    guest::Store32(base, a + 24, new_items);
    guest::Store32(base, a + 20, block);
    guest::Store32(base, a + 4, n);
    g_pools_moved.fetch_or(1u << p);
    REXLOG_INFO("[POOL] ring pool 0x{:08X} ({} bytes each) {} -> {} at 0x{:08X}", a, pool.item_size, pool.cap, n, block);
  }
}
}  // namespace

void crackdown::hooks::PooledFactoryInit(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  const uint32_t cap = ctx.r5.u32;
  const int want = REXCVAR_GET(crackdown_vehicle_instances);
  // The cap also sizes the factory's slot table (sub_82667DA0 on +12), so it has to be raised here, at boot.
  if (cap == 32 && want > 32) ctx.r5.u64 = uint32_t(std::min(want, 255));
  original(ctx, base);
  if (cap == 32) {
    g_vehicle_factory = ctx.r3.u32;
    if (want > 32 && g_pools_moved == 0) GrowVehiclePools(base, guest::Load32(base, ctx.r3.u32 + 4));
  }
  REXLOG_INFO("[POOL] pooled factory 0x{:08X} cap {} -> {}", ctx.r3.u32, cap, guest::Load32(base, ctx.r3.u32 + 4));
}

// The vehicle factory reset (vtable +12, sub_8254CD30, run on world load) prewarms 2+2+2+4+22 = 32 parked vehicles and
// zeroes a stack array of cap words in a 576-byte frame, so it must still see 32 while it runs. Traffic only works
// from parked vehicles (making a fresh one from a traffic request fails in the class lookup), so with a bigger cap the
// reset runs once per 32 to park that many; the bigger cap goes back once it is done.
void crackdown::hooks::VehicleFactoryReset(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  const uint32_t factory = ctx.r3.u32;
  const int want = REXCVAR_GET(crackdown_vehicle_instances);
  if (factory == 0 || factory != g_vehicle_factory || want <= 32) {
    original(ctx, base);
    return;
  }
  const uint32_t cap = guest::Load32(base, factory + 4);
  const PPCContext entry = ctx;
  for (uint32_t round = 0; round < (cap + 31) / 32; ++round) {
    ctx = entry;
    guest::Store32(base, factory + 4, 32);
    t_in_reset = true;
    original(ctx, base);
    t_in_reset = false;
    { const uint32_t rp = guest::Load32(base, 0x82E16E08); if (rp) { const uint32_t cap_ = guest::Load32(base, rp + 0x14), ring_ = guest::Load32(base, rp + 0x24); uint32_t nn = 0, first_null = 0xFFFFFFFF, lastnn = 0; for (uint32_t i = 0; i < cap_; ++i) { const uint32_t v = guest::Load32(base, ring_ + 4 * i); if (v) { ++nn; lastnn = i; } else if (first_null == 0xFFFFFFFF && i >= guest::Load32(base, rp + 0x1c)) first_null = i; } REXLOG_INFO("[POOL] render ring: {} non-null, last non-null idx {}, first null at/after cursor {}, ring[0] 0x{:08X} ring[1] 0x{:08X} ring[last] 0x{:08X}", nn, lastnn, first_null, guest::Load32(base, ring_), guest::Load32(base, ring_ + 4), guest::Load32(base, ring_ + 4 * lastnn)); } if (rp) REXLOG_INFO("[POOL] render pool 0x{:08X}: cap {} used {} cursor {} ring 0x{:08X} +20 0x{:08X} +28 0x{:08X} +4 0x{:08X} +8 0x{:08X} +C 0x{:08X} +10 0x{:08X}", rp, guest::Load32(base, rp + 0x14), guest::Load32(base, rp + 0x18), guest::Load32(base, rp + 0x1c), guest::Load32(base, rp + 0x24), guest::Load32(base, rp + 0x20), guest::Load32(base, rp + 0x28), guest::Load32(base, rp + 4), guest::Load32(base, rp + 8), guest::Load32(base, rp + 0xc), guest::Load32(base, rp + 0x10)); }
    { const uint32_t tp = guest::Load32(base, 0x82E79B20); if (tp) REXLOG_INFO("[POOL] transform pool used {} of {}", guest::Load32(base, tp + 8), guest::Load32(base, tp + 4)); }
    REXLOG_INFO("[POOL] vehicle factory reset round {}: made {}, failed {}", round + 1, g_reset_made.exchange(0),
                g_reset_null.exchange(0));
  }
  guest::Store32(base, factory + 4, cap);
  const uint32_t table = guest::Load32(base, factory + 56);
  const uint32_t slots = table ? guest::Load32(base, table) : 0;
  REXLOG_INFO("[POOL] vehicle factory 0x{:08X} reset {} times with cap 32, back to {} (slot table 0x{:08X}, {} slots)", factory,
              (cap + 31) / 32, cap, slots, slots ? guest::Load32(base, slots + 4) : 0);
}

// Each ring pool is emptied on shutdown (sub_82384F38 .. sub_82385DD0) with a stack map sized for its original cap;
// once the pool has moved that map would overflow, so it is skipped (the game is exiting).
void crackdown::hooks::RingPoolEmpty(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  const uint32_t moved = g_pools_moved;
  for (size_t p = 0; p < std::size(kVehiclePools); ++p) {
    if ((moved >> p & 1) && ctx.r3.u32 == kVehiclePools[p].address) return;
  }
  original(ctx, base);
}

// Each vehicle also makes an object of type 0x40182060 from a static factory at 0x82EF4D38, built with cap 32 by the
// base factory constructor sub_823DA998 (from the static initializer sub_82B9F5F8). Its slot table follows the cap,
// so it is raised with the vehicle cap.
void crackdown::hooks::FactoryInit(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  constexpr uint32_t kVehicleSidekick = 0x82EF4D38;
  const int want = REXCVAR_GET(crackdown_vehicle_instances);
  const bool raise = ctx.r3.u32 == kVehicleSidekick && ctx.r5.u32 == 32 && want > 32;
  if (raise) ctx.r5.u64 = uint32_t(std::min(want, 255));
  const uint32_t factory = ctx.r3.u32;
  original(ctx, base);
  if (raise) REXLOG_INFO("[POOL] factory 0x{:08X} cap 32 -> {}", factory, guest::Load32(base, factory + 4));
}

// Factory slot pick (sub_823DB238, vtable +68 of the base factory): during the parked-vehicle rounds, count misses.
void crackdown::hooks::FactorySlot(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  const uint32_t factory = ctx.r3.u32;
  original(ctx, base);
  if (!t_in_reset || ctx.r3.u32 != 0) return;
  static std::atomic<int> logs{0};
  if (logs.fetch_add(1) < 6) {
    const uint32_t t = guest::Load32(base, factory + 56);
    const uint32_t s = t ? guest::Load32(base, t) : 0;
    REXLOG_INFO("[POOL] no free slot in factory 0x{:08X} (cap {}, {} slots)", factory, guest::Load32(base, factory + 4),
                s ? guest::Load32(base, s + 4) : 0);
  }
}

// Vehicle factory release (vtable +48, sub_8254D430): who parks vehicles, tallied by return address every 10 s.
void crackdown::hooks::VehicleRelease(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  {
    std::lock_guard life_lock(g_life_mutex);
    auto it = g_life.find(ctx.r4.u32);
    if (it != g_life.end()) {
      static uint32_t buckets[6];  // <0.1 s, <1 s, <5 s, <20 s, <60 s, more
      static uint32_t flags_set = 0, total = 0;
      static int64_t life_last = 0;
      const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - it->second.born).count();
      ++buckets[s < 0.1 ? 0 : s < 1 ? 1 : s < 5 ? 2 : s < 20 ? 3 : s < 60 ? 4 : 5];
      flags_set += it->second.flag224 != 0;
      ++total;
      g_life.erase(it);
      const int64_t t = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count();
      if (t - life_last >= 10000) {
        life_last = t;
        REXLOG_INFO("[SPOTS] traffic cars parked: {} (lived <0.1s {}, <1s {}, <5s {}, <20s {}, <60s {}, longer {}; "
                    "+224 set at birth {}; still alive {})",
                    total, buckets[0], buckets[1], buckets[2], buckets[3], buckets[4], buckets[5], flags_set,
                    g_life.size());
        for (auto& b : buckets) b = 0;
        flags_set = total = 0;
      }
    }
  }
  std::array<uint32_t, 8> chain{};
  {
    std::lock_guard kill_lock(g_kill_mutex);
    auto it = g_kill_chains.find(ctx.r4.u32);
    if (it != g_kill_chains.end()) {
      static std::map<std::array<uint32_t, 8>, uint32_t> queued;
      static int64_t queued_last = 0;
      ++queued[it->second];
      g_kill_chains.erase(it);
      const int64_t t = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count();
      if (t - queued_last >= 15000) {
        queued_last = t;
        for (const auto& [c, n] : queued) {
          REXLOG_INFO("[SPOTS] {} parked vehicles were queued via {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X}", n,
                      c[0], c[1], c[2], c[3], c[4], c[5], c[6], c[7]);
        }
        queued.clear();
      }
    }
  }
  chain[0] = uint32_t(ctx.lr);
  uint32_t sp = ctx.r1.u32;
  for (size_t i = 1; i < chain.size(); ++i) {
    if (!guest::Plausible(sp)) break;
    const uint32_t back = guest::Load32(base, sp);
    if (!guest::Plausible(back) || back <= sp || back - sp > 0x10000) break;
    const uint32_t lr = guest::Load32(base, back - 8);
    if (lr < 0x82000000u || lr >= 0x83000000u) break;
    chain[i] = lr;
    sp = back;
  }
  original(ctx, base);
  static std::mutex mutex;
  static std::map<std::array<uint32_t, 8>, uint32_t> tally;
  static int64_t last = 0;
  const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now().time_since_epoch())
                          .count();
  std::lock_guard lock(mutex);
  if (tally.size() < 60) ++tally[chain];
  if (now - last < 15000) return;
  last = now;
  for (const auto& [c, n] : tally) {
    REXLOG_INFO("[SPOTS] parked {} vehicles via {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X}", n, c[0], c[1],
                c[2], c[3], c[4], c[5], c[6], c[7]);
  }
  tally.clear();
}

void crackdown::hooks::KillObjectA(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  const uint32_t obj = ctx.r4.u32;
  if (obj != 0) {
    std::array<uint32_t, 8> chain{};
    chain[0] = uint32_t(ctx.lr);
    uint32_t sp = ctx.r1.u32;
    for (size_t i = 1; i < chain.size(); ++i) {
      if (!guest::Plausible(sp)) break;
      const uint32_t back = guest::Load32(base, sp);
      if (!guest::Plausible(back) || back <= sp || back - sp > 0x10000) break;
      const uint32_t lr = guest::Load32(base, back - 8);
      if (lr < 0x82000000u || lr >= 0x83000000u) break;
      chain[i] = lr;
      sp = back;
    }
    std::lock_guard lock(g_kill_mutex);
    if (g_kill_chains.size() >= 20000) g_kill_chains.clear();
    g_kill_chains[obj] = chain;
    static std::map<std::array<uint32_t, 8>, uint32_t> all;
    static int64_t all_last = 0;
    if (all.size() < 60) ++all[chain];
    const int64_t t = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now().time_since_epoch())
                          .count();
    if (t - all_last >= 15000) {
      all_last = t;
      for (const auto& [c, n] : all) {
        REXLOG_INFO("[SPOTS] destroy-queued {} objects via {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X}", n,
                    c[0], c[1], c[2], c[3], c[4], c[5], c[6], c[7]);
      }
      all.clear();
    }
  }
  original(ctx, base);
}

// sub_8251BED8 tears a vehicle down (kills its +2116 part); every new guest call chain into it is logged once.
void crackdown::hooks::VehicleTeardown(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  std::array<uint32_t, 8> chain{};
  chain[0] = uint32_t(ctx.lr);
  uint32_t sp = ctx.r1.u32;
  for (size_t i = 1; i < chain.size(); ++i) {
    if (!guest::Plausible(sp)) break;
    const uint32_t back = guest::Load32(base, sp);
    if (!guest::Plausible(back) || back <= sp || back - sp > 0x10000) break;
    const uint32_t lr = guest::Load32(base, back - 8);
    if (lr < 0x82000000u || lr >= 0x83000000u) break;
    chain[i] = lr;
    sp = back;
  }
  {
    static std::mutex mutex;
    static std::map<std::array<uint32_t, 8>, uint32_t> seen;
    std::lock_guard lock(mutex);
    if (seen.size() < 40 && ++seen[chain] == 1) {
      REXLOG_INFO("[SPOTS] teardown chain {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X}", chain[0], chain[1],
                  chain[2], chain[3], chain[4], chain[5], chain[6], chain[7]);
    }
  }
  original(ctx, base);
}

// Traffic bubble. Each step the world's range check (TU6 sub_821464B8(viewer r3, type node r4), once per object type)
// compares every object's squared distance to the camera viewer with the viewer's radii: 0x82E7DA68 (100 m, squared)
// to activate and 0x82E7DA70 (105 m) to stay active. An inactive object past the first radius, or an active one past
// the second, that is transient (+224 set, as every traffic car is) is queued for destroy (sub_82142338 -> the
// world's destroy list at +260, emptied by sub_821416C0). Traffic spawns its cars 105-130 m out so they never pop
// in, so with more cars wanted most of them died the next step (70% lived < 1 s) and only ~30 ever stood.
// crackdown_traffic_radius widens both radii (same 5 m gap) while the vehicle type ([0x830C5210]) is checked;
// pedestrians and everything else keep 100 m. Seated drivers are never demoted there, so they ride along.
// Bench, 64 vehicles: 150 m keeps all 64 alive (~45 within 100 m, stock ~15), no churn, low 1% fps up from 21 to 31.
// Runs on the game thread, so co-op copies with the same value stay identical.
REXCVAR_DEFINE_INT32(crackdown_traffic_radius, 0, "Crackdown",
                     "Traffic cars stay alive within this many metres of the camera: 0 keeps the original 100 "
                     "(must match on both co-op copies)")
    .range(0, 400);

namespace crackdown {
namespace {
constexpr uint32_t kViewerActivateRadiusSq = 0x82E7DA68;
constexpr uint32_t kViewerKeepRadiusSq = 0x82E7DA70;
constexpr uint32_t kVehicleTypeGlobal = 0x830C5210;
}  // namespace
}  // namespace crackdown

void crackdown::hooks::TrafficRangeCheck(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  const int radius = REXCVAR_GET(crackdown_traffic_radius);
  const uint32_t node = ctx.r4.u32;
  if (radius <= 0 || !guest::Plausible(node)) {
    original(ctx, base);
    return;
  }
  const uint32_t type = guest::Load32(base, node + 0x10);
  const float activate = guest::LoadFloat(base, kViewerActivateRadiusSq);
  const float keep = guest::LoadFloat(base, kViewerKeepRadiusSq);
  const float want = float(radius) * float(radius);
  if (type == 0 || type != guest::Load32(base, kVehicleTypeGlobal) || !(want > activate)) {
    original(ctx, base);
    return;
  }
  const float want_keep_root = float(radius) + std::sqrt(keep) - std::sqrt(activate);
  guest::StoreFloat(base, kViewerActivateRadiusSq, want);
  guest::StoreFloat(base, kViewerKeepRadiusSq, want_keep_root * want_keep_root);
  original(ctx, base);
  guest::StoreFloat(base, kViewerActivateRadiusSq, activate);
  guest::StoreFloat(base, kViewerKeepRadiusSq, keep);
  static std::atomic<bool> told{false};
  if (!told.exchange(true)) {
    REXLOG_INFO("Traffic radius: vehicles stay active within {} m (original {:.0f} m)", radius, std::sqrt(activate));
  }
}
// TEMP probe: vehicle init (vt+0x44) status during the factory reset.
void crackdown::hooks::TempVehicleInit(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  const uint32_t out = ctx.r3.u32, obj = ctx.r4.u32;
  original(ctx, base);
  if (!t_in_reset) return;
  const uint32_t status = guest::Load32(base, out);
  static std::atomic<int> calls{0}, bad{0};
  const int c = calls.fetch_add(1) + 1;
  const bool fail = status == guest::Load32(base, 0x82CCEFC8);
  if (fail && bad.fetch_add(1) < 8) REXLOG_INFO("[POOL] vehicle init failed: obj 0x{:08X} status 0x{:08X} (call {})", obj, status, c);
  if (c % 32 == 0) REXLOG_INFO("[POOL] vehicle init calls {}, failed {}", c, bad.load());
}
// TEMP probe: trace of the vehicle init call tree per parked create; dumped when a create fails.
namespace crackdown { namespace {
struct TraceEvent { uint32_t addr; int depth; uint32_t ret; uint32_t status; };
thread_local std::vector<TraceEvent> t_trace;
thread_local int t_trace_depth = 0;
} }
void crackdown::hooks::StatusProbe(PPCContext& ctx, uint8_t* base, GuestFunction original, uint32_t addr) {
  if (!t_in_deferred) { original(ctx, base); return; }
  const uint32_t out = ctx.r3.u32, sp = ctx.r1.u32;
  const int d = ++t_trace_depth;
  original(ctx, base);
  --t_trace_depth;
  const bool stack_out = out >= sp && out - sp < 0x4000;
  if (t_trace.size() < 4000) t_trace.push_back({addr, d, ctx.r3.u32, stack_out ? guest::Load32(base, out) : 0xDEADu});
}
void crackdown::hooks::TraceBegin() { t_trace.clear(); t_trace_depth = 0; }
void crackdown::hooks::TraceDump(const char* why) {
  static std::atomic<int> dumps{0};
  if (dumps.fetch_add(1) >= 3) return;
  std::string s;
  for (const auto& e : t_trace) {
    if (e.status == 0xFFFFFFFFu || e.ret == 0) s += fmt::format(" {:08X}/d{}/r{:X}/s{:X}", e.addr, e.depth, e.ret, e.status);
  }
  REXLOG_INFO("[POOL] trace ({}, {} calls):{}", why, t_trace.size(), s);
}

// Transform pool. Every model instance takes one 96-byte transform node per bone, twice (double-buffered), from the
// ring pool at [0x82E79B20] (TU6: alloc sub_82400A80, free sub_824009B0; cap +4 = 40000, used +8, take +12, give +16,
// ring +20, items +24, both inline after the header). A car takes up to ~260, so with crackdown_vehicle_instances
// above 64 the prewarm ran it dry near 90 cars: the model init (sub_823DFC30 -> sub_823F85B0) failed, the cars came
// back null and the player's weapon spawn then crashed (sub_826BC9B0 on null). The pool grows at its first alloc
// by (vehicles - 32) * 384 nodes: a new ring holds the free nodes it had plus the new ones; alloc and free only use
// the ring pointer and cap. The shutdown sweep sub_82400E80 assumes the inline layout, so it's skipped once moved.
namespace crackdown {
namespace {
constexpr uint32_t kTransformPoolGlobal = 0x82E79B20;
constexpr uint32_t kTransformNodeSize = 0x60;
std::atomic<uint32_t> g_transform_pool_moved{0};  // the pool's address once grown
std::atomic<bool> g_transform_pool_checked{false};

void GrowTransformPool(uint8_t* base, uint32_t pool, uint32_t extra) {
  const uint32_t cap = guest::Load32(base, pool + 4), used = guest::Load32(base, pool + 8);
  const uint32_t take = guest::Load32(base, pool + 12), ring = guest::Load32(base, pool + 20);
  if (cap == 0 || used > cap || take >= cap || !guest::Plausible(ring)) {
    REXLOG_WARN("[POOL] transform pool 0x{:08X} not as expected (cap {} used {} take {} ring 0x{:08X}); left alone",
                pool, cap, used, take, ring);
    return;
  }
  const uint32_t n = cap + extra;
  const uint32_t ring_bytes = (n * 4 + 127) & ~127u;
  const uint32_t block = rex::system::kernel_state()->memory()->SystemHeapAlloc(
      ring_bytes + extra * kTransformNodeSize, 0x1000);  // zeroed
  if (block == 0) {
    REXLOG_WARN("[POOL] transform pool 0x{:08X}: no memory for {} more nodes; left alone", pool, extra);
    return;
  }
  const uint32_t nodes = block + ring_bytes;
  const uint32_t free_count = cap - used;
  for (uint32_t i = 0; i < free_count; ++i) {
    guest::Store32(base, block + 4 * i, guest::Load32(base, ring + 4 * ((take + i) % cap)));
  }
  for (uint32_t j = 0; j < extra; ++j) guest::Store32(base, block + 4 * (free_count + j), nodes + j * kTransformNodeSize);
  guest::Store32(base, pool + 20, block);
  guest::Store32(base, pool + 12, 0);
  guest::Store32(base, pool + 16, (free_count + extra) % n);
  guest::Store32(base, pool + 4, n);
  g_transform_pool_moved = pool;
  REXLOG_INFO("[POOL] transform pool 0x{:08X}: {} -> {} nodes ({} in use), ring 0x{:08X}, new nodes 0x{:08X}", pool,
              cap, n, used, block, nodes);
}
}  // namespace
}  // namespace crackdown

void crackdown::hooks::TransformPoolAlloc(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  if (!g_transform_pool_checked.load(std::memory_order_relaxed)) {
    const uint32_t pool = ctx.r3.u32;
    const int want = REXCVAR_GET(crackdown_vehicle_instances);
    if (pool != 0 && pool == guest::Load32(base, kTransformPoolGlobal)) {
      g_transform_pool_checked = true;
      if (want > 32) GrowTransformPool(base, pool, uint32_t(std::min(want, 255) - 32) * 384);
    }
  }
  original(ctx, base);
}

void crackdown::hooks::TransformPoolEmpty(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  if (ctx.r3.u32 != 0 && ctx.r3.u32 == g_transform_pool_moved.load()) return;
  original(ctx, base);
}

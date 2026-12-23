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

#include <rex/kernel/heap.h>
#include <rex/logging/log_category.h>
#include <rex/ppc/context.h>

#include "guest_hooks.h"
#include "guest_layout.h"
#include "guest_memory.h"
#include "settings.h"


namespace crackdown {

int CrowdDensityPercent() { return std::clamp(crackdown::Settings().crowd_density.Get(), 25, 2000); }
int TrafficDensityPercent() { return std::clamp(crackdown::Settings().traffic_density.Get(), 25, 1000); }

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
    const int cars = crackdown::Settings().traffic_cars.Get();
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
  uint8_t* base = crackdown::guest::Membase();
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
  uint8_t* base = crackdown::guest::Membase();
  const int percent = TrafficDensityPercent();
  ScaleTrafficTuning(base, percent);
  const int32_t original = int32_t(target.u32);
  int32_t scaled = original;
  const int32_t cars = crackdown::Settings().traffic_cars.Get();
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
  uint8_t* base = crackdown::guest::Membase();
  REXLOG_INFO("[TRAFFIC] still wanted {} (kinds out {} / {}), vehicle pools free {} and {}; ring pools used:{}",
              int32_t(r29.u32), r28.u32, r27.u32, int32_t(r31.u32), int32_t(r3.u32), crackdown::RingPoolUsage(base));
}

// Civilian cars a zone still wants (TU6 sub_82578C00(?, kind r4, zone table r5, civilians out r6, cap r7, scale f1)):
// floor(zone density x constant x kind factor x f1 x tuning +29) minus the civilians out, kept to a byte (clrlwi 24)
// and capped by r7. With a big crackdown_traffic_cars the +29 tuning (up to 255) pushes the zone target past 255, the
// byte wraps to a small number and traffic stops near 70 cars. Same arithmetic here, saturating at 255 instead.
void crackdown::hooks::CivilianCarTarget(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  if (crackdown::Settings().traffic_cars.Get() <= 0) {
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

void crackdown::hooks::ObjectPoolCapacity(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  const uint32_t type = ctx.r4.u32;
  original(ctx, base);
  const int scale = std::clamp(crackdown::Settings().object_pool_scale.Get(), 100, 500);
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

// ---- Vehicle instance cap ----
// Pooled factories (sub_823DB4F8, cap in r5 stored at factory +4) keep live + parked instances under that cap; a new
// one is only made (sub_823DB988 -> sub_823D2C30) while there is room. Built at boot with caps 32 (vehicles), 166 and
// 152. With the cap at 32, traffic stalls near 30 cars however many spots and pool budget it gets.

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
    s += std::format(" {:08X} {}/{}", pool.address, guest::Load32(base, pool.address + 8),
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
        (&REX_RUNTIME()->GetGuestHeap())->SystemHeapAlloc(ring_bytes + n * pool.item_size, 0x1000);  // zeroed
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
  const int want = crackdown::Settings().vehicle_instances.Get();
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
  const int want = crackdown::Settings().vehicle_instances.Get();
  if (factory == 0 || factory != g_vehicle_factory || want <= 32) {
    original(ctx, base);
    return;
  }
  const uint32_t cap = guest::Load32(base, factory + 4);
  const PPCContext entry = ctx;
  for (uint32_t round = 0; round < (cap + 31) / 32; ++round) {
    ctx = entry;
    guest::Store32(base, factory + 4, 32);
    original(ctx, base);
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
  const int want = crackdown::Settings().vehicle_instances.Get();
  const bool raise = ctx.r3.u32 == kVehicleSidekick && ctx.r5.u32 == 32 && want > 32;
  if (raise) ctx.r5.u64 = uint32_t(std::min(want, 255));
  const uint32_t factory = ctx.r3.u32;
  original(ctx, base);
  if (raise) REXLOG_INFO("[POOL] factory 0x{:08X} cap 32 -> {}", factory, guest::Load32(base, factory + 4));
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

namespace crackdown {
namespace {
constexpr uint32_t kViewerActivateRadiusSq = 0x82E7DA68;
constexpr uint32_t kViewerKeepRadiusSq = 0x82E7DA70;
constexpr uint32_t kVehicleTypeGlobal = 0x830C5210;
}  // namespace
}  // namespace crackdown

void crackdown::hooks::TrafficRangeCheck(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  const int radius = crackdown::Settings().traffic_radius.Get();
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
  const uint32_t block = (&REX_RUNTIME()->GetGuestHeap())->SystemHeapAlloc(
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
    const int want = crackdown::Settings().vehicle_instances.Get();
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

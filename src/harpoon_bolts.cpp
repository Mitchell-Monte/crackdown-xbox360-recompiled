// Harpoon bolts time out: a bolt stuck in the world is destroyed crackdown_harpoon_bolt_seconds after it was made.
//
// Retail bolts (cHarpoonBolt, TU6 constructor sub_823A4290, destructor body sub_823A43C8) stay until something else
// removes them, so with plenty of ammo they fill the render entity pool (see null_guards.cpp). The constructor hook
// stamps each bolt with the simulation tick it was made on; at each simulation step (in co-op the retail checksum
// step, which runs at the same point of the same step on both copies; alone, the start of the simulation update)
// bolts older than the limit go through the game's own entity destroy (sub_823D25A8, the call the world uses for any
// entity), oldest first. Bolts are made in the same order on the same tick on both copies, so both copies destroy the
// same bolts on the same tick.

#include <algorithm>
#include <cstdint>
#include <mutex>
#include <vector>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ppc.h>

#include "guest_hooks.h"
#include "guest_layout.h"
#include "guest_memory.h"

REXCVAR_DEFINE_INT32(crackdown_harpoon_bolt_seconds, 300, "Crackdown",
                     "Harpoon bolts disappear this many seconds after they are fired (0 = never, as retail). Both "
                     "co-op copies must match.");

namespace crackdown {
void HarpoonBoltStep(PPCContext& ctx, uint8_t* base, uint32_t tick);
void HarpoonBoltSoloStep(PPCContext& ctx, uint8_t* base);
}  // namespace crackdown

namespace {
namespace guest = crackdown::guest;
using GuestFn = void (*)(PPCContext&, uint8_t*);

constexpr uint32_t kTicksPerSecond = 30;
constexpr uint32_t kEntityWorld = 0x82E79AD8;  // TU6: the world object sub_823D25A8 is called on
constexpr uint32_t kDestroyEntity = 0x823D25A8;
constexpr uint32_t kMaxDestroysPerStep = 4;

// TU6 image layout (generated/tu6/crackdown_pch.h): the host function table follows the image.
constexpr uint64_t kImageBase = 0x82000000ull, kImageSize = 0x16C0000ull, kCodeBase = 0x82140000ull,
                   kCodeSize = 0xAC2DF4ull;
GuestFn LookupGuest(uint8_t* base, uint32_t address) {
  if (uint64_t(address) - kCodeBase >= kCodeSize) return nullptr;
  return *reinterpret_cast<GuestFn*>(base + kImageBase + kImageSize + (uint64_t(address) - kCodeBase) * 2);
}

struct Bolt {
  uint32_t object;
  uint32_t born;
  bool destroying;
};
std::mutex g_mutex;
std::vector<Bolt> g_bolts;  // in construction order
uint32_t g_expired = 0;

uint32_t CurrentTick(uint8_t* base) {
  const uint32_t timing = guest::Load32(base, crackdown::Layout().timing_object);
  return guest::Plausible(timing) ? guest::Load32(base, timing + 16) : 0;
}

void Forget(uint32_t object) {
  std::lock_guard lock(g_mutex);
  std::erase_if(g_bolts, [object](const Bolt& bolt) { return bolt.object == object; });
}
}  // namespace

void crackdown::hooks::BoltConstructed(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  const uint32_t object = ctx.r3.u32;
  original(ctx, base);
  Forget(object);  // a pooled object can be built again at the same address
  std::lock_guard lock(g_mutex);
  g_bolts.push_back({object, CurrentTick(base), false});
  static uint32_t made = 0;
  if (++made <= 3 || made % 200 == 0) {
    REXLOG_INFO("[BOLT] harpoon bolt 0x{:08X} made at tick {} ({} made, {} tracked)", object, g_bolts.back().born, made,
                g_bolts.size());
  }
}

void crackdown::hooks::BoltDestroyed(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  Forget(ctx.r3.u32);
  original(ctx, base);
}

void crackdown::HarpoonBoltStep(PPCContext& ctx, uint8_t* base, uint32_t tick) {
  const int32_t seconds = REXCVAR_GET(crackdown_harpoon_bolt_seconds);
  if (seconds <= 0 || tick == 0) return;
  const uint32_t lifetime = uint32_t(seconds) * kTicksPerSecond;

  std::vector<uint32_t> expired;
  {
    std::lock_guard lock(g_mutex);
    for (Bolt& bolt : g_bolts) {
      if (expired.size() >= kMaxDestroysPerStep) break;
      if (bolt.destroying || tick - bolt.born < lifetime || tick < bolt.born) continue;
      bolt.destroying = true;  // the destroy may be deferred or pooled: never ask twice
      expired.push_back(bolt.object);
    }
  }
  if (expired.empty()) return;

  const GuestFn destroy = LookupGuest(base, kDestroyEntity);
  if (!destroy) return;
  const uint32_t world = guest::Load32(base, kEntityWorld);
  for (const uint32_t object : expired) {
    if (!guest::Plausible(object) || !guest::Plausible(guest::Load32(base, object))) continue;
    const PPCContext saved = ctx;
    ctx.r1.u64 = (saved.r1.u32 - 0x200) & ~0xFull;
    ctx.r3.u64 = world;
    ctx.r4.u64 = object;
    ctx.lr = 0;
    destroy(ctx, base);
    ctx = saved;
    ++g_expired;
    if (g_expired <= 5 || g_expired % 50 == 0) {
      size_t tracked = 0;
      {
        std::lock_guard lock(g_mutex);
        tracked = g_bolts.size();
      }
      REXLOG_INFO("[BOLT] tick {}: harpoon bolt 0x{:08X} timed out after {} s (expired {}, tracked {})", tick, object,
                  seconds, g_expired, tracked);
    }
  }
}

// Outside a co-op session (no checksum step) the sweep runs at the start of each simulation update instead.
void crackdown::HarpoonBoltSoloStep(PPCContext& ctx, uint8_t* base) {
  if (guest::Load32(base, crackdown::Layout().coop_session) != 0) return;
  crackdown::HarpoonBoltStep(ctx, base, CurrentTick(base));
}

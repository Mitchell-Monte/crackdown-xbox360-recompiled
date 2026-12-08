// Gang aggression: gangs hunt the players sooner and for longer.
//
// Each gang (cGangInfo, cGangManager at 0x82E79C54, gang list at manager +144) keeps an enforcer rating per agency
// player as a float at +84 (player 0) and +88 (player 1). The gang event handler (TU6 sub_8240D520) adds 1.0 to it for
// each gang member the player kills, through the clamped setter sub_824110E0(gang, rating f1, player r5), which keeps
// it in [0, max] with max = the int at +56 (SetMaxEnforcerRating). The gang update sub_8240D800 runs every step: once a
// rating reaches max it calls sub_82410F20(gang, player, 1), which sets the "enforcers active" byte at +92+player,
// queues the event that sends the gang's enforcer squads (SetupEnforcerVehicle/AddEnfVehicleType: armed gang cars) at
// that player, and shows the HUD warning. After +68 seconds without a kill (timer at +60, reset by each kill) the
// rating drops each step by 1 / (decrement time * k), where the decrement time is +72 while enforcers are active and
// +64 when idle; at 0 it calls sub_82410F20(gang, player, 0) and the squads are called off. The scripts set +56, +64,
// +68 and +72 for each gang at load (handlers 82552AA8, 8240EA98, 8240EAB0, 8240EAA0).
//
// crackdown_gang_aggression (percent, 100 = retail) scales:
//   - each rating increase (kills): rating gain * percent / 100, clamped to max as before, so the hunt starts after
//     100/percent as many kills;
//   - the decay times and the wait before decay: * percent / 100, so ratings, and the hunt, last that much longer.
//   - above 100%, enforcer drivers break traffic laws and ram instead of chase (see DriveChase below).
// Every change runs on the game thread inside the simulation (script setup or a simulation step) and depends only on
// the setting, so both co-op copies make the same change on the same step; the gang fields are part of the retail
// co-op checksum (sub_82410060), which would catch a mismatch. Both copies must use the same value.

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <string>

#include <fmt/format.h>
#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ppc.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

#include "cheat_hooks.h"
#include "gang_heat.h"
#include "guest_hooks.h"
#include "guest_layout.h"
#include "guest_memory.h"
#include "settings.h"

REXCVAR_DEFINE_INT32(crackdown_gang_aggression, 100, "Crackdown",
                     "Gang aggression in percent (100 = original, up to 1000): kills raise gang heat that much faster "
                     "and gangs keep hunting you that much longer. Both co-op copies must match.");

REXCVAR_DEFINE_INT32(crackdown_agency_test_heat_tick, 0, "Crackdown",
                     "Testing: at this simulation tick both players get 3 stars of Agency heat (0 = off)");

namespace {
namespace guest = crackdown::guest;

constexpr uint32_t kRatingBase = 84;     // float per player: +84, +88
constexpr uint32_t kMaxRating = 56;      // int
constexpr uint32_t kEnforcersActive = 92;  // byte per player

int Percent() { return std::clamp(REXCVAR_GET(crackdown_gang_aggression), 100, 1000); }

// ---- Agency heat ----------------------------------------------------------------------------------------------------
// The Agency's own Peacekeepers are gang 1 in the gang table (0 Civilians, 1 PeaceKeepers, 2/3 Agency Player 0/1,
// 4 Muchachos, 5 Mob, then Corporation, Freaks, Rebels; name at gang +112, id at +104). The scripts already give them
// enforcers (AddEnfCharacterType AIag_Male/FemalePeacekeeper with the Variation_PeacekeeperL1..L5 looks,
// AddEnfVehicleType CIV_003_PoliceCar, squads at levels 0-5) and a max rating of 30, and killing Peacekeepers raises
// their rating like any gang's; civilian kills raise it too (natively, one for one, like a Peacekeeper kill).
// With crackdown_agency_heat:
//   - the Agency sends its hit squads from 4 stars (80% of max) rather than at max (below the hunt the Peacekeepers
//     just patrol; he wanted the squads to mean something, so not at 2-3 stars, which come easily);
//   - the squads' level is the star count, so more heat brings the better-armed L4/L5 Peacekeepers;
//   - at 4 and 5 stars the squads also come in black SUVs, military SUVs and APCs (AddAgencyVehicles).
// All of it runs inside the simulation step from the synced gang ratings, so both co-op copies do the same thing.
constexpr uint32_t kPeaceKeepers = 1;
constexpr int kAgencyHuntStars = 4;
// A gang is taken out once all its bosses are dead. cGangInfo +203 is the flag the script call GetAllBossesDead
// (sub_82411190) returns; the bosses themselves are cBossInfo pointers at +208 (count +204) with a dead byte at +148
// (what GetAnyBossesDead, sub_824111B8, checks). Either counts.
constexpr uint32_t kAllBossesDead = 203, kBossCount = 204, kBosses = 208, kBossDead = 148;

uint32_t GangIdAt(uint8_t* base, uint32_t gang) { return guest::Load32(base, gang + 104); }
// The name is text stored in the gang itself at +112 ("Muchachos"), not a pointer to it.
std::string GangName(uint8_t* base, uint32_t gang) {
  std::string out;
  for (uint32_t i = 0; i < 32; ++i) {
    const char c = char(guest::Load8(base, gang + 112 + i));
    if (c < 32 || c > 126) break;
    out.push_back(c);
  }
  return out;
}
// Only the three gangs with bosses (ids 4-6) are checked: in the others those offsets hold unrelated data (in one, the
// text of a name), and following it as a pointer crashed both co-op copies at their first gang update. Every boss
// pointer must also land in readable guest memory before it is followed.
bool GuestReadable(uint32_t address) {
  if (!guest::Plausible(address)) return false;
  auto* heap = rex::system::kernel_state()->memory()->LookupHeap(address);
  uint32_t protect = 0;
  return heap && heap->QueryProtect(address, &protect) && (protect & rex::memory::kMemoryProtectRead) != 0;
}
bool GangWipedOut(uint8_t* base, uint32_t gang) {
  const uint32_t id = guest::Load32(base, gang + 104);
  if (id < 4 || id > 6) return false;
  if (guest::Load8(base, gang + kAllBossesDead) != 0) return true;
  const int32_t count = int32_t(guest::Load32(base, gang + kBossCount));
  if (count <= 0 || count > 16) return false;
  for (int32_t i = 0; i < count; ++i) {
    const uint32_t boss = guest::Load32(base, gang + kBosses + uint32_t(i) * 4);
    if (!GuestReadable(boss) || !GuestReadable(boss + kBossDead) || guest::Load8(base, boss + kBossDead) == 0) return false;
  }
  return true;
}

// Stars: the share of the gang's max rating, with the first stars spread out so a few kills don't light them all.
// The fifth star is the max, when the game's own hunt starts.
constexpr float kStarShare[5] = {0.10f, 0.30f, 0.60f, 0.80f, 1.0f};
int StarsOf(uint8_t* base, uint32_t gang, uint32_t player) {
  const int32_t max = int32_t(guest::Load32(base, gang + kMaxRating));
  const float rating = guest::LoadFloat(base, gang + kRatingBase + player * 4);
  if (max <= 0 || !std::isfinite(rating) || rating <= 0.0f) return 0;
  const float share = rating / float(max);
  int stars = 0;
  for (int i = 0; i < 5; ++i) {
    if (share >= kStarShare[i] - 1e-4f) stars = i + 1;
  }
  return stars;
}

// Heat bursts. Every kill used to add a full point, so one rocket into a packed crowd (20+ dead at once) maxed the heat.
// Each gang and player now keeps a "recent heat" level that drains one point every 2/3 s of simulation (20 ticks),
// capped at 12; a rise is divided by 1 + recent / 2. A lone kill still counts in full; 20 at once add about 5.5, and
// the cap keeps every kill in a long rampage worth at least a seventh of a point, so stars come from keeping it up,
// not from one blast. Replaying two real sessions' kills (with the 10/30/60/80/100% stars): 3 stars after 30-70
// kills, 5 after ~100. Tuning history, from his play: 45 ticks with no cap let the level pile up in any rampage
// (kills were soon worth 0.02: stuck at 2 stars); softness 3 with 3 stars at 50% made 3 stars come by accident.
// Counted in simulation ticks, so both co-op copies agree.
constexpr float kBurstTicksPerPoint = 20.0f;
constexpr float kBurstSoftness = 2.0f;
constexpr float kBurstCap = 12.0f;
struct Burst {
  uint32_t gang = 0;
  float level[2] = {};
  uint32_t tick[2] = {};
};
std::array<Burst, 16> g_burst;

float DampRise(uint32_t gang, uint32_t player, uint32_t tick, float rise) {
  Burst* slot = nullptr;
  for (Burst& b : g_burst) {
    if (b.gang == gang) { slot = &b; break; }
    if (!slot && b.gang == 0) slot = &b;
  }
  if (!slot) return rise;
  if (slot->gang != gang) *slot = Burst{gang};
  const float drained = tick >= slot->tick[player] ? float(tick - slot->tick[player]) / kBurstTicksPerPoint : 0.0f;
  slot->level[player] = std::max(0.0f, slot->level[player] - drained);
  slot->tick[player] = tick;
  const float damped = rise / (1.0f + slot->level[player] / kBurstSoftness);
  slot->level[player] = std::min(kBurstCap, slot->level[player] + rise);
  return damped;
}
uint32_t SimTick(uint8_t* base);

// The Agency's heat drains this many times slower: once the Peacekeepers' rating hits max, the game holds it ~30 s and
// then drops a star every ~15 s whatever the player does, so 5 stars was over before the armor arrived.
constexpr int kAgencyDecayScale = 2;

// An int field set by a gang script setter (r3 = gang, r4 = value) scaled by the aggression percent (and, for the
// Agency, by kAgencyDecayScale).
void ScaleTime(PPCContext& ctx, uint8_t* base, crackdown::hooks::GuestFunction original, const char* name) {
  int percent = Percent();
  if (REXCVAR_GET(crackdown_agency_heat) && guest::Plausible(ctx.r3.u32) && GangIdAt(base, ctx.r3.u32) == kPeaceKeepers)
    percent *= kAgencyDecayScale;
  const int32_t value = int32_t(ctx.r4.u32);
  if (percent != 100 && value > 0) {
    const int64_t scaled = std::min<int64_t>(int64_t(value) * percent / 100, INT32_MAX);
    ctx.r4.u64 = uint32_t(int32_t(scaled));
    static std::atomic<uint32_t> logged{0};
    if (logged.fetch_add(1, std::memory_order_relaxed) < 24) {
      REXLOG_INFO("[GANG] gang 0x{:08X} {} {} -> {} (aggression {}%)", ctx.r3.u32, name, value, int32_t(scaled),
                  percent);
    }
  }
  original(ctx, base);
}
}  // namespace

void crackdown::hooks::GangIdleDecayTime(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  ScaleTime(ctx, base, original, "idle decrement time");
}
void crackdown::hooks::GangActiveDecayTime(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  ScaleTime(ctx, base, original, "active decrement time");
}
void crackdown::hooks::GangDecayWaitTime(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  ScaleTime(ctx, base, original, "decrement wait time");
}

void crackdown::hooks::GangMaxRating(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  static std::atomic<uint32_t> logged{0};
  if (logged.fetch_add(1, std::memory_order_relaxed) < 12) {
    REXLOG_INFO("[GANG] gang 0x{:08X} max enforcer rating {}", ctx.r3.u32, int32_t(ctx.r4.u32));
  }
  original(ctx, base);
}

// sub_824110E0(gang, rating f1, player r5): a rise is scaled; drops and resets go through as they are.
void crackdown::hooks::GangSetRating(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  const int percent = Percent();
  const uint32_t gang = ctx.r3.u32;
  const uint32_t player = ctx.r5.u32;
  if (player < 2 && guest::Plausible(gang)) {
    const float current = guest::LoadFloat(base, gang + kRatingBase + player * 4);
    const float wanted = float(ctx.f1.f64);
    if (std::isfinite(current) && std::isfinite(wanted) && wanted > current) {
      if (GangWipedOut(base, gang)) {
        // Every boss is dead: the leftovers of a gang you took down don't raise heat any more.
        ctx.f1.f64 = double(current);
      } else {
        float rise = (wanted - current) * float(percent) / 100.0f;
        const float raw = rise;
        rise = DampRise(gang, player, SimTick(base), rise);
        ctx.f1.f64 = double(current + rise);
        // Tuning record for the Agency: each rise, before and after the burst damping.
        static std::atomic<uint32_t> rise_logs{0};
        if (GangIdAt(base, gang) == kPeaceKeepers && rise_logs.fetch_add(1, std::memory_order_relaxed) < 1500)
          REXLOG_INFO("[AGENCY] tick {}: player {} heat {:.2f} + {:.2f} (raw {:.2f}) -> {:.2f}", SimTick(base),
                      player + 1, current, rise, raw, current + rise);
      }
    }
  }
  original(ctx, base);
}

// sub_82410F20(gang, player, on): the hunt starts or stops.
void crackdown::hooks::GangEnforcers(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  const uint32_t gang = ctx.r3.u32;
  const uint32_t player = ctx.r4.u32;
  const bool on = (ctx.r5.u32 & 0xFF) != 0;
  const bool was = player < 2 && guest::Load8(base, gang + kEnforcersActive + player) != 0;
  original(ctx, base);
  if (player < 2 && was != on) {
    static std::atomic<uint32_t> logged{0};
    const uint32_t count = logged.fetch_add(1, std::memory_order_relaxed) + 1;
    if (count <= 50 || count % 100 == 0) {
      REXLOG_INFO("[GANG] gang 0x{:08X} {} hunting player {} (rating {:.2f} of {}, {} changes)", gang,
                  on ? "started" : "stopped", player + 1, guest::LoadFloat(base, gang + kRatingBase + player * 4),
                  int32_t(guest::Load32(base, gang + kMaxRating)), count);
    }
  }
}

// ---- Testing and diagnostics -------------------------------------------------------------------------------------
//
// crackdown_gang_test_hunt_tick: at that simulation tick every gang's rating for both players is set to its max, so
// the next gang update (sub_8240D800, r3 unused here; the manager is the global at 0x82E79C54, gangs inline at +144 up
// to the end pointer at +128) starts every hunt. Inside the simulation step, so both co-op copies do it on the same
// tick.
REXCVAR_DEFINE_INT32(crackdown_gang_test_hunt_tick, 0, "Crackdown",
                     "Testing: at this simulation tick every gang starts hunting both players (0 = off)");

namespace {
constexpr uint32_t kGangManagerGlobal = 0x82E79C54;
constexpr uint32_t kGangListBegin = 144;
constexpr uint32_t kGangListEnd = 128;
constexpr uint32_t kSetRating = 0x824110E0;
// Population role of an AI, set by the spawners sub_8257D4E0 (peds: 1 civilian, 3 and 5 gang enforcers) and
// sub_8257D1F0 (vehicle occupants: 2 civilian traffic, 4 and 6 gang enforcer vehicles).
constexpr uint32_t kAiRole = 2724;

using GuestFn = void (*)(PPCContext&, uint8_t*);
GuestFn LookupGuestTu6(uint8_t* base, uint32_t address) {
  constexpr uint64_t kImageBase = 0x82000000ull, kImageSize = 0x16C0000ull, kCodeBase = 0x82140000ull,
                     kCodeSize = 0xAC2DF4ull;
  if (uint64_t(address) - kCodeBase >= kCodeSize) return nullptr;
  return *reinterpret_cast<GuestFn*>(base + kImageBase + kImageSize + (uint64_t(address) - kCodeBase) * 2);
}

uint32_t Tick(uint8_t* base) {
  const uint32_t timing = guest::Load32(base, crackdown::Layout().timing_object);
  return guest::Plausible(timing) ? guest::Load32(base, timing + 16) : 0;
}
uint32_t SimTick(uint8_t* base) { return Tick(base); }
}  // namespace

// Stars for the HUD: the local player's rating with each real gang (eGangs 4 Muchachos, 5 Mob, 6 Corporation; gang
// id at +104) as a share of that gang's max, in fifths rounded up, so the first kill lights a star and the fifth star
// lights at max, when the hunt starts. Display only: nothing here feeds back into the game.
namespace crackdown {
uint32_t CoopPlayerCharacter(uint8_t* base, int player);  // crowd_capacity.cpp
void DebugWatchStep(uint8_t* base, uint32_t tick);         // debug_watch.cpp
}  // namespace crackdown

namespace {
constexpr uint32_t kGangId = 104;
std::atomic<uint32_t> g_local_heat{0};  // stars | hunting << 8

int LocalPlayerIndex(uint8_t* base) {
  if (guest::Load32(base, crackdown::Layout().coop_session) == 0) return 0;
  const uint32_t local = crackdown::cheats::LocalPlayerCharacter(base);
  for (int p = 0; p < 2; ++p) {
    if (local && crackdown::CoopPlayerCharacter(base, p) == local) return p;
  }
  return -1;
}

void NoteLocalHeat(uint8_t* base) {
  const int player = LocalPlayerIndex(base);
  const uint32_t manager = guest::Load32(base, kGangManagerGlobal);
  if (player < 0 || !guest::Plausible(manager)) return;
  const uint32_t end = guest::Load32(base, manager + kGangListEnd);
  int stars = 0, agency = 0;
  bool hunting = false, agency_hunting = false;
  uint32_t count = 0;
  for (uint32_t slot = manager + kGangListBegin; slot < end && count < 16; slot += 4, ++count) {
    const uint32_t gang = guest::Load32(base, slot);
    if (!guest::Plausible(gang)) continue;
    const uint32_t id = guest::Load32(base, gang + kGangId);
    if (id == kPeaceKeepers) {
      agency = StarsOf(base, gang, uint32_t(player));
      agency_hunting = guest::Load8(base, gang + kEnforcersActive + uint32_t(player)) != 0;
      continue;
    }
    if (id < 16) {
      static bool wiped_seen[16] = {};
      static bool layout_logged[16] = {};
      if (id >= 4 && id <= 6 && !layout_logged[id]) {
        layout_logged[id] = true;
        const int32_t count = int32_t(guest::Load32(base, gang + kBossCount));
        std::string bosses;
        for (int32_t i = 0; i >= 0 && i < count && i < 16; ++i) {
          const uint32_t boss = guest::Load32(base, gang + kBosses + uint32_t(i) * 4);
          bosses += fmt::format(" {:08X}:{}", boss, GuestReadable(boss + kBossDead) ? int(guest::Load8(base, boss + kBossDead)) : -1);
        }
        REXLOG_INFO("[GANG] gang {} ({}) all-dead flag {}, {} bosses (address:dead){}", id, GangName(base, gang),
                    int(guest::Load8(base, gang + kAllBossesDead)), count, bosses);
      }
      const bool wiped = GangWipedOut(base, gang);
      if (wiped != wiped_seen[id]) {
        wiped_seen[id] = wiped;
        REXLOG_INFO("[GANG] gang {} ({}) {}", id, GangName(base, gang),
                    wiped ? "is taken out: its bosses are dead, so killing its members raises no heat" : "has bosses alive");
      }
    }
    if (id < 4 || id > 6 || GangWipedOut(base, gang)) continue;
    stars = std::max(stars, StarsOf(base, gang, uint32_t(player)));
    hunting = hunting || guest::Load8(base, gang + kEnforcersActive + uint32_t(player)) != 0;
  }
  g_local_heat.store(uint32_t(stars) | (hunting ? 0x100u : 0u) | (uint32_t(agency) << 16) | (agency_hunting ? 0x1000000u : 0u),
                     std::memory_order_relaxed);
}
}  // namespace

namespace crackdown {
GangHeat LocalGangHeat() {
  const uint32_t packed = g_local_heat.load(std::memory_order_relaxed);
  return {int(packed & 0xFF), (packed & 0x100) != 0, int((packed >> 16) & 0xFF), (packed & 0x1000000) != 0};
}
}  // namespace crackdown

namespace {
constexpr uint32_t kStartHunt = 0x82410F20;

uint32_t FindGang(uint8_t* base, uint32_t id) {
  const uint32_t manager = guest::Load32(base, kGangManagerGlobal);
  if (!guest::Plausible(manager)) return 0;
  const uint32_t end = guest::Load32(base, manager + kGangListEnd);
  uint32_t count = 0;
  for (uint32_t slot = manager + kGangListBegin; slot < end && count < 16; slot += 4, ++count) {
    const uint32_t gang = guest::Load32(base, slot);
    if (guest::Plausible(gang) && guest::Load32(base, gang + kGangId) == id) return gang;
  }
  return 0;
}

void CallGuest(PPCContext& ctx, uint8_t* base, uint32_t address, uint32_t r3, uint32_t r4, uint32_t r5, double f1) {
  const GuestFn fn = LookupGuestTu6(base, address);
  if (!fn) return;
  const PPCContext saved = ctx;
  ctx.r1.u64 = (saved.r1.u32 - 0x200) & ~0xFull;
  ctx.r3.u64 = r3;
  ctx.r4.u64 = r4;
  ctx.r5.u64 = r5;
  ctx.f1.f64 = f1;
  ctx.lr = 0;
  fn(ctx, base);
  ctx = saved;
}

// Each step, after the game's own gang update: pay in the civilian spill, then start the Agency's hunt at 3 stars.
void AgencyStep(PPCContext& ctx, uint8_t* base) {
  if (!REXCVAR_GET(crackdown_agency_heat)) return;
  const uint32_t pk = FindGang(base, kPeaceKeepers);
  if (!pk) return;
  const int32_t max = int32_t(guest::Load32(base, pk + kMaxRating));
  if (max <= 0) return;
  const int32_t test_tick = REXCVAR_GET(crackdown_agency_test_heat_tick);
  const bool test = test_tick > 0 && Tick(base) == uint32_t(test_tick);
  for (uint32_t p = 0; p < 2; ++p) {
    const float rating = guest::LoadFloat(base, pk + kRatingBase + p * 4);
    float wanted = rating;
    if (test) wanted = std::max(wanted, float(max) * 0.6f);
    // Through the game's clamped setter (our hook scales the rise by the aggression setting, like a kill).
    if (std::isfinite(rating) && wanted > rating) CallGuest(ctx, base, kSetRating, pk, 0, p, double(wanted));
    if (test) REXLOG_INFO("[AGENCY] test: tick {} player {} Agency heat {:.1f} of {}", test_tick, p + 1,
                          guest::LoadFloat(base, pk + kRatingBase + p * 4), max);
    // Tuning record: every change in a player's blue stars, with the heat behind it.
    static int last_stars[2] = {0, 0};
    static std::atomic<uint32_t> star_logs{0};
    const int stars = StarsOf(base, pk, p);
    if (stars != last_stars[p]) {
      if (star_logs.fetch_add(1, std::memory_order_relaxed) < 300)
        REXLOG_INFO("[AGENCY] tick {}: player {} blue stars {} -> {} (heat {:.2f} of {})", Tick(base), p + 1,
                    last_stars[p], stars, guest::LoadFloat(base, pk + kRatingBase + p * 4), max);
      last_stars[p] = stars;
    }
    const bool active = guest::Load8(base, pk + kEnforcersActive + p) != 0;
    if (!active && StarsOf(base, pk, p) >= kAgencyHuntStars) {
      CallGuest(ctx, base, kStartHunt, pk, p, 1, 0.0);
      static std::atomic<uint32_t> logged{0};
      if (logged.fetch_add(1, std::memory_order_relaxed) < 50)
        REXLOG_INFO("[AGENCY] tick {}: {} stars, the Agency sends Peacekeeper squads after player {}", Tick(base),
                    StarsOf(base, pk, p), p + 1);
    }
  }
}
}  // namespace

void crackdown::hooks::GangUpdate(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  const int32_t test_tick = REXCVAR_GET(crackdown_gang_test_hunt_tick);
  if (test_tick > 0 && Tick(base) == uint32_t(test_tick)) {
    const uint32_t manager = guest::Load32(base, kGangManagerGlobal);
    const GuestFn set_rating = LookupGuestTu6(base, kSetRating);
    if (guest::Plausible(manager) && set_rating) {
      const uint32_t end = guest::Load32(base, manager + kGangListEnd);
      uint32_t gangs = 0;
      for (uint32_t slot = manager + kGangListBegin; slot < end && gangs < 16; slot += 4, ++gangs) {
        const uint32_t gang = guest::Load32(base, slot);
        if (!guest::Plausible(gang)) continue;
        for (uint32_t player = 0; player < 2; ++player) {
          const PPCContext saved = ctx;
          ctx.r1.u64 = (saved.r1.u32 - 0x200) & ~0xFull;
          ctx.r3.u64 = gang;
          ctx.r5.u64 = player;
          ctx.f1.f64 = double(int32_t(guest::Load32(base, gang + kMaxRating)));
          ctx.lr = 0;
          set_rating(ctx, base);
          ctx = saved;
        }
      }
      REXLOG_INFO("[GANG] test: tick {} set {} gangs to max rating", test_tick, gangs);
    }
  }
  original(ctx, base);
  AgencyStep(ctx, base);
  NoteLocalHeat(base);
  crackdown::DebugWatchStep(base, Tick(base));
}

// Enforcer drivers (population roles 4 and 6: the gang's enforcer vehicle tables, spawned by sub_8257D2C8 ->
// sub_8257D1F0) chase the player through this script call (ai r3). Above 100% aggression they drive dirty: the AI's own
// break-traffic-laws flag (+2524, script SetBreakTrafficLaws) is set, and the traffic agent is switched from chasing to
// the game's ram state (eTrafficInternalStates: nStop 5, nChase 6, nRam 4, nFollow 7, nDriveOnRoute 13, nRaceOnRoad
// 11) through the script's own SetTrafficInternalState (sub_82169860). Script calls run inside the simulation step, so
// both co-op copies do it for the same AI on the same step.
REXCVAR_DEFINE_BOOL(crackdown_gang_ram, true, "Crackdown",
                    "Above 100% gang aggression, enforcer drivers break traffic laws and ram instead of chase");

namespace {
constexpr uint32_t kBreakTrafficLaws = 2524;
constexpr uint32_t kTrafficRam = 4;
constexpr uint32_t kSetTrafficState = 0x82169860;

bool EnforcerDriver(uint8_t* base, uint32_t ai) {
  if (!guest::Plausible(ai)) return false;
  const uint32_t role = guest::Load32(base, ai + kAiRole);
  return role == 4 || role == 6;
}
}  // namespace

void crackdown::hooks::DriveChase(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  const uint32_t ai = ctx.r3.u32;
  original(ctx, base);
  // Co-op: a ram can land on one copy and miss on the other (the cars around each copy's camera are not identical), but
  // the resync keeps the players themselves in step: each copy takes its own player's position and orientation from the
  // owner, and neither copy puts the other's player to sleep (coop_resync.cpp). Soak 17 (ramming, before those fixes)
  // needed about 9000 corrections in 5 minutes; soak 25 is the same run with them.
  if (Percent() <= 100 || !REXCVAR_GET(crackdown_gang_ram) || !EnforcerDriver(base, ai)) return;
  guest::Store8(base, ai + kBreakTrafficLaws, 1);
  const GuestFn set_state = LookupGuestTu6(base, kSetTrafficState);
  if (!set_state) return;
  const PPCContext saved = ctx;
  ctx.r1.u64 = (saved.r1.u32 - 0x200) & ~0xFull;
  ctx.r3.u64 = ai;
  ctx.r4.u64 = kTrafficRam;
  ctx.lr = 0;
  set_state(ctx, base);
  ctx = saved;
  static std::atomic<uint32_t> rams{0};
  const uint32_t n = rams.fetch_add(1, std::memory_order_relaxed) + 1;
  if (n <= 10 || n % 100 == 0) {
    REXLOG_INFO("[GANG] enforcer driver 0x{:08X} (role {}) ramming instead of chasing ({} times)", ai,
                guest::Load32(base, ai + kAiRole), n);
  }
}

// ---- Enforcer setup (script calls at load) ---------------------------------------------------------------------
// Logged so the Agency squads can copy a gang's setup. Character types: gang +3936, 32 bytes each, count byte +4704
// (AddEnfCharacterType(gang, type name, name2), handler sub_82411708). Vehicle types: gang +4708, 104 bytes each
// (+0 type, +4.. occupant character-type pointers, count byte +100), count byte +6372 (AddEnfVehicleType(gang, type
// name), sub_82411790; AddEnfVehicleOccupantType(gang, vehicle, character), sub_824117E8). Per level: gang +6376 +
// level * 968, pedestrian squads 40 bytes each (count byte +320) and vehicle squads at +324, 40 bytes each (count byte
// +964), each with a weight (SetupEnforcerPedestrian / SetupEnforcerVehicle(gang, level, index, weight f1),
// sub_82411878 / sub_824119F0). SetEnforcerRatingForLevel is sub_82411248.
namespace {
std::string GuestString(uint8_t* base, uint32_t address) {
  std::string out;
  if (!guest::Plausible(address)) return out;
  for (uint32_t i = 0; i < 64; ++i) {
    const char c = char(guest::Load8(base, address + i));
    if (!c) break;
    out.push_back(c >= 32 && c < 127 ? c : '?');
  }
  return out;
}
uint32_t GangIdOf(uint8_t* base, uint32_t gang) { return guest::Plausible(gang) ? guest::Load32(base, gang + kGangId) : 99; }
std::atomic<uint32_t> g_setup_logged{0};
bool SetupLog() { return g_setup_logged.fetch_add(1, std::memory_order_relaxed) < 600; }
}  // namespace

void crackdown::hooks::GangAddCharacterType(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  if (SetupLog())
    REXLOG_INFO("[GANGSETUP] gang {} AddEnfCharacterType '{}' '{}' (index {})", GangIdOf(base, ctx.r3.u32),
                GuestString(base, ctx.r4.u32), GuestString(base, ctx.r5.u32), guest::Load8(base, ctx.r3.u32 + 4704));
  original(ctx, base);
}
void crackdown::hooks::GangAddVehicleType(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  if (SetupLog())
    REXLOG_INFO("[GANGSETUP] gang {} AddEnfVehicleType '{}' (index {})", GangIdOf(base, ctx.r3.u32),
                GuestString(base, ctx.r4.u32), guest::Load8(base, ctx.r3.u32 + 6372));
  original(ctx, base);
}
void crackdown::hooks::GangAddOccupant(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  if (SetupLog())
    REXLOG_INFO("[GANGSETUP] gang {} AddEnfVehicleOccupantType vehicle {} character {}", GangIdOf(base, ctx.r3.u32),
                ctx.r4.u32 & 0xFF, ctx.r5.u32 & 0xFF);
  original(ctx, base);
}
void crackdown::hooks::GangSetupPedestrian(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  if (SetupLog())
    REXLOG_INFO("[GANGSETUP] gang {} SetupEnforcerPedestrian level {} character {} weight {:.3f}",
                GangIdOf(base, ctx.r3.u32), ctx.r4.u32 & 0xFF, ctx.r5.u32 & 0xFF, ctx.f1.f64);
  original(ctx, base);
}
// OFF by default (crackdown_agency_armor): in play (2026-12-06, 7 min of video) no SUV, military SUV or APC ever
// appeared at 4 or 5 stars, and with the police car's level-5 weight at 0 the 5-star squads sat in parked police cars
// that never drove or got out. Squads ride the script's own police car at every level until it's known why the
// added rides don't spawn.
REXCVAR_DEFINE_BOOL(crackdown_agency_armor, false, "Crackdown",
                    "Testing: Agency squads at 4-5 stars ride SUVs, military SUVs and APCs (broken: they never spawn)");
namespace {
// Agency squads at 4 and 5 stars. The Peacekeepers' script gives them one vehicle, the police car (CIV_003_PoliceCar),
// at every level. Right after it sets up level 5 (its last call), the same script calls add heavier rides the other
// factions' scripts already use, crewed by the L4 and L5 Peacekeepers (character types 4/7 and 5/8):
//   level 4: mostly black SUVs (G3_084_SUV02), the police car's weight cut from 0.8 to 0.25;
//   level 5: armor only: black SUV, military SUV (G2_072_MilitarySUV) and APC (G2_069_APC); the police car's level-5
//   weight (1.0 in the script) is set to 0 (GangSetupVehicle), since he saw only squad cars at 5 stars.
// Runs during the gang setup on both co-op copies alike.
constexpr uint32_t kAddEnfVehicleType = 0x82411790, kAddEnfOccupant = 0x824117E8, kSetupEnforcerVehicle = 0x824119F0;
constexpr uint32_t kVehicleTypes = 4708, kVehicleTypeSize = 104, kVehicleTypeCount = 6372;
struct AgencyRide {
  const char* name;
  float level4, level5;  // squad weights (0 = not at that level)
};
constexpr AgencyRide kAgencyRides[] = {
    {"G3_084_SUV02", 0.6f, 0.4f},
    {"G2_072_MilitarySUV", 0.15f, 0.8f},
    {"G2_069_APC", 0.0f, 0.6f},
};
constexpr uint8_t kAgencyCrew[] = {4, 7, 5, 8};
uint32_t g_ride_names = 0;  // guest copies of the names (the lookup may keep the pointer)

void AddAgencyVehicles(PPCContext& ctx, uint8_t* base, uint32_t gang) {
  if (guest::Load8(base, gang + kVehicleTypeCount) != 1 || guest::Load8(base, gang + 4704) < 10) return;
  if (!g_ride_names) {
    g_ride_names = rex::system::kernel_state()->memory()->SystemHeapAlloc(64 * uint32_t(std::size(kAgencyRides)), 16);
    if (!g_ride_names) return;
    for (size_t i = 0; i < std::size(kAgencyRides); ++i) {
      const char* n = kAgencyRides[i].name;
      for (uint32_t c = 0;; ++c) {
        guest::Store8(base, g_ride_names + uint32_t(i) * 64 + c, uint8_t(n[c]));
        if (!n[c]) break;
      }
    }
  }
  for (size_t i = 0; i < std::size(kAgencyRides); ++i) {
    const uint8_t index = guest::Load8(base, gang + kVehicleTypeCount);
    CallGuest(ctx, base, kAddEnfVehicleType, gang, g_ride_names + uint32_t(i) * 64, 0, 0.0);
    const uint32_t type = guest::Load32(base, gang + kVehicleTypes + index * kVehicleTypeSize);
    if (guest::Load8(base, gang + kVehicleTypeCount) != index + 1 || !guest::Plausible(type)) {
      REXLOG_WARN("[AGENCY] vehicle type '{}' not found; skipped", kAgencyRides[i].name);
      guest::Store8(base, gang + kVehicleTypeCount, index);
      continue;
    }
    for (const uint8_t crew : kAgencyCrew) CallGuest(ctx, base, kAddEnfOccupant, gang, index, crew, 0.0);
    if (kAgencyRides[i].level4 > 0.0f)
      CallGuest(ctx, base, kSetupEnforcerVehicle, gang, 4, index, double(kAgencyRides[i].level4));
    if (kAgencyRides[i].level5 > 0.0f)
      CallGuest(ctx, base, kSetupEnforcerVehicle, gang, 5, index, double(kAgencyRides[i].level5));
    REXLOG_INFO("[AGENCY] Peacekeeper squads get '{}' (vehicle {}, type 0x{:08X})", kAgencyRides[i].name, index, type);
  }
}
}  // namespace

void crackdown::hooks::GangSetupVehicle(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  if (SetupLog())
    REXLOG_INFO("[GANGSETUP] gang {} SetupEnforcerVehicle level {} vehicle {} weight {:.3f}", GangIdOf(base, ctx.r3.u32),
                ctx.r4.u32 & 0xFF, ctx.r5.u32 & 0xFF, ctx.f1.f64);
  const uint32_t gang = ctx.r3.u32;
  const uint32_t level = ctx.r4.u32 & 0xFF;
  const bool armor = REXCVAR_GET(crackdown_agency_heat) && REXCVAR_GET(crackdown_agency_armor);
  // The police car (the script's vehicle 0) at the top levels: rarely at 4 stars, never at 5.
  if (armor && guest::Plausible(gang) && GangIdAt(base, gang) == kPeaceKeepers && (ctx.r5.u32 & 0xFF) == 0 && level >= 4)
    ctx.f1.f64 = level == 4 ? std::min(ctx.f1.f64, 0.25) : 0.0;
  original(ctx, base);
  if (armor && level == 5 && guest::Plausible(gang) && GangIdAt(base, gang) == kPeaceKeepers)
    AddAgencyVehicles(ctx, base, gang);
}

// The HUD components' shared draw (vtable slot 1, sub_82416B48). With the star rows shown, the enforcer rating
// component (HUD_cEnforcerRating, vtable 0x820ADFA0: the two red hunt icons at the top right) isn't drawn; the stars
// say the same thing, red for the gangs and blue for the Agency.
void crackdown::hooks::HudComponentDraw(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  constexpr uint32_t kEnforcerRatingVtable = 0x820ADFA0;
  if (REXCVAR_GET(crackdown_show_gang_stars) && guest::Plausible(ctx.r3.u32) &&
      guest::Load32(base, ctx.r3.u32) == kEnforcerRatingVtable)
    return;
  original(ctx, base);
}
void crackdown::hooks::GangRatingForLevel(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  if (SetupLog())
    REXLOG_INFO("[GANGSETUP] SetEnforcerRatingForLevel r3 0x{:08X} r4 {} r5 {} f1 {:.3f}", ctx.r3.u32, ctx.r4.u32,
                ctx.r5.u32, ctx.f1.f64);
  original(ctx, base);
}

// sub_82577108(gang r3, player r4) -> the level of the squads the gang sends after that player (0-5): the player's
// skill average while the gang hunts them. For the Agency's hunts it is the star count instead.
void crackdown::hooks::GangEnforcerLevel(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  const uint32_t gang = ctx.r3.u32, player = ctx.r4.u32;
  original(ctx, base);
  if (!REXCVAR_GET(crackdown_agency_heat) || player >= 2 || !guest::Plausible(gang) || GangIdAt(base, gang) != kPeaceKeepers)
    return;
  if (guest::Load8(base, gang + kEnforcersActive + player) == 0) return;
  const int stars = StarsOf(base, gang, player);
  if (stars <= 0) return;
  const uint32_t level = uint32_t(std::clamp(stars, 1, 5));
  static uint32_t last[2] = {99, 99};
  static std::atomic<uint32_t> logged{0};
  if (last[player] != level && logged.fetch_add(1, std::memory_order_relaxed) < 40) {
    REXLOG_INFO("[AGENCY] tick {}: Peacekeeper squads for player {} at level {} (game picked {})", Tick(base), player + 1,
                level, ctx.r3.u32);
  }
  last[player] = level;
  ctx.r3.u64 = level;
}

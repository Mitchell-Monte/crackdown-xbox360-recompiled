// Raises the pedestrian pool from 1500 to crackdown_crowd_cap (1500..6000).
//
// The crowd manager is a static object (TU6 M = 0x82EF8010) that holds its pool inline, sized for 1500 members:
//   M+24     member table      1500 x ptr   (all members; active ones packed in front, boundary counter M+9032)
//   M+6024   work list          750 x ptr   (count M+9036; directly follows the table, the table walks end there)
//   M+9056   members           1500 x 352   (index at +342, ends at M+537056 where 200 group records start)
//   M+601184 two-ended list A  1500 x ptr   (bottom count M+601172, top index M+601176 from 1499, count M+601180)
//   M+607196 two-ended list B  1500 x ptr   (bottom M+607184, top index M+607188 from 1499, count M+607192)
// Every other field stays where it is. Those five arrays move into one guest heap block, allocated at the same point
// of the load on both co-op copies, sized for the new cap; the work list follows the table there too, so the old
// "table end == work list base" identity still holds.
//
// The game reaches the arrays only through addresses it builds from the constant M (found with a constant-propagation
// scan of every recompiled function: handoff/tools/crowdscan.js, site list handoff/tools/crowdcap/sites.txt). Codegen
// midasm hooks right after each of those instructions:
//   crackdown_crowd_reloc       maps a register holding an old array address (or array end) to the new block
//   crackdown_crowd_load_t0     redoes `lwz r3,24(r31)` (table[0]) from the new table
//   crackdown_crowd_last_member the pointer to the last member stored at init
//   crackdown_crowd_cap_*       the 1500/1499 limits, the 1500 capacity stores and the memset sizes
// With the cap at 1500 every hook leaves the registers alone and the game runs on its original arrays.
//
// The cap is read once, when the crowd manager is first touched; both co-op copies must use the same value.

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <utility>
#include <atomic>
#include <cstring>
#include <limits>
#include <unordered_set>
#include <vector>
#include <chrono>
#include <cstdint>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <mutex>
#include <vector>

#include <string>

#include <fmt/format.h>
#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ppc.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

#include "cheat_hooks.h"
#include "guest_hooks.h"
#include "guest_layout.h"
#include "guest_memory.h"

REXCVAR_DEFINE_INT32(crackdown_crowd_cap, 1500, "Crackdown",
                     "Pedestrian pool size: 1500 (original) to 6000. Both co-op copies must match.");

namespace crackdown {
bool CoopPlayerPosition(int player, float out[3]);  // checksum_diag.cpp
bool BenchTakeTeleport(float out[3]);              // bench.cpp
uint32_t CrowdTableAddress();
void CrowdFrameBarrier();
void CrowdTrace(const char* what);
float CrowdDeltaScale();
namespace {

constexpr uint32_t kManager = 0x82EF8010;  // TU6
constexpr uint32_t kOriginalCap = 1500;
constexpr uint32_t kMaxCap = 6000;
constexpr uint32_t kMemberSize = 352;

constexpr uint32_t kTable = kManager + 24;
constexpr uint32_t kWorkList = kManager + 6024;
constexpr uint32_t kWorkListEnd = kManager + 9024;
constexpr uint32_t kMembers = kManager + 9056;
constexpr uint32_t kMembersEnd = kManager + 537056;
constexpr uint32_t kListA = kManager + 601184;
constexpr uint32_t kListB = kManager + 607196;
constexpr uint32_t kListBytes = kOriginalCap * 4;
constexpr uint32_t kActiveCount = kManager + 9024;

constexpr uint32_t kBlockSize = 0x280000;

struct Block {
  uint32_t cap = kOriginalCap;
  uint32_t table = 0;
  uint32_t work_list = 0;
  uint32_t members = 0;
  uint32_t list_a = 0;
  uint32_t list_b = 0;
};

std::once_flag g_once;
Block g_block;
bool g_relocated = false;

struct Snapshot {
  uint32_t address;
  std::vector<uint8_t> bytes;
};
std::vector<Snapshot> g_old_regions;
std::atomic<int64_t> g_next_check_ms{0};
std::atomic<uint32_t> g_peak{0};
std::atomic<bool> g_stale_reported{false};

uint8_t* Base() { return rex::system::kernel_state()->memory()->virtual_membase(); }

// The retail co-op checksum (sub_8234EE60) finds the players as load(load(load(0x82E79C44) + 1048/1052) + 484).
constexpr uint32_t kPlayersRoot = 0x82E79C44;
uint32_t PlayerCharacter(uint8_t* base, int player) {
  const uint32_t root = guest::Load32(base, kPlayersRoot);
  if (!guest::Plausible(root)) return 0;
  const uint32_t ctl = guest::Load32(base, root + 1048 + 4 * player);
  if (!guest::Plausible(ctl)) return 0;
  // The checksum's body (controller+484) holds character+32 at +0x124 (found by [CHARSCAN] on both copies).
  const uint32_t body = guest::Load32(base, ctl + 484);
  const uint32_t sub = guest::Plausible(body) ? guest::Load32(base, body + 0x124) : 0;
  return guest::Plausible(sub) ? sub - 32 : 0;
}
// The object the checksum takes each player's position from (its +32 component answers the position).
uint32_t PlayerBody(uint8_t* base, int player) {
  const uint32_t root = guest::Load32(base, kPlayersRoot);
  if (!guest::Plausible(root)) return 0;
  const uint32_t ctl = guest::Load32(base, root + 1048 + 4 * player);
  return guest::Plausible(ctl) ? guest::Load32(base, ctl + 484) : 0;
}
// Positions come from the checksum itself (checksum_diag.cpp), so both copies use the same numbers.
// Player positions as of the crowd's own camera update (latched in CrowdCamera from the same getter the retail
// checksum uses), so the crowd reads the same numbers on both copies whatever thread it runs on.
float g_crowd_pos[2][3];
bool g_crowd_has[2];
bool PlayerPosition(int player, float out[3]) {
  if (!g_crowd_has[player]) return false;
  for (int i = 0; i < 3; ++i) out[i] = g_crowd_pos[player][i];
  return true;
}

int64_t NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// Keeps the new address congruent to the old one modulo 128 so vector and cache-line alignment are unchanged.
uint32_t Place(uint32_t block, uint32_t offset, uint32_t original) { return block + offset + (original & 0x7F); }

void Setup() {
  const uint32_t cap = uint32_t(std::clamp(REXCVAR_GET(crackdown_crowd_cap), int32_t(kOriginalCap), int32_t(kMaxCap)));
  if (cap == kOriginalCap) {
    REXLOG_INFO("[CROWDCAP] pedestrian pool: original 1500");
    return;
  }
  auto* memory = rex::system::kernel_state()->memory();
  // A normal heap allocation. (A fixed address is not safe: BaseHeap::AllocFixed with reserve|commit does not check
  // that the range is free, and at 0x6F000000 it silently overlapped the game's own top-down allocations.) Both co-op
  // copies make this allocation at the same point of the same load, so they normally get the same address; the
  // address is logged so the two logs can be compared.
  const uint32_t block = memory->SystemHeapAlloc(kBlockSize, 0x10000);  // zeroed
  if (block == 0) {
    REXLOG_ERROR("[CROWDCAP] could not allocate the pedestrian pool; staying at 1500");
    return;
  }

  Block b;
  b.cap = cap;
  b.table = Place(block, 0x0, kTable);
  b.work_list = b.table + cap * 4;  // must follow the table directly: table walks stop at the work list base
  b.members = Place(block, 0x10000, kMembers);
  b.list_a = Place(block, 0x240000, kListA);
  b.list_b = Place(block, 0x260000, kListB);
  static_assert(0x10000 + 0x80 + kMaxCap * kMemberSize + kMemberSize < 0x240000);
  static_assert(0x260000 + 0x80 + kMaxCap * 4 < kBlockSize);
  g_block = b;

  for (const auto& [address, size] : {std::pair{kTable, kWorkListEnd - kTable},
                                      std::pair{kMembers, kMembersEnd - kMembers}, std::pair{kListA, kListBytes},
                                      std::pair{kListB, kListBytes}}) {
    const uint8_t* p = Base() + address;
    g_old_regions.push_back({address, std::vector<uint8_t>(p, p + size)});
  }
  g_relocated = true;
  REXLOG_INFO("[CROWDCAP] pedestrian pool raised to {}: table 0x{:08X}, work list 0x{:08X}, members 0x{:08X}, "
              "lists 0x{:08X} 0x{:08X}",
              cap, b.table, b.work_list, b.members, b.list_a, b.list_b);
}

bool Active() {
  std::call_once(g_once, Setup);
  return g_relocated;
}

uint32_t Relocate(uint32_t v) {
  const Block& b = g_block;
  if (v >= kTable && v < kWorkList) return b.table + (v - kTable);
  if (v >= kWorkList && v <= kWorkListEnd) return b.work_list + (v - kWorkList);
  if (v >= kMembers && v < kMembersEnd) return b.members + (v - kMembers);
  // The members' end, and fields of a one-past-the-end member used as loop bounds (end + 152).
  if (v >= kMembersEnd && v < kMembersEnd + kMemberSize) return b.members + b.cap * kMemberSize + (v - kMembersEnd);
  if (v >= kListA && v < kListA + kListBytes) return b.list_a + (v - kListA);
  if (v >= kListB && v < kListB + kListBytes) return b.list_b + (v - kListB);
  return v;
}

// Every few seconds: note the peak member count and check nothing still writes the old arrays.
void Watch() {
  const int64_t now = NowMs();
  int64_t next = g_next_check_ms.load(std::memory_order_relaxed);
  if (now < next || !g_next_check_ms.compare_exchange_strong(next, now + 10000)) {
    return;
  }
  uint8_t* base = Base();
  const uint32_t active = guest::Load32(base, kActiveCount);
  uint32_t peak = g_peak.load();
  if (active > peak) {
    g_peak = active;
    if (active > kOriginalCap && peak <= kOriginalCap) {
      REXLOG_INFO("[CROWDCAP] {} pedestrians active, past the original 1500", active);
    }
  }
  if (g_stale_reported.load()) {
    return;
  }
  for (const Snapshot& s : g_old_regions) {
    const uint8_t* p = base + s.address;
    if (std::memcmp(p, s.bytes.data(), s.bytes.size()) != 0) {
      size_t i = 0;
      while (i < s.bytes.size() && p[i] == s.bytes[i]) ++i;
      REXLOG_WARN("[CROWDCAP] old crowd array written at M+{} (0x{:08X}) - a missed site", s.address + i - kManager,
                  uint32_t(s.address + i));
      g_stale_reported = true;
      return;
    }
  }
}

uint32_t Cap() { return Active() ? g_block.cap : kOriginalCap; }
uint32_t TableNow() { return Active() ? g_block.table : kTable; }

}  // namespace

uint32_t CrowdCapacity() { return Cap(); }
uint32_t CrowdPeak() { return g_peak.load(); }

// Desync diagnostic (crackdown_crowd_cap_debug bit 4): once per co-op simulation tick, log a hash of the crowd state
// in a form both copies' logs can be compared on: counters, the member table order, and the member records in 12
// chunks of cap/12 (each chunk hashed twice: whole 352-byte records, and only the position vector at +112). The
// first tick and chunk that differ between the copies show where the crowd simulations split.
namespace {
uint64_t Fnv(uint64_t h, const uint8_t* p, size_t n) {
  for (size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 0x100000001B3ull;
  return h;
}
uint32_t g_hash_tick = 0;

// Test-only crowd ring (with the tick hash): every tick each member's position (+112, 12 bytes), and every 30th tick
// the whole member array, for the last 1200 ticks. Written to logs/cring_*.bin at the first error 8, so the copies'
// files show which member split first, on which tick, and which of its fields changed first.
constexpr uint32_t kRingTicks = 1200, kRingFullEvery = 30, kRingFulls = kRingTicks / kRingFullEvery;
std::vector<uint8_t> g_ring_pos, g_ring_full;
std::vector<uint32_t> g_ring_pos_tick, g_ring_full_tick;
uint32_t g_ring_cap = 0, g_ring_members = 0;
std::mutex g_ring_mutex;

void CrowdRingCapture(uint32_t tick, const uint8_t* base, uint32_t members, uint32_t cap) {
  std::lock_guard l(g_ring_mutex);
  if (cap != g_ring_cap) {
    g_ring_cap = cap;
    g_ring_pos.assign(size_t(kRingTicks) * cap * 12, 0);
    g_ring_full.assign(size_t(kRingFulls) * cap * kMemberSize, 0);
    g_ring_pos_tick.assign(kRingTicks, 0);
    g_ring_full_tick.assign(kRingFulls, 0);
  }
  g_ring_members = members;
  const uint32_t slot = tick % kRingTicks;
  g_ring_pos_tick[slot] = tick;
  uint8_t* out = g_ring_pos.data() + size_t(slot) * cap * 12;
  for (uint32_t i = 0; i < cap; ++i) std::memcpy(out + i * 12, base + members + i * kMemberSize + 112, 12);
  if (tick % kRingFullEvery == 0) {
    const uint32_t f = (tick / kRingFullEvery) % kRingFulls;
    g_ring_full_tick[f] = tick;
    std::memcpy(g_ring_full.data() + size_t(f) * cap * kMemberSize, base + members, size_t(cap) * kMemberSize);
  }
}
}  // namespace

void DumpCrowdRing() {
  std::lock_guard l(g_ring_mutex);
  if (!g_ring_cap) return;
  if (FILE* f = std::fopen("logs/cring_pos.bin", "wb")) {
    const uint32_t hdr[3] = {kRingTicks, g_ring_cap, 12};
    std::fwrite(hdr, 4, 3, f);
    std::fwrite(g_ring_pos_tick.data(), 4, g_ring_pos_tick.size(), f);
    std::fwrite(g_ring_pos.data(), 1, g_ring_pos.size(), f);
    std::fclose(f);
  }
  if (FILE* f = std::fopen("logs/cring_full.bin", "wb")) {
    const uint32_t hdr[3] = {kRingFulls, g_ring_cap, kMemberSize};
    std::fwrite(hdr, 4, 3, f);
    std::fwrite(g_ring_full_tick.data(), 4, g_ring_full_tick.size(), f);
    std::fwrite(g_ring_full.data(), 1, g_ring_full.size(), f);
    std::fclose(f);
  }
  REXLOG_WARN("[CRING] crowd ring written (cap {}, members at {:08X})", g_ring_cap, g_ring_members);
}

void CrowdTickHash(uint32_t tick) {
  if (tick == g_hash_tick) return;
  g_hash_tick = tick;
  const bool relocated = Active();
  const uint32_t cap = relocated ? g_block.cap : kOriginalCap;
  const uint32_t table = relocated ? g_block.table : kTable;
  const uint32_t members = relocated ? g_block.members : kMembers;
  uint8_t* base = Base();
  const uint32_t active = guest::Load32(base, kActiveCount);
  const uint32_t free_count = guest::Load32(base, kManager + 9028);
  const uint32_t boundary = guest::Load32(base, kManager + 9032);
  const uint32_t work = guest::Load32(base, kManager + 9036);
  const uint64_t seed = 0xCBF29CE484222325ull;
  const uint64_t table_hash = Fnv(seed, base + table, size_t(cap) * 4);
  const uint32_t chunk = (cap + 11) / 12;
  CrowdRingCapture(tick, base, members, cap);
  // Test-only: per-member hashes of chunk 1 around the recurring first divergence (tick ~1389).
  if (tick >= 1360 && tick <= 1400) {
    // Test-only: raw dump of every member record + table each tick around the recurring first divergence.
    if (FILE* f = std::fopen(fmt::format("logs/mdump_{}.bin", tick).c_str(), "wb")) {
      std::fwrite(base + members, 1, size_t(cap) * kMemberSize, f);
      std::fwrite(base + table, 1, size_t(cap) * 4, f);
      std::fwrite(base + 0x8307A920, 1, 0x4000, f);
      std::fclose(f);
    }
  }
  std::string full, pos;
  for (uint32_t c = 0; c < 12; ++c) {
    uint64_t hf = seed, hp = seed;
    for (uint32_t i = c * chunk; i < std::min(cap, (c + 1) * chunk); ++i) {
      const uint8_t* m = base + members + i * kMemberSize;
      hf = Fnv(hf, m, kMemberSize);
      hp = Fnv(hp, m + 112, 12);
    }
    full += fmt::format(" {:08X}", uint32_t(hf ^ (hf >> 32)));
    pos += fmt::format(" {:08X}", uint32_t(hp ^ (hp >> 32)));
  }
  // Crowd camera (culling block 0x8307A920: +8416 camera point) set by sub_8236EF20 from sub_8237A5D0 (mode at
  // M+613432: 1 = one player, 2 = both), and the 200 detailed-member slots (pointers M+1141504, count M+1142304).
  constexpr uint32_t kCull = 0x8307A920;
  const uint64_t slots_hash = Fnv(seed, base + kManager + 1141504, 200 * 4);
  REXLOG_INFO("[CROWDH] {} P{:08X},{:08X},{:08X},{:08X},{:08X},{:08X} r{:04X} g{:08X} a{} f{} b{} w{} t{:08X} m{} c{:08X},{:08X},{:08X} s{} {:08X} |{} |{}", tick,
              std::bit_cast<uint32_t>(g_crowd_pos[0][0]), std::bit_cast<uint32_t>(g_crowd_pos[0][1]), std::bit_cast<uint32_t>(g_crowd_pos[0][2]),
              std::bit_cast<uint32_t>(g_crowd_pos[1][0]), std::bit_cast<uint32_t>(g_crowd_pos[1][1]), std::bit_cast<uint32_t>(g_crowd_pos[1][2]),
              guest::Load32(base, kCull + 8048), guest::Load32(base, 0x82E0E6F8), active, free_count, boundary, work, uint32_t(table_hash ^ (table_hash >> 32)),
              guest::Load32(base, kManager + 613432), guest::Load32(base, kCull + 8416),
              guest::Load32(base, kCull + 8420), guest::Load32(base, kCull + 8424),
              guest::Load32(base, kManager + 1142304), uint32_t(slots_hash ^ (slots_hash >> 32)), pos, full);
  if (tick % 300 == 0) {
    float p1[3] = {}, p2[3] = {};
    PlayerPosition(0, p1);
    PlayerPosition(1, p2);
    REXLOG_INFO("[CROWDP] {} p1 {:.2f},{:.2f},{:.2f} p2 {:.2f},{:.2f},{:.2f}", tick, p1[0], p1[1], p1[2], p2[0], p2[1],
                p2[2]);
  }
  // Every 1500 ticks: write the raw records (members, then table) to logs/crowddump_<tick>.bin so both copies'
  // records can be diffed field by field.
  if (tick % 1500 == 0) {
    const std::string path = fmt::format("logs/crowddump_{}.bin", tick);
    if (FILE* f = std::fopen(path.c_str(), "wb")) {
      std::fwrite(base + members, 1, size_t(cap) * kMemberSize, f);
      std::fwrite(base + table, 1, size_t(cap) * 4, f);
      std::fclose(f);
    }
  }
}

}  // namespace crackdown

using namespace crackdown;

void crackdown_crowd_reloc(PPCRegister& r) {
  if (!Active()) return;
  r.u64 = Relocate(r.u32);
  Watch();
}

void crackdown_crowd_load_t0(PPCRegister& r3) {
  if (!Active()) return;
  r3.u64 = guest::Load32(Base(), g_block.table);
}

void crackdown_crowd_last_member(PPCRegister& r) {
  if (!Active()) return;
  r.u64 = g_block.members + (g_block.cap - 1) * kMemberSize;
}

void crackdown_crowd_cap_cmpw(PPCCRRegister& cr, PPCRegister& r, PPCXERRegister& xer) {
  if (!Active()) return;
  cr.compare<int32_t>(r.s32, int32_t(g_block.cap), xer);
}

void crackdown_crowd_cap_cmplw(PPCCRRegister& cr, PPCRegister& r, PPCXERRegister& xer) {
  if (!Active()) return;
  cr.compare<uint32_t>(r.u32, g_block.cap, xer);
}

void crackdown_crowd_cap_count(PPCRegister& r) {
  if (!Active()) return;
  r.u64 = g_block.cap;
}

void crackdown_crowd_cap_last(PPCRegister& r) {
  if (!Active()) return;
  r.u64 = g_block.cap - 1;
}

void crackdown_crowd_cap_bytes4(PPCRegister& r) {
  if (!Active()) return;
  r.u64 = g_block.cap * 4;
}

void crackdown_crowd_cap_bytes352(PPCRegister& r) {
  if (!Active()) return;
  r.u64 = g_block.cap * kMemberSize;
}

// Debug switches (crackdown_crowd_cap_debug bits): 1 = leave the crowd controllers' 1500 population setting alone,
// 2 = validate the active members every frame and log the first bad one.
REXCVAR_DEFINE_INT32(crackdown_crowd_cap_debug, 0, "Crackdown", "Crowd cap debug bits (testing only)");

void crackdown_crowd_controller_cap(PPCRegister& r) {
  if (!Active() || (REXCVAR_GET(crackdown_crowd_cap_debug) & 1)) return;
  r.u64 = g_block.cap;
}

// Co-op crowd determinism. The crowd culling block (0x8307A920) holds the LOCAL view: sub_8237A5D0 builds it from
// the local player's camera (the P1/P2 data it also keeps, M+613424/613428, are in a fixed order, but the point at
// +8416 is the local camera). Two simulation decisions measure from that point:
//   sub_823650E8 (823652C0): each active pedestrian's distance -> detail level and requests for one of the 200
//                            detailed slots (AI + collision)
//   sub_82366F68:            with all 200 slots taken, steals the slot of the pedestrian farthest from it
// So each copy gives detail/collision to the pedestrians near its own camera; with the pool full (high density)
// the copies differ and a player bumping into a pedestrian that is solid on only one copy desyncs the session.
// Verified 2026-12-02 with [CROWDH]: identical crowd, crowd camera point different on each copy every tick.
// Fix, while a co-op session is live: both decisions measure from the nearer of the two players instead (the same
// on both copies). Also the stock steal starts its "farthest" index from uninitialised stack (lwz r7,-32(r1)); it
// is set to 0 so a slot is always stolen deterministically and in range.
REXCVAR_DEFINE_INT32(crackdown_crowd_box_side, 40, "Crackdown", "Co-op crowd box: half width (m)").range(5, 200);
REXCVAR_DEFINE_INT32(crackdown_crowd_box_up, 40, "Crackdown", "Co-op crowd box: half height (m)").range(5, 200);
REXCVAR_DEFINE_INT32(crackdown_crowd_box_behind, 15, "Crackdown", "Co-op crowd box: metres behind the player").range(0, 200);
REXCVAR_DEFINE_INT32(crackdown_crowd_box_ahead, 60, "Crackdown", "Co-op crowd box: metres ahead of the player").range(5, 400);
REXCVAR_DEFINE_INT32(crackdown_crowd_cam_sx, 80, "Crackdown", "Co-op synced crowd camera: horizontal scale x100 (game uses 144; smaller = wider)").range(20, 300);
REXCVAR_DEFINE_INT32(crackdown_crowd_cam_sy, 80, "Crackdown", "Co-op synced crowd camera: vertical scale x100 (game uses 256; smaller = taller)").range(20, 400);
REXCVAR_DEFINE_BOOL(crackdown_crowd_box_restore, true, "Crackdown", "Co-op: crowd job (detail selection) uses the synced camera; draw stages get the real one");
REXCVAR_DEFINE_BOOL(crackdown_crowd_coop_box, false, "Crackdown",
                    "Co-op: replace the crowd's camera boxes with one built from synced data (experimental; visible "
                    "pedestrian-shadow artefacts on the horizon)");
REXCVAR_DEFINE_BOOL(crackdown_crowd_coop_sync, true, "Crackdown",
                    "Co-op: crowd detail ranked from the players, not each copy's camera (keeps the crowd in sync)");

namespace {
bool CoopSync() {
  return REXCVAR_GET(crackdown_crowd_coop_sync) && guest::Load32(Base(), Layout().coop_session) != 0;
}

// Guest vectors sit byte-reversed in the host register: x = f32[3], y = f32[2], z = f32[1].
void SetNearestPlayer(PPCVRegister& point, const PPCVRegister& from) {
  float p1[3], p2[3];
  const bool h1 = PlayerPosition(0, p1), h2 = PlayerPosition(1, p2);
  if (!h1 && !h2) return;
  auto d2 = [&](const float p[3]) {
    const float dx = from.f32[3] - p[0], dy = from.f32[2] - p[1], dz = from.f32[1] - p[2];
    return dx * dx + dy * dy + dz * dz;
  };
  const float* p = !h2 ? p1 : !h1 ? p2 : (d2(p1) <= d2(p2) ? p1 : p2);
  point.f32[3] = p[0];
  point.f32[2] = p[1];
  point.f32[1] = p[2];
}
}  // namespace

REXCVAR_DEFINE_BOOL(crackdown_coop_godmode, false, "Crackdown",
                    "Testing: in co-op neither player takes damage (must be set on both copies)");

namespace crackdown {
// Both co-op players (the two characters the crowd tracks) on both copies.
bool CoopGodmode(uint8_t* base, uint32_t character) {
  if (!REXCVAR_GET(crackdown_coop_godmode) || character == 0 || guest::Load32(base, Layout().coop_session) == 0) {
    return false;
  }
  const uint32_t p1 = PlayerCharacter(base, 0), p2 = PlayerCharacter(base, 1);
  const uint32_t local = cheats::LocalPlayerCharacter(base);
  const uint32_t b1 = PlayerBody(base, 0), b2 = PlayerBody(base, 1);
  const bool hit = (p1 && character == p1) || (p2 && character == p2) || character == b1 || character == b2;
  static std::atomic<int> logged{0};
  static std::atomic<uint32_t> last{0};
  if (last.exchange(character) != character && logged.fetch_add(1) < 40) {
    REXLOG_INFO("[GODMODE] damage 0x{:08X} p1 0x{:08X} p2 0x{:08X} b1 0x{:08X} b2 0x{:08X} local 0x{:08X} hit {}", character, p1, p2, b1, b2, local,
                hit);
  }
  return hit;
}
}  // namespace crackdown

// After `lvx128 v1,r0,r11` (pedestrian position) at 823652C8; v0 holds the crowd camera point.
void crackdown_crowd_rank_point(PPCVRegister& v0, PPCVRegister& v1) {
  if (CoopSync()) SetNearestPlayer(v0, v1);
}

// After `lvx128 v0,r0,r8` (slot owner position) at 82366FA8; v13 holds the crowd camera point.
void crackdown_crowd_steal_point(PPCVRegister& v0, PPCVRegister& v13) {
  if (CoopSync()) SetNearestPlayer(v13, v0);
}

namespace {
size_t CutHeldNow();
}  // namespace

// After `lwz r7,-32(r1)` at 82366F6C: the steal's fallback index.
void crackdown_crowd_steal_index(PPCRegister& r7) {
  if (CoopSync() || r7.u32 >= 200) r7.u64 = 0;
  // Diagnostics for "civilians stutter, then sprint" at max crowd: a pedestrian that loses its detailed slot (AI +
  // collision) stands in crowd mode until it wins one back, then runs its AI again. Count the steals per second; a
  // high rate means the 200 slots thrash between the pedestrians around the camera.
  static uint32_t steals = 0, logs = 0;
  static auto since = std::chrono::steady_clock::now();
  ++steals;
  static size_t held_at_steal = 0;
  held_at_steal = CutHeldNow();
  const auto now = std::chrono::steady_clock::now();
  if (now - since >= std::chrono::seconds(1)) {
    if (logs < 3000) {
      ++logs;
      REXLOG_INFO("[CROWDSTEAL] {} detailed-slot steals in the last {:.1f} s (closer-only had handed out {} this pass)", steals,
                  std::chrono::duration<double>(now - since).count(), held_at_steal);
    }
    steals = 0;
    since = now;
  }
}

// ---- More detailed slots ----
// Each pass the crowd walk hands its visible near pedestrians a detailed slot: one of 200 records of 2640 bytes at
// M+0x95C80 (55 bone matrices, rebuilt every frame from scratch), with its owner in M+0x116B00[] and the count handed out
// in M+0x116E20 (reset each pass). Only two functions touch that pool: the walk (sub_823650E8, both its solo and co-op
// loops) and the steal it calls once all 200 are out (sub_82366F68). With crackdown_crowd_slots above 200 the walk's
// "take a slot" step is done here instead, from a bigger pool in the guest heap; the steal (same rule as the stock one)
// only runs once that pool is out too. The member keeps a plain pointer to its record, so nothing else changes.
// Both co-op copies must use the same value.
REXCVAR_DEFINE_INT32(crackdown_crowd_slots, 400, "Crackdown",
                     "Crowd: detailed pedestrian slots (game: 200; must match on both co-op copies)").range(200, 1000);

namespace {
constexpr uint32_t kSlotCount = kManager + 0x116E20;
constexpr uint32_t kSlotOwners = kManager + 0x116B00;
constexpr uint32_t kSlotRecords = kManager + 0x95C80;
constexpr uint32_t kSlotSize = 2640;
constexpr uint32_t kOriginalSlots = 200;
constexpr uint32_t kCrowdCameraPoint = 0x8307CA00;  // the steal's v13 (lis -31992, addi -22240, +8416)
constexpr uint32_t kStealLimits = 0x820718E8;       // f12 = +0 (take at once), f13 start = +3316

struct SlotPool {
  uint32_t n = kOriginalSlots;
  uint32_t owners = 0, records = 0;
  uint64_t takes = 0, steals = 0;
  int logs = 0;
};
std::once_flag g_slots_once;
SlotPool g_slots;

void SetupSlots() {
  const uint32_t n = uint32_t(std::clamp(REXCVAR_GET(crackdown_crowd_slots), 200, 1000));
  if (n == kOriginalSlots) {
    REXLOG_INFO("[CROWDSLOTS] detailed slots: original 200");
    return;
  }
  auto* memory = rex::system::kernel_state()->memory();
  const uint32_t bytes = 0x1000 + n * 4 + 0x100 + n * kSlotSize;
  const uint32_t block = memory->SystemHeapAlloc(bytes, 0x10000);  // zeroed
  if (block == 0) {
    REXLOG_ERROR("[CROWDSLOTS] could not allocate {} detailed slots; staying at 200", n);
    return;
  }
  SlotPool p;
  p.n = n;
  p.owners = Place(block, 0x0, kSlotOwners);
  p.records = Place(block, (0x1000 + n * 4 + 0x7F) & ~0x7Fu, kSlotRecords);
  // The records are rebuilt every time they are handed out; start each from a copy of a stock one all the same.
  uint8_t* base = Base();
  for (uint32_t i = 0; i < n; ++i) {
    std::memcpy(base + p.records + i * kSlotSize, base + kSlotRecords + (i % kOriginalSlots) * kSlotSize, kSlotSize);
  }
  std::memcpy(base + p.owners, base + kSlotOwners, kOriginalSlots * 4);
  g_slots = p;
  REXLOG_INFO("[CROWDSLOTS] detailed slots raised to {}: owners 0x{:08X}, records 0x{:08X}", n, p.owners, p.records);
}

uint32_t Slots() {
  std::call_once(g_slots_once, SetupSlots);
  return g_slots.n;
}

// The stock steal: the first owner farther than the limit at +0, else the farthest owner beyond the start distance at
// +3316, else slot 0 (its uninitialised fallback, which crackdown_crowd_steal_index pins to 0).
uint32_t StealSlot(uint8_t* base) {
  const SlotPool& p = g_slots;
  float cam[3];
  for (int i = 0; i < 3; ++i) cam[i] = guest::LoadFloat(base, kCrowdCameraPoint + 4 * i);
  const float take = guest::LoadFloat(base, kStealLimits);
  float farthest = guest::LoadFloat(base, kStealLimits + 3316);
  uint32_t pick = 0;
  const bool coop = CoopSync();
  for (uint32_t i = 0; i < p.n; ++i) {
    const uint32_t owner = guest::Load32(base, p.owners + 4 * i);
    if (!guest::Plausible(owner)) continue;
    float pos[3], from[3] = {cam[0], cam[1], cam[2]};
    for (int k = 0; k < 3; ++k) pos[k] = guest::LoadFloat(base, owner + 112 + 4 * k);
    if (coop) {
      float p1[3], p2[3];
      const bool h1 = PlayerPosition(0, p1), h2 = PlayerPosition(1, p2);
      auto d2 = [&](const float q[3]) {
        return (pos[0] - q[0]) * (pos[0] - q[0]) + (pos[1] - q[1]) * (pos[1] - q[1]) + (pos[2] - q[2]) * (pos[2] - q[2]);
      };
      if (h1 || h2) {
        const float* q = !h2 ? p1 : !h1 ? p2 : (d2(p1) <= d2(p2) ? p1 : p2);
        for (int k = 0; k < 3; ++k) from[k] = q[k];
      }
    }
    const float d = (pos[0] - from[0]) * (pos[0] - from[0]) + (pos[1] - from[1]) * (pos[1] - from[1]) +
                    (pos[2] - from[2]) * (pos[2] - from[2]);
    if (d > take) return i;
    if (d > farthest) {
      farthest = d;
      pick = i;
    }
  }
  return pick;
}
}  // namespace

// Before `lis r11,17` at 823654D8 (solo) / 82365920 (co-op): the walk is about to give member r30 a detailed slot.
// Returns true with r11 = the record (the walk then jumps to where it stores r11 into the member).
bool crackdown_crowd_slot_take(PPCRegister& r11, PPCRegister& r30) {
  if (Slots() == kOriginalSlots) return false;
  SlotPool& p = g_slots;
  uint8_t* base = Base();
  const uint32_t count = guest::Load32(base, kSlotCount);
  uint32_t index;
  if (count < p.n) {
    index = count;
    guest::Store32(base, kSlotCount, count + 1);
  } else {
    index = StealSlot(base);
    ++p.steals;
  }
  ++p.takes;
  guest::Store32(base, p.owners + 4 * index, r30.u32);
  r11.u64 = p.records + index * kSlotSize;
  return true;
}

// ---- Closer-only detailed slots ----
// The stock update hands its 200 detailed slots (AI + collision) out in walk order and, once they are gone, steals
// one for every further visible pedestrian. With a big crowd around the camera that re-deals the slots every frame
// (thousands of steals a second, two pedestrians sharing one slot): crowds stutter, then sprint. Instead only the
// pedestrians nearest the crowd camera ask for a slot; the rest take the stock far (crowd-mode) path, exactly like
// pedestrians past the detail range. The cut is the budget-th nearest visible candidate of the previous pass, and a
// pedestrian that had a slot last pass ranks a little nearer so the ones on the edge do not flip every frame.
REXCVAR_DEFINE_BOOL(crackdown_crowd_closer_only, true, "Crackdown",
                    "Crowd: only the nearest pedestrians get detailed (AI) slots, so the slots stop being re-dealt "
                    "every frame");
REXCVAR_DEFINE_INT32(crackdown_crowd_detail_budget, 0, "Crackdown",
                     "Crowd: detailed slots the closer-only rule aims to use (0 = all but 15)").range(0, 1000);

namespace {
struct CutState {
  std::vector<float> ranks;                 // this pass: ranked distance of every visible near candidate
  std::unordered_set<uint32_t> held, hold;  // pedestrians with a slot last pass / this pass
  float cut = std::numeric_limits<float>::infinity();
  uint32_t member = 0;
  float rank = 0;
  bool native_far = false, far = false;
  uint64_t passes = 0, forced = 0, capped = 0;
  size_t most = 0, over = 0;  // busiest pass in the log window, passes with more candidates than slots
  std::chrono::steady_clock::time_point since = std::chrono::steady_clock::now();
  int logs = 0;
};
CutState g_cut;
size_t CutHeldNow() { return g_cut.hold.size(); }

float BitsToFloat(uint32_t bits) {
  float f;
  std::memcpy(&f, &bits, 4);
  return f;
}

// Start of a pass over the active members: last pass's candidates set this pass's cut.
void CutNewPass() {
  CutState& s = g_cut;
  const size_t slots = Slots();
  const int32_t want = REXCVAR_GET(crackdown_crowd_detail_budget);
  const size_t budget = std::clamp<size_t>(want > 0 ? size_t(want) : slots - 15, 1, slots);
  // Passes alternate between busy ones and ones where hardly anyone is visible, so a quiet pass only loosens the cut
  // a little (2% of the squared distance per pass) instead of lifting it.
  if (!REXCVAR_GET(crackdown_crowd_closer_only)) {
    s.cut = std::numeric_limits<float>::infinity();
  } else if (s.ranks.size() > budget) {
    std::nth_element(s.ranks.begin(), s.ranks.begin() + (budget - 1), s.ranks.end());
    s.cut = s.ranks[budget - 1];
  } else if (s.cut < 1e30f) {
    s.cut *= 1.02f;
  } else {
    s.cut = std::numeric_limits<float>::infinity();
  }
  ++s.passes;
  s.most = std::max(s.most, s.ranks.size());
  if (s.ranks.size() > slots) ++s.over;
  const auto now = std::chrono::steady_clock::now();
  if (now - s.since >= std::chrono::seconds(5)) {
    if (s.logs < 1000) {
      ++s.logs;
      REXLOG_INFO("[CROWDCUT] {} passes: last pass {} visible near candidates, {} held slots, cut {}, sent to crowd "
                  "mode {}/pass ({} by the cap); busiest pass {}, {} passes over {} slots; {} slot takes, {} steals",
                  s.passes, s.ranks.size(), s.hold.size(), s.cut, s.forced / std::max<uint64_t>(1, s.passes), s.capped,
                  s.most, s.over, slots, g_slots.takes, g_slots.steals);
      g_slots.takes = 0;
      g_slots.steals = 0;
    }
    s.passes = 0;
    s.forced = 0;
    s.capped = 0;
    s.most = 0;
    s.over = 0;
    s.since = now;
  }
  s.ranks.clear();
  s.held.swap(s.hold);
  s.hold.clear();
  s.member = 0;
}

// The detail test: `dist` is the scaled squared distance bits the stock code compares with `limit`.
void CutDistance(PPCRegister& dist, uint32_t limit, uint32_t member) {
  CutState& s = g_cut;
  s.member = member;
  s.native_far = static_cast<int32_t>(dist.u32) > static_cast<int32_t>(limit);
  s.rank = BitsToFloat(dist.u32) * (s.held.count(member) ? 0.7f : 1.0f);
  s.far = s.native_far;
  if (s.native_far || !REXCVAR_GET(crackdown_crowd_closer_only)) return;
  // Past the cut, or (backstop) this pass has already handed out nearly every slot: a steal would follow.
  const bool full = s.hold.size() + 2 >= Slots();
  if (s.rank > s.cut || full) {
    dist.u64 = 0x7F7FFFFF;  // FLT_MAX bits: past any limit, so the stock far path is taken
    s.far = true;
    ++s.forced;
    if (full) ++s.capped;
  }
}

// The visibility test after it (`value` > 0 = visible): visible near candidates are ranked for the next pass.
void CutVisible(uint32_t value) {
  CutState& s = g_cut;
  if (s.member == 0 || static_cast<int32_t>(value) <= 0) return;
  if (!s.native_far) s.ranks.push_back(s.rank);
  if (!s.far) s.hold.insert(s.member);
  s.member = 0;
}
}  // namespace

// Solo walk, after `lwz r10,80(r1)` at 82365344 (r10 vs r16 picks far/near; r30 = member).
void crackdown_crowd_cut_solo(PPCRegister& r10, PPCRegister& r16, PPCRegister& r30) {
  CutDistance(r10, r16.u32, r30.u32);
}
// Co-op walk, after `lwz r11,80(r1)` at 823656AC (r11 vs r16).
void crackdown_crowd_cut_coop(PPCRegister& r11, PPCRegister& r16, PPCRegister& r30) {
  CutDistance(r11, r16.u32, r30.u32);
}
// After the visibility test's `lwz r11,80(r1)` at 82365378 (solo) and 823657A8 (co-op).
void crackdown_crowd_cut_visible(PPCRegister& r11) { CutVisible(r11.u32); }

namespace {
std::atomic<int> g_check_reports{0};
uint64_t g_check_frames = 0;
}  // namespace

// At the start of the crowd update's walk over the active members: map the table address, then (debug bit 2)
// check every active member looks like a member (inside the block, on a member boundary, flags sane).
void crackdown_crowd_reloc_check(PPCRegister& r) {
  CutNewPass();
  if (!Active()) return;
  r.u64 = Relocate(r.u32);
  Watch();
  if (!(REXCVAR_GET(crackdown_crowd_cap_debug) & 2) || g_check_reports.load() >= 5) return;
  uint8_t* base = Base();
  const Block& b = g_block;
  const uint32_t active = guest::Load32(base, kActiveCount);
  const uint32_t boundary = guest::Load32(base, kManager + 9032);
  const uint32_t free_count = guest::Load32(base, kManager + 9028);
  ++g_check_frames;
  if (g_check_frames % 300 == 1) {
    REXLOG_INFO("[CROWDCAP] check frame {}: active {} boundary {} free {}", g_check_frames, active, boundary,
                free_count);
  }
  for (uint32_t i = 0; i < active && i < b.cap; ++i) {
    const uint32_t m = guest::Load32(base, b.table + i * 4);
    const uint32_t rel = m - b.members;
    const bool in_block = m >= b.members && rel < b.cap * kMemberSize && rel % kMemberSize == 0;
    const uint32_t flag332 = in_block ? guest::Load32(base, m + 332) : 0;
    const uint32_t slot = in_block ? (guest::Load8(base, m + 338) << 8 | guest::Load8(base, m + 339)) : 0;
    const uint32_t index = in_block ? (guest::Load8(base, m + 342) << 8 | guest::Load8(base, m + 343)) : 0;
    if (!in_block || flag332 > 1 || slot != i || index != rel / kMemberSize) {
      REXLOG_WARN("[CROWDCAP] bad active member at table[{}] = 0x{:08X} (member {}, in block {}): +332 {:08X} slot {} "
                  "index {}; active {} boundary {} free {} frame {}",
                  i, m, in_block ? rel / kMemberSize : 0, in_block, flag332, slot, index, active, boundary,
                  free_count, g_check_frames);
      ++g_check_reports;
      if (g_check_reports.load() >= 5) return;
    }
  }
}

// ---- Test-only co-op teleport --------------------------------------------------------------------------------------
// Moves both co-op players to crackdown_coop_teleport ("x,y,z") inside the retail co-op checksum (sub_8234EE60), which
// runs at the same point of the same simulation step on both copies, so both copies move both players on the same tick.
// It goes through the character's own SetPosition virtual (vtable +168, as the TeleportToNamedLocation script command,
// sub_8216A490). First at tick crackdown_coop_teleport_tick, then every crackdown_coop_teleport_every ticks (0 = once).
REXCVAR_DEFINE_INT32(crackdown_coop_pull_count, 0, "Crackdown", "Testing: pedestrians pulled to the co-op players");
REXCVAR_DEFINE_INT32(crackdown_coop_pull_tick, 900, "Crackdown", "Testing: first crowd pull tick");
REXCVAR_DEFINE_INT32(crackdown_coop_pull_every, 150, "Crackdown", "Testing: crowd pull repeat ticks");
REXCVAR_DEFINE_STRING(crackdown_coop_teleport, "", "Crackdown", "Testing: co-op teleport target x,y,z (both copies)");
REXCVAR_DEFINE_INT32(crackdown_coop_teleport_tick, 1800, "Crackdown", "Testing: first co-op teleport tick");
REXCVAR_DEFINE_INT32(crackdown_coop_teleport_every, 9000, "Crackdown", "Testing: co-op teleport repeat ticks (0 once)");
REXCVAR_DEFINE_STRING(crackdown_solo_teleport, "", "Crackdown", "Testing: solo teleport target x,y,z (at the co-op teleport ticks)");

namespace {
namespace guest = crackdown::guest;
using GuestFn = void (*)(PPCContext&, uint8_t*);
// TU6 image layout (generated/tu6/crackdown_pch.h): the host function table follows the image.
constexpr uint64_t kImageBase = 0x82000000ull, kImageSize = 0x16C0000ull, kCodeBase = 0x82140000ull,
                   kCodeSize = 0xAC2DF4ull;
GuestFn LookupGuest(uint8_t* base, uint32_t address) {
  if (uint64_t(address) - kCodeBase >= kCodeSize) return nullptr;
  return *reinterpret_cast<GuestFn*>(base + kImageBase + kImageSize + (uint64_t(address) - kCodeBase) * 2);
}

void SetCharacterPosition(PPCContext& ctx, uint8_t* base, uint32_t character, const float pos[3], bool log = true) {
  const uint32_t vtable = guest::Load32(base, character);
  if (!guest::Plausible(vtable)) return;
  const uint32_t target = guest::Load32(base, vtable + 168);
  GuestFn fn = LookupGuest(base, target);
  if (log) REXLOG_INFO("[TELEPORT] character 0x{:08X} vtable 0x{:08X} SetPosition 0x{:08X} -> {:.1f},{:.1f},{:.1f}{}", character,
              vtable, target, pos[0], pos[1], pos[2], fn ? "" : " (no host function, skipped)");
  if (!fn) return;
  const PPCContext saved = ctx;
  ctx.r1.u64 = (saved.r1.u32 - 0x200) & ~0xFull;
  const uint32_t vec = ctx.r1.u32 + 0x100;
  for (int i = 0; i < 3; ++i) guest::StoreFloat(base, vec + 4 * i, pos[i]);
  guest::StoreFloat(base, vec + 12, 1.0f);
  ctx.r3.u64 = character;
  ctx.r4.u64 = vec;
  ctx.lr = 0;
  fn(ctx, base);
  ctx = saved;
}

// Test-only: every crackdown_coop_pull_every ticks from crackdown_coop_pull_tick, move crackdown_coop_pull_count
// active pedestrians into rings around the two players. Runs in the retail checksum step with the checksum's own
// player positions, so both copies move the same pedestrians to the same spots on the same tick.
uint32_t g_watch = 0;
int64_t g_watch_tick = 0;
// Test-only: dump a crowd member record as floats (and hex) to find every copy of its position.
void DumpMember(uint8_t* base, uint32_t m, const char* when) {
  if (!guest::Plausible(m)) return;
  std::string line;
  for (uint32_t o = 0; o < 352; o += 4) {
    const uint32_t w = guest::Load32(base, m + o);
    float f;
    std::memcpy(&f, &w, 4);
    char buf[48];
    std::snprintf(buf, sizeof(buf), " %u:%08X(%.2f)", o, w, std::isfinite(f) && std::fabs(f) < 1e6f ? f : 0.0f);
    line += buf;
  }
  REXLOG_INFO("[PEDDUMP] {} {:08X}{}", when, m, line);
}

void WatchPulled(uint8_t* base, int64_t tick) {
  if (g_watch == 0) return;
  const int64_t d = tick - g_watch_tick;
  if (d == 1) DumpMember(base, g_watch, "after1");
  if (d == 15) DumpMember(base, g_watch, "after15");
  if (d == 60) DumpMember(base, g_watch, "after60");
}

void PullCrowd(uint8_t* base, int64_t tick) {
  WatchPulled(base, tick);
  const int64_t first = REXCVAR_GET(crackdown_coop_pull_tick), every = REXCVAR_GET(crackdown_coop_pull_every);
  const int count = REXCVAR_GET(crackdown_coop_pull_count);
  if (count <= 0 || every <= 0 || tick < first || (tick - first) % every != 0) return;
  float pos[2][3];
  const bool has[2] = {crackdown::CoopPlayerPosition(0, pos[0]), crackdown::CoopPlayerPosition(1, pos[1])};
  if (!has[0] && !has[1]) return;
  const uint32_t table = crackdown::CrowdTableAddress();
  const uint32_t active = guest::Load32(base, 0x82EF8010 + 9032);
  if (!table || active == 0) return;
  const uint32_t n = std::min<uint32_t>(uint32_t(count), active);
  const uint32_t start = uint32_t((tick - first) / every * 97) % active;
  uint32_t moved = 0;
  if (g_watch == 0) {
    g_watch = guest::Load32(base, table + 4 * start);
    g_watch_tick = tick;
    DumpMember(base, g_watch, "before");
  }
  for (uint32_t k = 0; k < n; ++k) {
    const uint32_t i = (start + k) % active;
    const uint32_t m = guest::Load32(base, table + 4 * i);
    if (!guest::Plausible(m)) continue;
    const int player = has[k & 1] ? int(k & 1) : int(!(k & 1));
    const float angle = 2.39996f * float(k), radius = 3.0f + float(k % 17) * 1.5f;
    // Move the matrix translation +48 (feet: centre minus this ped's height offset), the centre +112 and the walk target
    // +64 (else the ped walks back toward its old target through the geometry). Never +128: it is the position the ped
    // is filed under in the crowd grid, and sub_8236A700 moves it between cells by comparing +112 with +128; writing it
    // leaves the ped in its old cell and corrupts the lists (null write in sub_82366E48).
    const float feet = guest::LoadFloat(base, m + 116) - guest::LoadFloat(base, m + 52);
    const float x = pos[player][0] + radius * std::cos(angle), y = pos[player][1] + 1.5f /* drop in from 5 ft up */, z = pos[player][2] + radius * std::sin(angle);
    const float tx = pos[player][0] - radius * std::cos(angle), tz = pos[player][2] - radius * std::sin(angle);
    guest::StoreFloat(base, m + 48, x);
    guest::StoreFloat(base, m + 52, y - (std::isfinite(feet) && std::fabs(feet) < 3.0f ? feet : 0.88f));
    guest::StoreFloat(base, m + 56, z);
    guest::StoreFloat(base, m + 112, x);
    guest::StoreFloat(base, m + 116, y);
    guest::StoreFloat(base, m + 120, z);
    guest::StoreFloat(base, m + 64, tx);
    guest::StoreFloat(base, m + 68, y);
    guest::StoreFloat(base, m + 72, tz);
    ++moved;
  }
  REXLOG_INFO("[PULL] tick {}: moved {} of {} active pedestrians around the players", tick, moved, active);
}

bool ParseTarget(float out[3]) {
  const std::string s = REXCVAR_GET(crackdown_coop_teleport);
  return !s.empty() && std::sscanf(s.c_str(), "%f,%f,%f", &out[0], &out[1], &out[2]) == 3;
}
}  // namespace

// Co-op crowd lockstep. The crowd update sub_8236DE80 hangs off the frame loop (sub_82378DA0, and sub_823F35E8) and
// runs on the first frame after the sim bumps its counter (M+600824 vs M+600828), so each copy's crowd reads the
// world at a different point of the sim and sometimes runs twice in one tick and skips the next (seen with
// [CROWDRUN]); the crowd drifts and a pedestrian bumps a player differently -> error 8. In co-op the frame-loop calls
// are dropped and the update runs from the sim tick instead, once per tick at the same point on both copies.
uint32_t g_crowd_caller = 0;
void crackdown::hooks::CrowdUpdate(PPCContext& ctx, uint8_t* base, crackdown::hooks::GuestFunction original) {
  g_crowd_caller = uint32_t(ctx.lr);
  original(ctx, base);
  g_crowd_caller = 0;
}

// Co-op crowd lockstep. The frame's world update sub_82378DA0 (which runs the crowd update sub_8236DE80 and its jobs)
// runs once per rendered frame, but in co-op a frame can render without a sim step while the remote input is late
// (sub_824BCB20 returns 0; the input is received on this same thread, so waiting does not help) and the next frame
// then steps twice. So the crowd got an extra update on one copy and a missing one later ([CROWDRUN]) -> drift ->
// a pedestrian bumps a player differently -> error 8. In co-op run the world update once per sim tick instead:
// skipped on a frame with no new tick, repeated on a frame that stepped twice.
// Co-op crowd barrier. Every crowd update comes from sub_823F35E8 (return 823F3910) on the crowd's own thread, kicked
// once per frame; it read the sim tick and the world while the main thread was already stepping the next tick, so it
// saw a tick twice or skipped one at different points on each copy ([CROWDRUN], [WORLDSYNC] x0/x2) -> drift -> error
// 8. At the start of each co-op frame the main thread waits (up to 100 ms) for the crowd job the last frame kicked,
// so the crowd never runs while the sim steps. Skipping the job instead crashes its worker stages (sub_8236E760).
std::mutex g_crowd_mutex;
std::condition_variable g_crowd_cv;
bool g_crowd_busy = false;
uint64_t g_crowd_runs = 0, g_crowd_seen = 0;
uint32_t g_crowd_timeouts = 0;

void crackdown::hooks::WorldFrame(PPCContext& ctx, uint8_t* base, GuestFunction original) { original(ctx, base); }

// The crowd job runs once per rendered frame, but the lockstep tick does not advance on a frame whose remote input is
// late and advances two on the next ([CROWDRUN]: the job saw a tick twice or skipped one, at different frames on each
// copy) -> crowd drift -> error 8. Step the crowd by ticks instead: on a frame whose tick did not advance the job still
// runs (skipping it crashes its worker stages, sub_8236E760) but with a zero frame delta, and a frame that advanced
// two ticks runs it twice.
thread_local float t_crowd_delta_scale = 1.0f;
int64_t g_crowd_job_tick = -1;
uint32_t g_crowd_job_logged = 0;

float crackdown::CrowdDeltaScale() { return t_crowd_delta_scale; }

void crackdown::hooks::SimWorldFrame(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  crackdown::CrowdTrace("crowd+");
  const uint32_t timing = guest::Load32(base, Layout().timing_object);
  int64_t runs = 1;
  float scale = 1.0f;
  if (CoopSync() && guest::Plausible(timing)) {
    const int64_t tick = guest::Load32(base, timing + 16);
    const int64_t advanced = g_crowd_job_tick < 0 ? 1 : tick - g_crowd_job_tick;
    g_crowd_job_tick = tick;
    if (advanced == 0) {
      scale = 0.0f;
    } else if (advanced == 2 || advanced == 3) {
      runs = advanced;
    }
    if (advanced != 1 && g_crowd_job_logged++ < 30) REXLOG_INFO("[CROWDSTEP] tick {}: advanced {}", tick, advanced);
  } else {
    g_crowd_job_tick = -1;
  }
  {
    std::lock_guard lock(g_crowd_mutex);
    g_crowd_busy = true;
  }
  const PPCContext saved = ctx;
  t_crowd_delta_scale = scale;
  for (int64_t r = 0; r < runs; ++r) {
    ctx = saved;
    original(ctx, base);
  }
  t_crowd_delta_scale = 1.0f;
  {
    std::lock_guard lock(g_crowd_mutex);
    g_crowd_busy = false;
    ++g_crowd_runs;
  }
  g_crowd_cv.notify_all();
  crackdown::CrowdTrace("crowd-");
}

// Test-only: the order of frame start, sim step and crowd job around tick 600, from both threads.
std::mutex g_trace_mutex;
std::string g_trace;
bool g_trace_done = false;

// Test-only: log co-op frames whose events differ from the normal "frame sim+ sim- crowd+ crowd-".
std::string g_frame_events;
uint32_t g_trace_logged = 0;

void crackdown::CrowdTrace(const char* what) {
  if (!CoopSync()) return;
  uint8_t* base = Base();
  const uint32_t timing = guest::Load32(base, Layout().timing_object);
  if (!guest::Plausible(timing)) return;
  const int64_t tick = guest::Load32(base, timing + 16);
  std::lock_guard lock(g_trace_mutex);
  if (std::strcmp(what, "frame") == 0) {
    std::string shape;
    for (size_t i = 0; i < g_frame_events.size();) {
      const size_t at = g_frame_events.find('@', i);
      if (at == std::string::npos) break;
      shape += g_frame_events.substr(i, at - i);
      i = g_frame_events.find(' ', at);
      if (i == std::string::npos) break;
    }
    if (!g_frame_events.empty() && shape != " frame sim+ sim- crowd+ crowd-" && g_trace_logged++ < 40) {
      REXLOG_INFO("[TRACE] odd frame:{}", g_frame_events);
    }
    g_frame_events.clear();
  }
  g_frame_events += fmt::format(" {}@{}", what, tick);
}

void crackdown::CrowdFrameBarrier() {
  if (!CoopSync()) return;
  std::unique_lock lock(g_crowd_mutex);
  const bool ok = g_crowd_cv.wait_for(lock, std::chrono::milliseconds(100),
                                      [] { return !g_crowd_busy && g_crowd_runs > g_crowd_seen; });
  if (!ok && g_crowd_timeouts++ < 20) {
    REXLOG_WARN("[CROWDSYNC] frame start: crowd job not done after 100 ms (busy {}, runs {})", g_crowd_busy, g_crowd_runs);
  }
  g_crowd_seen = g_crowd_runs;
}

namespace crackdown {
void CoopResyncStep(PPCContext& ctx, uint8_t* base, uint32_t tick);  // coop_resync.cpp
void CoopResyncTest(PPCContext& ctx, uint8_t* base, uint32_t tick);                   // coop_resync.cpp
void HarpoonBoltStep(PPCContext& ctx, uint8_t* base, uint32_t tick);                  // harpoon_bolts.cpp
uint32_t CoopPlayerCharacter(uint8_t* base, int player) { return PlayerCharacter(base, player); }
uint32_t CoopPlayerBody(uint8_t* base, int player) { return PlayerBody(base, player); }
void CoopSetCharacterPosition(PPCContext& ctx, uint8_t* base, uint32_t character, const float pos[3]) {
  SetCharacterPosition(ctx, base, character, pos, false);
}
// The character's SetTransform (vtable +172, TU6 sub_822E7818 for players): copies the 4x4 matrix to +272, sets the
// position through vfunc +164 and the heading (+2384/+2396) from the forward row.
void CoopSetCharacterTransform(PPCContext& ctx, uint8_t* base, uint32_t character, const float rot[3][3],
                               const float pos[3]) {
  const uint32_t vtable = guest::Load32(base, character);
  if (!guest::Plausible(vtable)) return;
  GuestFn fn = LookupGuest(base, guest::Load32(base, vtable + 172));
  if (!fn) return;
  const PPCContext saved = ctx;
  ctx.r1.u64 = (saved.r1.u32 - 0x200) & ~0xFull;
  const uint32_t m = ctx.r1.u32 + 0x100;  // 16-byte aligned: the function loads the rows with lvx
  for (int r = 0; r < 3; ++r) {
    for (int i = 0; i < 3; ++i) guest::StoreFloat(base, m + 16 * r + 4 * i, rot[r][i]);
    guest::StoreFloat(base, m + 16 * r + 12, 0.0f);
  }
  for (int i = 0; i < 3; ++i) guest::StoreFloat(base, m + 48 + 4 * i, pos[i]);
  guest::StoreFloat(base, m + 60, 1.0f);
  ctx.r3.u64 = character;
  ctx.r4.u64 = m;
  ctx.lr = 0;
  fn(ctx, base);
  ctx = saved;
}
}  // namespace crackdown

void crackdown::hooks::CoopChecksumStep(PPCContext& ctx, uint8_t* base, crackdown::hooks::GuestFunction original) {
  const bool in_session = guest::Load32(base, Layout().coop_session) != 0;
  const uint32_t step_timing = guest::Load32(base, Layout().timing_object);
  const uint32_t step_tick = guest::Plausible(step_timing) ? guest::Load32(base, step_timing + 16) : 0;
  static uint32_t traced = 0;
  if (in_session && traced++ < 3) REXLOG_INFO("[RESYNC] checksum step: session {} tick {}", in_session, step_tick);
  if (in_session && step_tick) crackdown::CoopResyncStep(ctx, base, step_tick);
  if (in_session && step_tick) crackdown::HarpoonBoltStep(ctx, base, step_tick);
  original(ctx, base);
  if (in_session && step_tick) crackdown::CoopResyncTest(ctx, base, step_tick);
  if (float bench_target[3]; crackdown::BenchTakeTeleport(bench_target)) {
    uint32_t character = crackdown::cheats::LocalPlayerCharacter(base);
    if (!guest::Plausible(character)) character = PlayerCharacter(base, 0);
    if (guest::Plausible(character)) SetCharacterPosition(ctx, base, character, bench_target);
  }
  if (guest::Load32(base, Layout().coop_session) == 0) {
    // Test-only solo soak: crackdown_solo_teleport moves the local player into the city once, at the co-op teleport
    // tick, then again every crackdown_coop_teleport_every ticks (chaos tests can wander off or get stuck indoors).
    const std::string s = REXCVAR_GET(crackdown_solo_teleport);
    float to[3];
    if (s.empty() || std::sscanf(s.c_str(), "%f,%f,%f", &to[0], &to[1], &to[2]) != 3 || !guest::Plausible(step_timing)) return;
    const int64_t first = REXCVAR_GET(crackdown_coop_teleport_tick), every = REXCVAR_GET(crackdown_coop_teleport_every);
    const int64_t tick = step_tick;
    if (tick < first || (every <= 0 ? tick != first : (tick - first) % every != 0)) return;
    static int64_t solo_done = -1;
    if (solo_done == tick) return;
    solo_done = tick;
    uint32_t character = crackdown::cheats::LocalPlayerCharacter(base);
    if (!guest::Plausible(character)) character = PlayerCharacter(base, 0);
    if (guest::Plausible(character)) SetCharacterPosition(ctx, base, character, to);
    return;
  }
  const uint32_t timing = guest::Load32(base, Layout().timing_object);
  if (!guest::Plausible(timing)) return;
  const int64_t tick = guest::Load32(base, timing + 16);
  const int64_t first = REXCVAR_GET(crackdown_coop_teleport_tick), every = REXCVAR_GET(crackdown_coop_teleport_every);
  static bool scanned = false;
  if (!scanned && tick >= first) {
    scanned = true;
    // Where do the controller and the checksum's body point at this copy's real character?
    const uint32_t local = crackdown::cheats::LocalPlayerCharacter(base);
    const uint32_t root = guest::Load32(base, kPlayersRoot);
    for (int player = 0; player < 2; ++player) {
      const uint32_t ctl = guest::Plausible(root) ? guest::Load32(base, root + 1048 + 4 * player) : 0;
      const uint32_t body = PlayerBody(base, player);
      std::string hits;
      for (uint32_t off = 0; off < 0x1000; off += 4) {
        for (auto [name, obj] : {std::pair{"ctl", ctl}, std::pair{"body", body}}) {
          if (!guest::Plausible(obj)) continue;
          const uint32_t v = guest::Load32(base, obj + off);
          if (local && (v == local || v == local + 32)) hits += fmt::format(" {}+{:X}={}", name, off, v == local ? "char" : "char+32");
        }
      }
      REXLOG_INFO("[CHARSCAN] player {} ctl 0x{:08X} body 0x{:08X} local 0x{:08X}:{}", player, ctl, body, local, hits);
    }
  }
  PullCrowd(base, tick);
  float target[3];
  if (!ParseTarget(target)) return;
  if (tick < first || (every <= 0 ? tick != first : (tick - first) % every != 0)) return;
  static int64_t done = -1;
  if (done == tick) return;
  done = tick;
  REXLOG_INFO("[TELEPORT] tick {}", tick);
  for (int player = 0; player < 2; ++player) {
    const uint32_t character = PlayerCharacter(base, player);
    REXLOG_INFO("[TELEPORT] player {} body 0x{:08X} character 0x{:08X}", player, character, PlayerCharacter(base, player));
    if (!guest::Plausible(character)) continue;
    const float pos[3] = {target[0] + 2.0f * player, target[1], target[2] + 2.0f * player};
    SetCharacterPosition(ctx, base, character, pos);
  }
}

// sub_8236FA80(r3 = view 0/1, v1 = point) returns the squared distance from that view's camera when the point is inside
// its frustum, else a fixed value; the crowd ranks detail requests by it, so with each copy's own camera the two copies
// pick different pedestrians. In co-op every point counts as visible, measured from the nearer player.
void crackdown::hooks::CrowdViewDistance(PPCContext& ctx, uint8_t* base, crackdown::hooks::GuestFunction original) {
  float p1[3], p2[3];
  const bool h1 = PlayerPosition(0, p1), h2 = PlayerPosition(1, p2);
  if (!CoopSync() || (!h1 && !h2)) {
    original(ctx, base);
    return;
  }
  auto d2 = [&](const float p[3]) {
    const float dx = ctx.v1.f32[3] - p[0], dy = ctx.v1.f32[2] - p[1], dz = ctx.v1.f32[1] - p[2];
    return dx * dx + dy * dy + dz * dz;
  };
  const float d = !h2 ? d2(p1) : !h1 ? d2(p2) : std::min(d2(p1), d2(p2));
  ctx.f1.f64 = double(d);
}

// sub_8236EF20 (crowd camera/frustum update, once per crowd update on the crowd's thread): latch both players'
// positions first through the body's +32 component getter (vtable +12), exactly as the retail checksum reads them.
// Crowd box pinning: other paths (sub_8236F158, from a per-copy global) rewrite the box matrices in the block
// (+8288 transposed, +8352 raw) between our CrowdCamera and the crowd job stages that read them (sub_8236DF30 copies
// them for the job; sub_8236E760 projects each detailed pedestrian through +8352 into member+244). Keep the synced box
// from the last CrowdCamera and restore it whenever a job stage starts.
uint8_t g_crowd_box[128];
bool g_crowd_box_valid = false;
uint64_t g_crowd_box_restores = 0;
uint8_t g_real_cam[128];
bool g_real_cam_valid = false;

void crackdown::hooks::CrowdJobStage(PPCContext& ctx, uint8_t* base, crackdown::hooks::GuestFunction original) {
  {
    // Test-only: which host threads run which crowd job stages.
    static std::mutex m;
    static std::string seen;
    static int logs = 0;
    std::lock_guard l(m);
    const std::string key = fmt::format(" s{}@{}", ctx.r3.u32, std::hash<std::thread::id>{}(std::this_thread::get_id()) % 100000);
    if (seen.find(key) == std::string::npos && logs < 40) {
      seen += key;
      ++logs;
      REXLOG_INFO("[CROWDJOB] new stage/thread{} (all:{})", key, seen);
    }
  }
  if (REXCVAR_GET(crackdown_crowd_box_restore) && g_crowd_box_valid && CoopSync() && REXCVAR_GET(crackdown_crowd_coop_box)) {
    uint8_t* block = base + 0x8307A920 + 8288;
    if (std::memcmp(block, g_crowd_box, sizeof(g_crowd_box)) != 0) {
      // What sub_8236F158 wrote is this copy's real render camera: keep it for the draw stages.
      std::memcpy(g_real_cam, block, sizeof(g_real_cam));
      g_real_cam_valid = true;
      std::memcpy(block, g_crowd_box, sizeof(g_crowd_box));
      if (g_crowd_box_restores++ % 500 == 0) REXLOG_INFO("[CROWDBOX] restored synced box ({} times)", g_crowd_box_restores);
    }
  }
  original(ctx, base);
}

// The crowd's draw stages (sub_8236E760/E0C0/E468/E9A0/EC88: shader constants + draw calls only) read the camera from
// the block too. Detail/LOD selection in the same job (sub_82366A20/C68 helpers, via the 0x8307D970 copy that
// sub_8236DF30 makes) must see the synced camera, or a scoped/zoomed player fills all 200 detailed slots on one copy
// only (tick 4729: 52 vs 200) and the crowds drift apart. Drawing with the synced camera instead leaves black,
// misplaced pedestrians on screen. So: synced camera for the job, this copy's real camera only while a stage draws.
// All stages run on one thread ([CROWDJOB]).
void crackdown::hooks::CrowdRenderStage(PPCContext& ctx, uint8_t* base, crackdown::hooks::GuestFunction original) {
  uint8_t* block = base + 0x8307A920 + 8288;
  const bool swap = g_real_cam_valid && REXCVAR_GET(crackdown_crowd_box_restore) && g_crowd_box_valid && CoopSync() &&
                    REXCVAR_GET(crackdown_crowd_coop_box);
  uint8_t saved[128];
  if (swap) {
    std::memcpy(saved, block, sizeof(saved));
    std::memcpy(block, g_real_cam, sizeof(g_real_cam));
  }
  original(ctx, base);
  if (swap) std::memcpy(block, saved, sizeof(saved));
}

void crackdown::hooks::CrowdCamera(PPCContext& ctx, uint8_t* base, crackdown::hooks::GuestFunction original) {
  if (CoopSync()) {
    // Test-only (co-op): how many crowd updates run per sim tick, and which tick they see. Off in solo, where an
    // unlocked frame rate runs several per tick and this logged every tick.
    static int64_t last_tick = -1;
    static uint32_t runs = 0;
    static std::string callers;
    const uint32_t timing = guest::Load32(base, Layout().timing_object);
    const int64_t tick = guest::Plausible(timing) ? int64_t(guest::Load32(base, timing + 16)) : -1;
    if (tick != last_tick) {
      if (last_tick >= 0 && (runs != 1 || tick != last_tick + 1)) {
        REXLOG_INFO("[CROWDRUN] tick {} ran {} crowd updates (callers{}), next update sees tick {} from {:08X}", last_tick, runs, callers, tick, g_crowd_caller);
      }
      last_tick = tick;
      runs = 0;
      callers.clear();
    }
    ++runs;
    callers += fmt::format(" {:08X}", g_crowd_caller);
  }
  g_crowd_has[0] = g_crowd_has[1] = false;
  if (CoopSync()) {
    const PPCContext saved = ctx;
    for (int player = 0; player < 2; ++player) {
      const uint32_t body = PlayerBody(base, player);
      if (!guest::Plausible(body)) continue;
      const uint32_t comp = body + 32;
      const uint32_t vt = guest::Load32(base, comp);
      if (!guest::Plausible(vt)) continue;
      GuestFn fn = LookupGuest(base, guest::Load32(base, vt + 12));
      if (!fn) continue;
      ctx.r1.u64 = (saved.r1.u32 - 0x200) & ~0xFull;
      ctx.r3.u64 = ctx.r1.u32 + 0x100;
      ctx.r4.u64 = comp;
      ctx.lr = 0;
      fn(ctx, base);
      const uint32_t out = ctx.r3.u32;
      for (int i = 0; i < 3; ++i) g_crowd_pos[player][i] = guest::LoadFloat(base, out + 4 * i);
      g_crowd_has[player] = std::isfinite(g_crowd_pos[player][0]) && std::isfinite(g_crowd_pos[player][1]) &&
                            std::isfinite(g_crowd_pos[player][2]);
      ctx = saved;
    }
    // Test-only: log both camera inputs, to see whether each copy holds both players' cameras (in some order).
    static uint32_t calls = 0;
    if ((REXCVAR_GET(crackdown_crowd_cap_debug) & 4) && calls++ % 30 == 0) {
      const uint32_t timing = guest::Load32(base, Layout().timing_object);
      const uint64_t seed = 0xCBF29CE484222325ull;
      const uint32_t m1 = uint32_t(Fnv(seed, base + ctx.r3.u32, 64)), m2 = ctx.r4.u32 ? uint32_t(Fnv(seed, base + ctx.r4.u32, 64)) : 0;
      REXLOG_INFO("[CROWDCAM] tick {} flag {} m1 {:08X} p1 {:.2f},{:.2f},{:.2f} m2 {:08X} p2 {:.2f},{:.2f},{:.2f}",
                  guest::Plausible(timing) ? guest::Load32(base, timing + 16) : 0, guest::Load32(base, 0x82EF8010 + 613436),
                  m1, ctx.v1.f32[3], ctx.v1.f32[2], ctx.v1.f32[1], m2, ctx.v2.f32[3], ctx.v2.f32[2], ctx.v2.f32[1]);
    }
    // sub_8237A5D0 passes the local player's camera first (flag M+613436: 0 on the host, 1 on the joiner), but each
    // copy holds both cameras (verified with [CROWDCAM]: same matrices and points, swapped). Always pass P1's first,
    // so the culling block, and every crowd decision made from it, is the same on both copies.
    // The two arguments are the manager's camera records (M+23376 and M+23488, 112 bytes each: matrix, point, two more
    // vectors), which the spawner also reads (sub_823689F8 -> out-of-view spawn test). Write the synced boxes and P1-first
    // eye points into them (below), so every reader sees P1's record first on both copies.
    // On the joiner sub_8237A5D0 stores the records local-first (record 1 at M+23376 = P2's camera), points
    // M+23600/M+23604 at them in that order and sets the flag M+613436 (= M+0x95C3C, written as 9<<16|23612) to 1;
    // the spawner (sub_823689F8 via sub_823650E8) reads them in that order. Make the joiner's state identical to the
    // host's: P1's record at M+23376, pointers in record order, flag 0, P1 first in the arguments.
    constexpr uint32_t kM = 0x82EF8010, kRec1 = kM + 0x95B50, kRec2 = kRec1 + 112;
    const bool box = REXCVAR_GET(crackdown_crowd_coop_box);
    if (!box && guest::Load32(base, kM + 613436) == 1 && ctx.r4.u32 != 0) {
      std::swap(ctx.r3.u64, ctx.r4.u64);
      std::swap(ctx.v1, ctx.v2);
    } else if (box && guest::Load32(base, kM + 613436) == 1 && ctx.r4.u32 != 0) {
      uint8_t tmp[112];
      std::memcpy(tmp, base + kRec1, 112);
      std::memcpy(base + kRec1, base + kRec2, 112);
      std::memcpy(base + kRec2, tmp, 112);
      guest::Store32(base, kM + 0x95C30, kRec1);
      guest::Store32(base, kM + 0x95C34, kRec2);
      guest::Store32(base, kM + 613436, 0);
      ctx.r3.u64 = kRec1;
      ctx.r4.u64 = kRec2;
      std::swap(ctx.v1, ctx.v2);
    }
    // Each copy's view matrix for the REMOTE player's camera is its own estimate (a frame stale, sometimes another
    // matrix entirely), so the frustum planes sub_8236EF20 builds from it (block +8064 / +8176) differed per copy and
    // pedestrians' visibility (+244 fade, then movement) diverged ~tick 1362 (crowd dumps, both copies). The matrix is
    // an affine box (w column 0,0,0,1; planes |x|,|y| <= 1, 0 <= z <= 1). Rebuild it on both copies from synced data
    // only: the camera eye (v1/v2, identical on both) and the nearer player, as a box around that player facing away
    // from the eye: 60 m to each side, 60 m up/down, 30 m behind to 120 m ahead.
    auto build = [&](const decltype(ctx.v1)& eye_reg, uint32_t out) {
      const float eye[3] = {eye_reg.f32[3], eye_reg.f32[2], eye_reg.f32[1]};
      int pick = -1;
      float best = 0;
      for (int p = 0; p < 2; ++p) {
        if (!g_crowd_has[p]) continue;
        const float dx = g_crowd_pos[p][0] - eye[0], dz = g_crowd_pos[p][2] - eye[2];
        if (pick < 0 || dx * dx + dz * dz < best) { pick = p; best = dx * dx + dz * dz; }
      }
      if (pick < 0) return false;
      const float* P = g_crowd_pos[pick];
      float fx = P[0] - eye[0], fz = P[2] - eye[2];
      const float len = std::sqrt(fx * fx + fz * fz);
      if (len > 0.01f) { fx /= len; fz /= len; } else { fx = 0; fz = 1; }
      // Same form as the title's own matrix ([CROWDMAT] dumps): perspective, w = distance along the view direction,
      // x scale 1.44 and y scale 2.56 (16:9), z = 0.05 - 2.5e-6 * w (near 0.05 m, far 20 km). The title's view
      // direction matches eye -> player horizontally, so only pitch is dropped; the scales are a little wider than
      // the title's so pedestrians at the screen edges still count as in view. (An affine box here left the job
      // stages' distance/size maths wrong: black, unlit pedestrians and rows of them.)
      const float sx = REXCVAR_GET(crackdown_crowd_cam_sx) * 0.01f, sy = REXCVAR_GET(crackdown_crowd_cam_sy) * 0.01f;
      const float kA = -2.5e-6f, kB = 0.05f;
      const float rx = -fz, rz = fx;
      const float fe = fx * eye[0] + fz * eye[2];
      const float c0[4] = {sx * rx, 0, sx * rz, -sx * (rx * eye[0] + rz * eye[2])};
      const float c1[4] = {0, sy, 0, -sy * eye[1]};
      const float c2[4] = {kA * fx, 0, kA * fz, kB - kA * fe};
      const float c3[4] = {fx, 0, fz, -fe};
      for (int r = 0; r < 4; ++r) {
        guest::StoreFloat(base, out + 16 * r + 0, c0[r]);
        guest::StoreFloat(base, out + 16 * r + 4, c1[r]);
        guest::StoreFloat(base, out + 16 * r + 8, c2[r]);
        guest::StoreFloat(base, out + 16 * r + 12, c3[r]);
      }
      return true;
    };
    // Write the synced box into the records themselves (the spawner reads them too).
    // Each record's eye point (+64) is written from the (P1-first) argument points, not swapped in memory: the
    // records' other fields (+80/+96) are not rewritten every frame, and swapping all 112 bytes flipped them each frame
    // on the joiner. +80/+96 are left as the title wrote them.
    auto put_point = [&](const decltype(ctx.v1)& v, uint32_t rec) {
      guest::StoreFloat(base, rec + 64, v.f32[3]);
      guest::StoreFloat(base, rec + 68, v.f32[2]);
      guest::StoreFloat(base, rec + 72, v.f32[1]);
      guest::StoreFloat(base, rec + 76, v.f32[0]);
    };
    {
      // Test-only: the title's own record matrices (before the box replaces them), to rebuild them from synced data
      // in the same form.
      static int dumped = 0;
      if ((REXCVAR_GET(crackdown_crowd_cap_debug) & 4) && ctx.r3.u32 && dumped++ % 150 == 0) {
        std::string s, s2;
        for (int i = 0; i < 16; ++i) s += fmt::format("{:.6g},", guest::LoadFloat(base, ctx.r3.u32 + 4 * i));
        if (ctx.r4.u32)
          for (int i = 0; i < 16; ++i) s2 += fmt::format("{:.6g},", guest::LoadFloat(base, ctx.r4.u32 + 4 * i));
        REXLOG_INFO("[CROWDMAT] m1 {} eye1 {:.3f},{:.3f},{:.3f} m2 {} eye2 {:.3f},{:.3f},{:.3f} p0 {:.3f},{:.3f},{:.3f} p1 {:.3f},{:.3f},{:.3f}",
                    s, ctx.v1.f32[3], ctx.v1.f32[2], ctx.v1.f32[1], s2, ctx.v2.f32[3], ctx.v2.f32[2], ctx.v2.f32[1],
                    g_crowd_pos[0][0], g_crowd_pos[0][1], g_crowd_pos[0][2], g_crowd_pos[1][0], g_crowd_pos[1][1],
                    g_crowd_pos[1][2]);
      }
    }
    if (box && ctx.r3.u32 && build(ctx.v1, ctx.r3.u32)) put_point(ctx.v1, ctx.r3.u32);
    if (box && ctx.r4.u32 && build(ctx.v2, ctx.r4.u32)) put_point(ctx.v2, ctx.r4.u32);
  }
  const uint32_t passed = ctx.r3.u32;
  original(ctx, base);
  if (CoopSync() && REXCVAR_GET(crackdown_crowd_coop_box) && passed != 0) {
    std::memcpy(g_crowd_box, base + 0x8307A920 + 8288, sizeof(g_crowd_box));
    g_crowd_box_valid = true;
  }
  {
    // Test-only: does the block hold the matrix we passed?
    static int logged = 0;
    if ((REXCVAR_GET(crackdown_crowd_cap_debug) & 4) && logged++ % 200 == 0) {
      REXLOG_INFO("[CROWDBOX] tick {} r4 {:08X} passed {:08X} row3 {:.4f},{:.4f},{:.4f} block row3 {:.4f},{:.4f},{:.4f} has {}{}", guest::Load32(base, guest::Load32(base, Layout().timing_object) + 16), ctx.r4.u32, passed,
                  guest::LoadFloat(base, passed + 48), guest::LoadFloat(base, passed + 52), guest::LoadFloat(base, passed + 56),
                  guest::LoadFloat(base, 0x8307A920 + 8400), guest::LoadFloat(base, 0x8307A920 + 8404),
                  guest::LoadFloat(base, 0x8307A920 + 8408), g_crowd_has[0], g_crowd_has[1]);
    }
  }
}

uint32_t crackdown::CrowdTableAddress() { return TableNow(); }

// Desync diagnostic (crackdown_crowd_cap_debug bit 8): every use of the shared spawn seed 0x82E0E6F8 (sub_82365D30,
// sub_82365FB0, sub_823755C0, sub_82377820) with its caller and the seed before/after, one [SEEDT] line per tick, so the
// copies' logs show which spawn decision ran on one copy only.
namespace {
std::string g_seed_line;
uint32_t g_seed_tick = 0;
void SeedTrace(PPCContext& ctx, uint8_t* base, crackdown::hooks::GuestFunction original, char id) {
  if (!(REXCVAR_GET(crackdown_crowd_cap_debug) & 8) || !CoopSync()) {
    original(ctx, base);
    return;
  }
  const uint32_t timing = guest::Load32(base, Layout().timing_object);
  const uint32_t tick = guest::Plausible(timing) ? guest::Load32(base, timing + 16) : 0;
  if (tick != g_seed_tick) {
    if (!g_seed_line.empty()) REXLOG_INFO("[SEEDT] {}{}", g_seed_tick, g_seed_line);
    g_seed_line.clear();
    g_seed_tick = tick;
  }
  const uint32_t lr = uint32_t(ctx.lr);
  const uint32_t before = guest::Load32(base, 0x82E0E6F8);
  original(ctx, base);
  g_seed_line += fmt::format(" {}@{:08X}:{:X}>{:X}", id, lr, before, guest::Load32(base, 0x82E0E6F8));
}
}  // namespace
void crackdown::hooks::SeedUseA(PPCContext& c, uint8_t* b, GuestFunction o) { SeedTrace(c, b, o, 'a'); }
void crackdown::hooks::SeedUseB(PPCContext& c, uint8_t* b, GuestFunction o) { SeedTrace(c, b, o, 'b'); }
void crackdown::hooks::SeedUseC(PPCContext& c, uint8_t* b, GuestFunction o) { SeedTrace(c, b, o, 'c'); }
void crackdown::hooks::SeedUseD(PPCContext& c, uint8_t* b, GuestFunction o) { SeedTrace(c, b, o, 'd'); }

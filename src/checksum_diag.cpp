// Diagnostic for co-op desyncs (error 8). The sync checker (TU6 global object 0x82C3F4D8) holds a vector of item
// handles (+16 begin, +20 end; each handle points to the item). During a simulation step the game adds values into
// each item's checksum (+56, a double) and into the total (checker +56); the total travels with the step's input,
// and when the two copies' totals for a frame differ sub_824BCED0 reports error 8. sub_8234F6A8 resets every item
// and the total at the start of each step. A codegen midasm hook at its first instruction records, for the step that
// just ended, every item's creation id (+40, the same on both copies), vtable and checksum plus the total, for the
// last few steps; on error 8 the net error logger dumps them, and comparing both copies' logs shows which item
// diverged first.

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <cstdint>
#include <mutex>
#include <string>

#include <fmt/format.h>
#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ppc.h>
#include <rex/system/kernel_state.h>

#include "guest_layout.h"
#include "guest_memory.h"

namespace crackdown {
namespace {

constexpr uint32_t kChecker = 0x82C3F4D8;  // TU6
constexpr int kTicks = 8;
constexpr int kMaxItems = 1024;

struct Item {
  uint32_t id = 0;
  uint32_t vtable = 0;
  uint64_t value = 0;
};

struct TickRecord {
  uint32_t tick = 0;
  uint64_t total = 0;
  int count = 0;
  std::array<Item, kMaxItems> items{};
};

std::mutex g_mutex;
std::array<TickRecord, kTicks> g_ring{};
int g_slot = -1;

uint64_t LoadBE64(uint8_t* base, uint32_t addr) {
  return (uint64_t(guest::Load32(base, addr)) << 32) | guest::Load32(base, addr + 4);
}

}  // namespace

void DumpChecksumItems() {
  // The items accumulate for the whole session (the reset only runs when a session starts), so the live values at
  // the moment of the error are what to compare: an item whose total differs between the copies is the one that
  // diverged.
  {
    uint8_t* base = rex::system::kernel_state()->memory()->virtual_membase();
    const uint32_t timing = guest::Load32(base, Layout().timing_object);
    const uint32_t tick = guest::Plausible(timing) ? guest::Load32(base, timing + 16) : 0;
    const uint32_t begin = guest::Load32(base, kChecker + 16);
    const uint32_t end = guest::Load32(base, kChecker + 20);
    std::string line;
    int n = 0;
    int from = 0;
    for (uint32_t h = begin; guest::Plausible(begin) && h < end && n < 4096; h += 4, ++n) {
      const uint32_t item = guest::Load32(base, guest::Load32(base, h));
      if (!guest::Plausible(item)) {
        continue;
      }
      line += fmt::format(" {}:{:08X}={:016X}", guest::Load32(base, item + 40), guest::Load32(base, item),
                          LoadBE64(base, item + 56));
      if (line.size() > 3000) {
        REXLOG_WARN("[CHECKSUM] live tick {} total {:016X} items {}-{}:{}", tick, LoadBE64(base, kChecker + 56), from,
                    n, line);
        line.clear();
        from = n + 1;
      }
    }
    REXLOG_WARN("[CHECKSUM] live tick {} total {:016X} items {}-{} of {}:{}", tick, LoadBE64(base, kChecker + 56),
                from, n - 1, n, line);
  }
  std::lock_guard lock(g_mutex);
  for (int i = 1; i <= kTicks; ++i) {
    const TickRecord& r = g_ring[size_t((g_slot + i) % kTicks)];
    if (r.count == 0 && r.total == 0) {
      continue;
    }
    std::string line;
    int from = 0;
    for (int k = 0; k < r.count; ++k) {
      const Item& it = r.items[size_t(k)];
      line += fmt::format(" {}:{:08X}={:016X}", it.id, it.vtable, it.value);
      if (line.size() > 3000) {
        REXLOG_WARN("[CHECKSUM] tick {} total {:016X} items {}-{}:{}", r.tick, r.total, from, k, line);
        line.clear();
        from = k + 1;
      }
    }
    REXLOG_WARN("[CHECKSUM] tick {} total {:016X} items {}-{} of {}:{}", r.tick, r.total, from, r.count - 1, r.count,
                line);
  }
}

}  // namespace crackdown

void crackdown_sync_item_record(PPCRegister&) {
  using namespace crackdown;
  uint8_t* base = rex::system::kernel_state()->memory()->virtual_membase();
  if (guest::Load32(base, Layout().coop_session) == 0) {
    return;
  }
  const uint32_t timing = guest::Load32(base, Layout().timing_object);
  const uint32_t tick = guest::Plausible(timing) ? guest::Load32(base, timing + 16) : 0;
  const uint32_t begin = guest::Load32(base, kChecker + 16);
  const uint32_t end = guest::Load32(base, kChecker + 20);
  std::lock_guard lock(g_mutex);
  g_slot = (g_slot + 1) % kTicks;
  TickRecord& r = g_ring[size_t(g_slot)];
  r.tick = tick;
  r.total = LoadBE64(base, kChecker + 56);
  r.count = 0;
  if (!guest::Plausible(begin) || end < begin) {
    return;
  }
  for (uint32_t h = begin; h < end && r.count < kMaxItems; h += 4) {
    const uint32_t item = guest::Load32(base, guest::Load32(base, h));
    if (!guest::Plausible(item)) {
      continue;
    }
    Item& it = r.items[size_t(r.count++)];
    it.id = guest::Load32(base, item + 40);
    it.vtable = guest::Load32(base, item);
    it.value = LoadBE64(base, item + 56);
  }
}

// The retail checksum (sub_8234EE60, each step after tick 10) is a running sum of both players' positions: P1 x,y,z
// then P2 x,y,z, each loaded as a float into f13 and added with `fadd f0,f13,f0`. Hooks before those six adds record
// the exact values per tick; on error 8 the last 64 ticks are dumped, so the first tick and axis that differ between
// the copies can be read off.
REXCVAR_DECLARE(int32_t, crackdown_crowd_cap_debug);
REXCVAR_DEFINE_BOOL(crackdown_coop_diag, false, "Crackdown",
                    "Testing: co-op desync diagnostics (state rings dumped on error 8, [CAMH] and [STALLMOVE] lines)");

namespace crackdown {
void CrowdTickHash(uint32_t tick);  // crowd_capacity.cpp
void RecordStateRing(uint8_t* base, uint32_t tick);
namespace {
constexpr int kPosTicks = 64;
struct PosRecord {
  uint32_t tick = 0;
  std::array<uint32_t, 6> bits{};
};
std::mutex g_pos_mutex;
std::array<PosRecord, kPosTicks> g_pos{};
int g_pos_slot = -1;
// Latest checksummed P1/P2 x,y,z (the same on both copies once ticks agree) and which axes have been seen.
std::array<std::atomic<float>, 6> g_latest{};
std::atomic<uint32_t> g_latest_mask{0};

void RecordPosition(int axis, PPCRegister& value) {
  uint8_t* base = rex::system::kernel_state()->memory()->virtual_membase();
  const uint32_t timing = guest::Load32(base, Layout().timing_object);
  const uint32_t tick = guest::Plausible(timing) ? guest::Load32(base, timing + 16) : 0;
  if (axis == 0) {
    RecordStateRing(base, tick);
  }
  if (axis == 0 && (REXCVAR_GET(crackdown_crowd_cap_debug) & 4)) {
    CrowdTickHash(tick);
  }
  const float f = float(value.f64);
  g_latest[size_t(axis)].store(f, std::memory_order_relaxed);
  g_latest_mask.fetch_or(1u << axis, std::memory_order_relaxed);
  uint32_t bits;
  std::memcpy(&bits, &f, 4);
  std::lock_guard lock(g_pos_mutex);
  if (g_pos_slot < 0 || g_pos[size_t(g_pos_slot)].tick != tick) {
    g_pos_slot = (g_pos_slot + 1) % kPosTicks;
    g_pos[size_t(g_pos_slot)] = PosRecord{tick, {}};
  }
  g_pos[size_t(g_pos_slot)].bits[size_t(axis)] = bits;
}
}  // namespace

bool CoopPlayerPosition(int player, float out[3]) {
  const uint32_t need = 7u << (3 * player);
  if ((g_latest_mask.load(std::memory_order_relaxed) & need) != need) return false;
  for (int i = 0; i < 3; ++i) out[i] = g_latest[size_t(3 * player + i)].load(std::memory_order_relaxed);
  return std::isfinite(out[0]) && std::isfinite(out[1]) && std::isfinite(out[2]);
}

void DumpPositionSums() {
  std::lock_guard lock(g_pos_mutex);
  std::string line;
  for (int i = 1; i <= kPosTicks; ++i) {
    const PosRecord& r = g_pos[size_t((g_pos_slot + i) % kPosTicks)];
    if (r.tick == 0) {
      continue;
    }
    line += fmt::format(" {}:{:08X},{:08X},{:08X}|{:08X},{:08X},{:08X}", r.tick, r.bits[0], r.bits[1], r.bits[2],
                        r.bits[3], r.bits[4], r.bits[5]);
    if (line.size() > 2500) {
      REXLOG_WARN("[POSSUM]{}", line);
      line.clear();
    }
  }
  if (!line.empty()) {
    REXLOG_WARN("[POSSUM]{}", line);
  }
}
}  // namespace crackdown

void crackdown_pos_sum_0(PPCRegister& v) { crackdown::RecordPosition(0, v); }
void crackdown_pos_sum_1(PPCRegister& v) { crackdown::RecordPosition(1, v); }
void crackdown_pos_sum_2(PPCRegister& v) { crackdown::RecordPosition(2, v); }
void crackdown_pos_sum_3(PPCRegister& v) { crackdown::RecordPosition(3, v); }
void crackdown_pos_sum_4(PPCRegister& v) { crackdown::RecordPosition(4, v); }
void crackdown_pos_sum_5(PPCRegister& v) { crackdown::RecordPosition(5, v); }

// State ring for desync hunting: at each step's checksum (the P1 x add), copies both players' player object
// ([0x82E79C44]+1048/+1052) and entity (player +484) for the last kStateTicks steps. On error 8 the ring goes to
// logs/statedump_<tick>.bin; diffing A's and B's files shows which field differed first, a step before the position.
namespace crackdown {
namespace {
constexpr uint32_t kPlayers = 0x82E79C44;  // TU6
constexpr int kStateTicks = 16;
constexpr uint32_t kPlayerBytes = 2048;
constexpr uint32_t kEntityBytes = 8192;
struct StateRecord {
  uint32_t tick = 0;
  uint32_t addr[4]{};  // P1 player, P2 player, P1 entity, P2 entity
  std::array<uint8_t, 2 * kPlayerBytes + 2 * kEntityBytes> bytes{};
};
std::mutex g_state_mutex;
std::array<StateRecord, kStateTicks>* g_state = nullptr;
int g_state_slot = -1;
constexpr int kFaceTicks = 54000;  // 30 minutes
constexpr int kFaceEntityWords = 13;
constexpr uint32_t kFaceWords[kFaceEntityWords] = {5920, 5924, 5928, 5932, 5712, 5720, 304, 308, 312, 5880, 5884, 5888, 5892};
constexpr int kInputWords = 32;  // start of each player's input object ([0x82E27CB4] + 15400 / + 17332)
constexpr int kFacePlayerWords = kFaceEntityWords + kInputWords;
struct FaceRecord {
  uint32_t tick = 0;
  std::array<uint32_t, 2 * kFacePlayerWords> words{};
};
std::array<FaceRecord, kFaceTicks>* g_face = nullptr;
int g_face_slot = -1;

void CopyGuest(uint8_t* base, uint32_t addr, uint8_t* out, uint32_t size) {
  if (guest::Plausible(addr) && guest::Plausible(addr + size)) {
    std::memcpy(out, rex::memory::GuestPtr<const uint8_t*>(base, addr), size);
  } else {
    std::memset(out, 0, size);
  }
}
}  // namespace

void RecordStateRing(uint8_t* base, uint32_t tick) {
  if (!REXCVAR_GET(crackdown_coop_diag)) return;
  const uint32_t players = guest::Load32(base, kPlayers);
  if (!guest::Plausible(players)) return;
  std::lock_guard lock(g_state_mutex);
  if (!g_state) g_state = new std::array<StateRecord, kStateTicks>();
  if (g_state_slot >= 0 && (*g_state)[size_t(g_state_slot)].tick == tick) return;
  g_state_slot = (g_state_slot + 1) % kStateTicks;
  StateRecord& r = (*g_state)[size_t(g_state_slot)];
  r.tick = tick;
  uint8_t* out = r.bytes.data();
  for (int p = 0; p < 2; ++p) {
    const uint32_t player = guest::Load32(base, players + 1048 + 4 * p);
    const uint32_t entity = guest::Plausible(player) ? guest::Load32(base, player + 484) : 0;
    r.addr[p] = player;
    r.addr[2 + p] = entity;
    CopyGuest(base, player, out + p * kPlayerBytes, kPlayerBytes);
    CopyGuest(base, entity, out + 2 * kPlayerBytes + p * kEntityBytes, kEntityBytes);
  }
  // Long ring: facing quaternion (+5920..+5932), facing direction (+5712, +5720) and position (+304..+312).
  if (!g_face) g_face = new std::array<FaceRecord, kFaceTicks>();
  g_face_slot = (g_face_slot + 1) % kFaceTicks;
  FaceRecord& fr = (*g_face)[size_t(g_face_slot)];
  fr.tick = tick;
  for (int p = 0; p < 2; ++p) {
    const uint32_t entity = r.addr[2 + p];
    for (int i = 0; i < kFaceEntityWords; ++i) {
      fr.words[size_t(p * kFacePlayerWords + i)] = guest::Plausible(entity) ? guest::Load32(base, entity + kFaceWords[i]) : 0;
    }
    const uint32_t inputs = guest::Load32(base, 0x82E27CB4);
    for (int i = 0; i < kInputWords; ++i) {
      fr.words[size_t(p * kFacePlayerWords + kFaceEntityWords + i)] =
          guest::Plausible(inputs) ? guest::Load32(base, inputs + (p ? 17332u : 15400u) + 4 * i) : 0;
    }
  }
  // Once a second: hashes of both players' camera/facing/position words and input words at this exact point of the
  // step, so comparing the two copies' logs shows the second a player first differs, even without an error 8.
  if (tick % 30 == 0) {
    uint32_t h[4];
    for (int k = 0; k < 4; ++k) {
      const int p = k / 2, from = p * kFacePlayerWords + (k % 2 ? kFaceEntityWords : 0);
      const int count = k % 2 ? kInputWords : kFaceEntityWords;
      uint32_t x = 2166136261u;
      for (int i = 0; i < count; ++i) x = (x ^ fr.words[size_t(from + i)]) * 16777619u;
      h[k] = x;
    }
    REXLOG_INFO("[CAMH] {} P1 {:08X} {:08X} P2 {:08X} {:08X}", tick, h[0], h[1], h[2], h[3]);
  }
}

// File: per record (oldest first) u32 tick, u32 addr[4], then P1 player, P2 player (2048 each), P1 entity,
// P2 entity (8192 each), all little-endian header / raw guest (big-endian) bytes.
void DumpStateRing(uint32_t tick) {
  std::lock_guard lock(g_state_mutex);
  if (!g_state) return;
  const std::string path = fmt::format("logs/statedump_{}.bin", tick);
  FILE* f = std::fopen(path.c_str(), "wb");
  if (!f) return;
  int n = 0;
  for (int i = 1; i <= kStateTicks; ++i) {
    const StateRecord& r = (*g_state)[size_t((g_state_slot + i) % kStateTicks)];
    if (r.tick == 0) continue;
    std::fwrite(&r.tick, 4, 1, f);
    std::fwrite(r.addr, 4, 4, f);
    std::fwrite(r.bytes.data(), 1, r.bytes.size(), f);
    ++n;
  }
  std::fclose(f);
  REXLOG_WARN("[STATEDUMP] {} steps of both players' state written to {}", n, path);
  // Long ring file: per record (oldest first) u32 tick, then P1 then P2: kFaceWords (13) and 32 input words each.
  if (g_face) {
    const std::string face_path = fmt::format("logs/facering_{}.bin", tick);
    if (FILE* ff = std::fopen(face_path.c_str(), "wb")) {
      for (int i = 1; i <= kFaceTicks; ++i) {
        const FaceRecord& r = (*g_face)[size_t((g_face_slot + i) % kFaceTicks)];
        if (r.tick == 0) continue;
        std::fwrite(&r.tick, 4, 1, ff);
        std::fwrite(r.words.data(), 4, r.words.size(), ff);
      }
      std::fclose(ff);
      REXLOG_WARN("[STATEDUMP] facing ring written to {}", face_path);
    }
  }
}
}  // namespace crackdown

// Stall-frame check: a frame whose tick did not advance must not change either player's facing (entity +5920..+5932,
// a quaternion about the vertical axis), facing direction (+5712, +5720) or position (+304..+312). Stall frames fall
// on different frames on each copy, so any such change makes the copies drift apart. Called at each frame start.
namespace crackdown {
namespace {
struct FrameWatch {
  uint32_t tick = 0;
  uint32_t entity = 0;
  std::array<uint32_t, 8> bits{};
};
std::array<FrameWatch, 2> g_watch{};
uint64_t g_frames = 0, g_stall_frames = 0, g_stall_changes = 0;
int g_stall_logged = 0;
constexpr uint32_t kWatched[8] = {5880, 5884, 5924, 5932, 5712, 5720, 304, 312};
int64_t g_last_frame_ns = 0, g_max_frame_ns = 0;
uint64_t g_hitches = 0;  // frames longer than 40 ms (co-op runs 33.3 ms frames)
}  // namespace

void StallFrameCheck(uint8_t* base) {
  if (!REXCVAR_GET(crackdown_coop_diag)) return;
  if (guest::Load32(base, Layout().coop_session) == 0) return;
  const uint32_t timing = guest::Load32(base, Layout().timing_object);
  const uint32_t players = guest::Load32(base, kPlayers);
  if (!guest::Plausible(timing) || !guest::Plausible(players)) return;
  const uint32_t tick = guest::Load32(base, timing + 16);
  ++g_frames;
  const int64_t now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                             std::chrono::steady_clock::now().time_since_epoch()).count();
  if (g_last_frame_ns) {
    const int64_t interval = now_ns - g_last_frame_ns;
    if (interval > 40'000'000) ++g_hitches;
    g_max_frame_ns = std::max(g_max_frame_ns, interval);
  }
  g_last_frame_ns = now_ns;
  bool stall_counted = false;
  for (int p = 0; p < 2; ++p) {
    const uint32_t player = guest::Load32(base, players + 1048 + 4 * p);
    const uint32_t entity = guest::Plausible(player) ? guest::Load32(base, player + 484) : 0;
    FrameWatch now{tick, entity, {}};
    if (guest::Plausible(entity)) {
      for (int i = 0; i < 8; ++i) now.bits[size_t(i)] = guest::Load32(base, entity + kWatched[i]);
    }
    FrameWatch& last = g_watch[size_t(p)];
    if (last.entity == entity && guest::Plausible(entity) && last.tick == tick) {
      if (!stall_counted) { ++g_stall_frames; stall_counted = true; }
      for (int i = 0; i < 8; ++i) {
        if (now.bits[size_t(i)] != last.bits[size_t(i)]) {
          ++g_stall_changes;
          if (g_stall_logged++ < 200) {
            REXLOG_WARN("[STALLMOVE] tick {}: P{} entity +{} changed {:08X} -> {:08X} ({} -> {}) in a frame without a tick",
                        tick, p + 1, kWatched[i], last.bits[size_t(i)], now.bits[size_t(i)],
                        std::bit_cast<float>(last.bits[size_t(i)]), std::bit_cast<float>(now.bits[size_t(i)]));
          }
        }
      }
    }
    last = now;
  }
  if (g_frames % 900 == 0) {
    REXLOG_INFO("[STALLMOVE] {} frames, {} without a tick, {} watched changes in those; {} frames over 40 ms, longest "
                "{:.1f} ms in the last 900",
                g_frames, g_stall_frames, g_stall_changes, g_hitches, double(g_max_frame_ns) * 1e-6);
    g_max_frame_ns = 0;
  }
}
}  // namespace crackdown

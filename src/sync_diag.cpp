// Diagnostic for co-op stalls: both copies freeze on the same tick with every packet delivered and the worlds still
// identical. cSyncManager::CanAdvance (TU6 sub_824BCB20, r3 = manager) only advances tick G when the local list
// (+52) and the remote list (+72) each hold an entry for frame G - delay (+8 byte) whose link (+0) is either null or
// the entry for the frame before it. A codegen midasm hook after `mr r31,r3` records the manager on every call and:
//  - logs when the tick moves by more than one between calls (a skipped frame breaks the chain for good),
//  - logs both lists (frame, linked frame) once the same tick has been refused for 2 s.
// List entries: +0 link, +4 next, +8 frame, +12 time.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>

#include <fmt/format.h>
#include <rex/logging.h>
#include <rex/ppc.h>
#include <rex/system/kernel_state.h>

#include "guest_layout.h"
#include "guest_memory.h"

namespace {

constexpr uint32_t kTickOffset = 16;
constexpr uint32_t kDelayOffset = 8;
constexpr uint32_t kLocalList = 52;
constexpr uint32_t kRemoteList = 72;
constexpr int kMaxEntries = 24;

std::mutex g_mutex;
uint32_t g_last_tick = 0;
uint32_t g_stuck_tick = 0;
std::chrono::steady_clock::time_point g_stuck_since{};
bool g_stuck_logged = false;
uint64_t g_calls = 0;

// Entry pools (sub_824BC148 takes manager+44 or +64, then the pool pointer at +4 of that): a ring of entry pointers
// with +4 capacity and +8 entries handed out. Code 7 is reported when an allocation finds it empty.
std::chrono::steady_clock::time_point g_last_pool_log{};

int ListLength(uint8_t* base, uint32_t head) {
  int n = 0;
  for (uint32_t node = head; crackdown::guest::Plausible(node) && n < 1000; ++n) {
    node = crackdown::guest::Load32(base, node + 4);
  }
  return n;
}

std::string PoolState(uint8_t* base, uint32_t manager) {
  std::string text;
  for (uint32_t holder : {manager + 48, manager + 68}) {
    const uint32_t pool = crackdown::guest::Load32(base, holder);
    if (crackdown::guest::Plausible(pool)) {
      text += fmt::format(" pool+{}: {}/{} in use", holder - manager - 4, crackdown::guest::Load32(base, pool + 8),
                          crackdown::guest::Load32(base, pool + 4));
    }
  }
  text += fmt::format(" | lists local {} remote {}", ListLength(base, crackdown::guest::Load32(base, manager + 52)),
                      ListLength(base, crackdown::guest::Load32(base, manager + 72)));
  return text;
}

std::string DumpList(uint8_t* base, uint32_t head) {
  std::string text;
  uint32_t node = head;
  for (int i = 0; i < kMaxEntries && crackdown::guest::Plausible(node); ++i) {
    const uint32_t frame = crackdown::guest::Load32(base, node + 8);
    const uint32_t link = crackdown::guest::Load32(base, node);
    const uint32_t linked = crackdown::guest::Plausible(link) ? crackdown::guest::Load32(base, link + 8) : 0xFFFFFFFF;
    text += linked == 0xFFFFFFFF ? fmt::format(" {}", frame) : fmt::format(" {}<{}", frame, linked);
    node = crackdown::guest::Load32(base, node + 4);
  }
  if (crackdown::guest::Plausible(node)) {
    text += " ...";
  }
  return text.empty() ? " (empty)" : text;
}

}  // namespace

void crackdown_sync_advance_diag(PPCRegister& manager_register) {
  using namespace crackdown;
  uint8_t* base = rex::system::kernel_state()->memory()->virtual_membase();
  const uint32_t manager = uint32_t(manager_register.u64);
  const uint32_t timing = guest::Load32(base, Layout().timing_object);
  if (!guest::Plausible(manager) || !guest::Plausible(timing)) {
    return;
  }
  const uint32_t tick = guest::Load32(base, timing + kTickOffset);
  // Input delay: the title runs co-op with 1 tick, so any frame-time jitter between the two machines leaves a frame
  // without the remote input; that frame renders without a sim step, but the crowd job (sub_823F35E8) still runs, an
  // extra crowd update on one copy only ([CROWDRUN]) -> crowd drift -> error 8. 4 ticks (133 ms) of slack absorbs the
  // jitter. Set at tick 0 on both copies, before any tick needs a frame (sub_824BCB20 advances freely while tick <
  // delay), so both apply it from the same tick.
  constexpr uint8_t kCoopInputDelay = 4;
  if (tick == 0 && guest::Load8(base, manager + kDelayOffset) < kCoopInputDelay) {
    base[manager + kDelayOffset] = kCoopInputDelay;
    REXLOG_INFO("[SYNC] co-op input delay set to {} ticks", kCoopInputDelay);
  }
  const uint32_t delay = guest::Load8(base, manager + kDelayOffset);
  const auto now = std::chrono::steady_clock::now();

  std::lock_guard lock(g_mutex);
  ++g_calls;
  if (g_last_tick != 0 && tick > g_last_tick + 1) {
    REXLOG_WARN("[SYNC] tick jumped {} -> {} (+{}) between advance checks; local:{} remote:{}", g_last_tick, tick,
                tick - g_last_tick, DumpList(base, guest::Load32(base, manager + kLocalList)),
                DumpList(base, guest::Load32(base, manager + kRemoteList)));
  }
  g_last_tick = tick;

  if (now - g_last_pool_log > std::chrono::seconds(20)) {
    g_last_pool_log = now;
    REXLOG_INFO("[SYNC] tick {}:{}", tick, PoolState(base, manager));
  }

  if (tick != g_stuck_tick) {
    if (g_stuck_logged) {
      REXLOG_INFO("[SYNC] advancing again at tick {}", tick);
    }
    g_stuck_tick = tick;
    g_stuck_since = now;
    g_stuck_logged = false;
    return;
  }
  if (!g_stuck_logged && now - g_stuck_since > std::chrono::seconds(2)) {
    g_stuck_logged = true;
    REXLOG_WARN("[SYNC] stuck at tick {} (needs frame {}, delay {}) for 2 s;{}; local:{} remote:{}", tick,
                tick >= delay ? tick - delay : 0, delay, PoolState(base, manager), DumpList(base, guest::Load32(base, manager + kLocalList)),
                DumpList(base, guest::Load32(base, manager + kRemoteList)));
  }
}

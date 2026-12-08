// Co-op stall fix: a one-sided "not ready" frame broke the lockstep chain for good.
//
// cSyncManager's per-step wait (TU6 sub_824BCC68) and its local-input recorder (sub_824BD220) both start with
// sub_824B9060, which is true only while exactly two session players (session list at [0x82E7B33C] + 700) report
// ready (state +40 == 5, or flag +83). When it is false the wait returns at once and the recorder records nothing,
// yet the simulation step still runs and the tick advances. In co-op that happened on one copy for a frame or two
// (observed: copy B at tick 25792 holding local frames only to 25790 while copy A held 25792), leaving a hole in
// B's local list. CanAdvance needs each frame to link to the one before it, so both copies then waited forever,
// the 10 s watchdog fired and one copy quit ("Connection to other player lost").
//
// Fix: codegen midasm hooks right after each `bl 0x824b9060` (before `clrlwi r11,r3,24`). While a co-op session
// is live and both players are still in the session list, a "not ready" answer is treated as ready, so the copy
// keeps recording its input and waiting for the other's frames like every other step. A player really leaving
// drops out of the list (count != 2) and the original answer stands. sub_824B9060 has no other callers.

#include <atomic>
#include <chrono>
#include <cstdint>

#include <rex/logging.h>
#include <rex/ppc.h>
#include <rex/system/kernel_state.h>

#include "guest_layout.h"
#include "guest_memory.h"

namespace {

constexpr uint32_t kSessionGlobal = 0x82E7B33C;  // TU6, the pointer sub_824B9060's callers pass in r3
constexpr uint32_t kPlayerListOffset = 700;
constexpr uint32_t kNextOffset = 4;

std::atomic<uint64_t> g_bridged{0};
std::atomic<int64_t> g_last_log_ms{0};

int SessionPlayers(uint8_t* base) {
  using crackdown::guest::Load32;
  using crackdown::guest::Plausible;
  const uint32_t session = Load32(base, kSessionGlobal);
  if (!Plausible(session)) {
    return 0;
  }
  int count = 0;
  for (uint32_t node = Load32(base, session + kPlayerListOffset); Plausible(node) && count < 16; ++count) {
    node = Load32(base, node + kNextOffset);
  }
  return count;
}

void Bridge(PPCRegister& ready, const char* where) {
  if (ready.u32 != 0) {
    return;
  }
  uint8_t* base = rex::system::kernel_state()->memory()->virtual_membase();
  if (crackdown::guest::Load32(base, crackdown::Layout().coop_session) == 0 || SessionPlayers(base) != 2) {
    return;
  }
  ready.u64 = 1;
  const uint64_t n = ++g_bridged;
  const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now().time_since_epoch())
                          .count();
  int64_t prev = g_last_log_ms.load(std::memory_order_relaxed);
  if (now - prev >= 2000 && g_last_log_ms.compare_exchange_strong(prev, now)) {
    REXLOG_INFO("[SYNC] co-op readiness flicker bridged in {} ({} times so far)", where, n);
  }
}

}  // namespace

void crackdown_coop_ready_wait(PPCRegister& ready) { Bridge(ready, "step wait"); }
void crackdown_coop_ready_record(PPCRegister& ready) { Bridge(ready, "input recorder"); }

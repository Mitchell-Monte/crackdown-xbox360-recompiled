// Diagnostic: logs every co-op network error the game raises. cCWSystemLink::ReportError (TU6 sub_82406A78, r4 =
// error code) is where cSyncManager's watchdog (codes 0/1, "not responding"), its entry pool (7 when empty), the
// input recorder (5) and the rest report a broken session; the error screen then relaunches the title, which the
// port shows as the game closing. The hook on it (NetworkErrorRaised, online_net_hooks.cpp) logs the code with the guest call chain
// (lr = the caller, then saved LRs through the stack back chain) and the current tick.

#include <array>
#include <cstdint>
#include <string>

#include <format>
#include <rex/logging/log_category.h>
#include <rex/ppc/context.h>

#include "guest_layout.h"
#include "guest_memory.h"

namespace crackdown {
void DumpChecksumItems();
void DumpPositionSums();
void DumpCrowdRing();
void DumpStateRing(uint32_t tick);
void LogNetError(uint8_t* base, uint32_t code, uint32_t link, uint32_t stack);
}

namespace {
std::array<uint32_t, 32> g_code_counts{};
bool g_dumped = false;
}  // namespace

void crackdown::LogNetError(uint8_t* base, uint32_t code, uint32_t link, uint32_t stack) {
  using namespace crackdown;
  // The session keeps re-reporting once broken (code 3 every step): log the first few of each code, then 1 in 300.
  const uint32_t n = code < g_code_counts.size() ? ++g_code_counts[code] : 1;
  if (n > 5 && n % 300 != 0) {
    return;
  }
  if (code == 8 && !g_dumped) {
    g_dumped = true;
    DumpChecksumItems();
    DumpPositionSums();
    DumpCrowdRing();
    const uint32_t timing = guest::Load32(base, Layout().timing_object);
    DumpStateRing(guest::Plausible(timing) ? guest::Load32(base, timing + 16) : 0);
  }
  std::string chain = std::format(" {:08X}", link);
  uint32_t sp = stack;
  for (int i = 0; i < 6 && guest::Plausible(sp); ++i) {
    const uint32_t back = guest::Load32(base, sp);
    if (!guest::Plausible(back) || back <= sp || back - sp > 0x10000 || (back & 0xFFFF) == 0) {
      break;
    }
    const uint32_t lr = guest::Load32(base, back - 8);
    if (lr < 0x82000000u || lr >= 0x83000000u) {
      break;
    }
    chain += std::format(" {:08X}", lr);
    sp = back;
  }
  const uint32_t timing = guest::Load32(base, Layout().timing_object);
  const uint32_t tick = guest::Plausible(timing) ? guest::Load32(base, timing + 16) : 0;
  REXLOG_WARN("[NETERROR] co-op error code {} at tick {} (co-op session {}), reported via{}", code, tick,
              guest::Load32(base, Layout().coop_session) ? "live" : "none", chain);
}

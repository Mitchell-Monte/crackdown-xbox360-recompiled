// Diagnostic: which code paths build vehicles. A codegen midasm hook after `mflr r12` at the start of the
// vehicle constructor (TU6 sub_82515238) records the return addresses up the guest stack (r12 = the caller,
// then the saved LR of each frame through the back chain) and logs every new chain once, plus a count summary
// every 30 s while vehicles are being built. Used to find the traffic spawner.

#include <array>
#include <chrono>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>

#include <fmt/format.h>
#include <rex/logging.h>
#include <rex/ppc.h>
#include <rex/system/kernel_state.h>

#include "guest_memory.h"

namespace {

constexpr int kDepth = 7;
using Chain = std::array<uint32_t, kDepth>;

std::mutex g_mutex;
std::map<Chain, uint64_t> g_chains;
std::chrono::steady_clock::time_point g_last_summary{};

std::string Format(const Chain& chain) {
  std::string text;
  for (uint32_t address : chain) {
    if (!address) {
      break;
    }
    text += fmt::format(" {:08X}", address);
  }
  return text;
}

bool CodeAddress(uint32_t address) { return address >= 0x82000000u && address < 0x83000000u; }

}  // namespace

void crackdown_vehicle_spawn_log(PPCRegister& link, PPCRegister& stack) {
  uint8_t* base = rex::system::kernel_state()->memory()->virtual_membase();
  Chain chain{};
  chain[0] = uint32_t(link.u64);
  uint32_t sp = uint32_t(stack.u64);
  for (int i = 1; i < kDepth; ++i) {
    if (!crackdown::guest::Plausible(sp)) {
      break;
    }
    const uint32_t back = crackdown::guest::Load32(base, sp);
    if (!crackdown::guest::Plausible(back) || back <= sp || back - sp > 0x10000 || (back & 0xFFFF) == 0) {
      break;
    }
    const uint32_t lr = crackdown::guest::Load32(base, back - 8);
    if (!CodeAddress(lr)) {
      break;
    }
    chain[i] = lr;
    sp = back;
  }

  std::lock_guard lock(g_mutex);
  const uint64_t count = ++g_chains[chain];
  if (count == 1) {
    REXLOG_INFO("[VEHICLE] new spawn path #{}:{}", g_chains.size(), Format(chain));
  }
  const auto now = std::chrono::steady_clock::now();
  if (now - g_last_summary > std::chrono::seconds(30)) {
    g_last_summary = now;
    for (const auto& [path, n] : g_chains) {
      REXLOG_INFO("[VEHICLE] {} built via{}", n, Format(path));
    }
  }
}

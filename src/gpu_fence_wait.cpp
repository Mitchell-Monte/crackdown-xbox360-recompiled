// The Direct3D GPU waits block on the word they poll instead of spinning; the command processor wakes them when it
// writes guest memory (patches 0033 and 0069).

#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <string>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#elif defined(__linux__)
#include <cerrno>
#include <ctime>
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

#include <format>
#include <rex/ppc/hook.h>
#include <rex/logging/log_category.h>
#include <rex/kernel/heap.h>
#include <rex/kernel/thread_state.h>
#include <rex/memory/mapped_ptr.h>

#include "guest_hooks.h"
#include "guest_layout.h"
#include "guest_stop.h"

#if defined(_WIN32) || defined(__linux__)

namespace {

// The poll is the function every Direct3D GPU wait calls: (wait): the wait's first word is the device, its word at +20 the
// time base when the wait began, and the caller checks its own condition after each poll. The callers that wait on a
// word of the GPU writeback block at device+10768 block on it; the others keep the guest's own polling.
constexpr uint32_t kDeviceWritebackOffset = 10768;
constexpr uint32_t kDeviceFlagsOffset = 10813;
constexpr uint8_t kDeviceStoppedFlag = 4;
constexpr uint32_t kWaitStartOffset = 20;
// Blocks that ended by timeout with the word already changed before a site's blocking is given up.
constexpr uint32_t kMissedWakeLimit = 8;

struct PollSite {
  const char* name;
  uint32_t return_address;
  bool blocks;
  uint32_t word_offset;
  // Upper bound on one block, for writers that do not wake the waiter.
  uint32_t timeout_ms;
};

// fence: the fence written by EVENT_WRITE_SHD. ring_space: the read pointer the command processor writes back
// (VdEnableRingBufferRPtrWriteBack gets block+60). ring_progress: the progress word at block+4. swap_throttle and
// resource wait on words the CPU writes. return_address is where each site's call to the poll returns.
constexpr size_t kSiteCount = 5;
const std::array<PollSite, kSiteCount>& Sites() {
  static const std::array<PollSite, kSiteCount> sites = {{
      {"fence", crackdown::Layout().gpu_wait_returns[0], true, 0, 2},
      {"ring_space", crackdown::Layout().gpu_wait_returns[1], true, 60, 1},
      {"ring_progress", crackdown::Layout().gpu_wait_returns[2], true, 4, 1},
      {"swap_throttle", crackdown::Layout().gpu_wait_returns[3], false, 0, 0},
      {"resource", crackdown::Layout().gpu_wait_returns[4], false, 0, 0},
  }};
  return sites;
}
constexpr size_t kOtherSite = kSiteCount;
constexpr size_t kRingProgressSite = 2;

struct alignas(64) SiteState {
  std::atomic<bool> blocking{true};
  std::atomic<uint32_t> missed_wakes{0};
};
SiteState g_site_state[kSiteCount];

struct WaitState {
  uint32_t object = 0;
  uint32_t device = 0;
  uint32_t start = 0;
  uint32_t block = 0;
  const uint32_t* word = nullptr;
  const uint32_t* guest_word = nullptr;
  uint32_t seen = 0;
};
thread_local WaitState t_wait;

size_t SiteIndex(uint32_t return_address) {
  for (size_t i = 0; i < kSiteCount; ++i) {
    if (Sites()[i].return_address == return_address) {
      return i;
    }
  }
  return kOtherSite;
}

uint32_t LoadGuest32(uint8_t* base, uint32_t address) {
  uint32_t value = 0;
  std::memcpy(&value, rex::memory::GuestPtr<const uint8_t*>(base, address), sizeof(value));
  return std::byteswap(value);
}

uint32_t LoadWord(const uint32_t* word) {
  return __atomic_load_n(word, __ATOMIC_ACQUIRE);
}

bool DeviceStopped(uint8_t* base, uint32_t device) {
  return *rex::memory::GuestPtr<const uint8_t*>(base, device + kDeviceFlagsOffset) & kDeviceStoppedFlag;
}

// Both views are the same pages; a difference that outlasts one re-read means the physical
// address is not the one the guest reads.
bool ViewsAgree(const uint32_t* physical_word, const uint32_t* guest_word) {
  const uint32_t physical = LoadWord(physical_word);
  return LoadWord(guest_word) == physical || LoadWord(physical_word) != physical;
}

void DisableBlocking(size_t site, const char* reason) {
  if (g_site_state[site].blocking.exchange(false, std::memory_order_relaxed)) {
    REXLOG_WARN("GPU wait {}: blocking disabled ({}), the guest polls again", Sites()[site].name, reason);
  }
}

// The command processor stores to and wakes physical_membase + (address & 0x1FFFFFFF), where address
// is the hardware form of the guest address that the guest emits into the packet.
bool ResolveWaitWord(uint8_t* base, uint32_t device, uint32_t word_offset, WaitState& wait) {
  if (!device || DeviceStopped(base, device)) {
    return false;
  }
  const uint32_t block = LoadGuest32(base, device + kDeviceWritebackOffset);
  if (!block || (block & 3)) {
    return false;
  }
  const rex::kernel::ThreadState* thread = rex::kernel::ThreadState::Get();
  const rex::kernel::GuestAddressSpace* memory = thread ? thread->GetAddressSpace() : nullptr;
  if (!memory) {
    return false;
  }
  const uint32_t address = block + word_offset;
  const uint32_t physical = (address & 0x1FFFFFFF) + ((((address >> 20) & 0xFFF) + 512) & 0x1000);
  wait.word = memory->TranslatePhysical<const uint32_t*>(physical);
  wait.guest_word = rex::memory::GuestPtr<const uint32_t*>(base, address);
  wait.device = device;
  wait.block = block;
  return ViewsAgree(wait.word, wait.guest_word);
}

enum class WaitOutcome { kReturned, kTimedOut, kFailed };

// Returns at once if the word no longer holds `undesired`; the comparison and the sleep are one
// atomic step, so a store between the caller's read and the sleep is never slept through.
WaitOutcome WaitWhileEqual(const uint32_t* word, uint32_t undesired, uint32_t timeout_ms) {
#if defined(_WIN32)
  if (WaitOnAddress(const_cast<uint32_t*>(word), &undesired, sizeof(undesired), timeout_ms)) {
    return WaitOutcome::kReturned;
  }
  return GetLastError() == ERROR_TIMEOUT ? WaitOutcome::kTimedOut : WaitOutcome::kFailed;
#else
  const timespec timeout = {0, long(timeout_ms) * 1000000L};
  if (syscall(SYS_futex, word, FUTEX_WAIT_PRIVATE, undesired, &timeout, nullptr, 0) == 0) {
    return WaitOutcome::kReturned;
  }
  switch (errno) {
    case EAGAIN:
    case EINTR:
      return WaitOutcome::kReturned;
    case ETIMEDOUT:
      return WaitOutcome::kTimedOut;
    default:
      return WaitOutcome::kFailed;
  }
#endif
}

void BlockUntilWordWritten(size_t site, WaitState& wait) {
  const WaitOutcome outcome = WaitWhileEqual(wait.word, wait.seen, Sites()[site].timeout_ms);
  const uint32_t current = LoadWord(wait.word);
  if (outcome == WaitOutcome::kFailed) {
    DisableBlocking(site, "wait failed");
  } else if (!ViewsAgree(wait.word, wait.guest_word)) {
    DisableBlocking(site, "the guest reads another address");
  }
  SiteState& state = g_site_state[site];
  if (outcome == WaitOutcome::kTimedOut) {
    if (current != wait.seen &&
        state.missed_wakes.fetch_add(1, std::memory_order_relaxed) + 1 >= kMissedWakeLimit) {
      DisableBlocking(site, "its writer does not wake it");
    }
  } else if (outcome == WaitOutcome::kReturned && current != wait.seen) {
    state.missed_wakes.store(0, std::memory_order_relaxed);
  }
  wait.seen = current;
}

}  // namespace

void crackdown::hooks::GpuFence(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  ThrowIfStopRequested(ctx);
  t_wait = {};
  original(ctx, base);
  t_wait = {};
}

// Returns nonzero while the wait should go on. The first call for a wait only reads the word, so a block always
// follows a check of the word by the guest.
namespace {

// A GPU wait that lasts this long is a stall: it is logged once with the words it waits on, to tell a command
// processor that is out of work from one that is stuck before the word is written.
constexpr auto kStallLogAfter = std::chrono::seconds(2);

struct StallWatch {
  uint32_t object = 0;
  uint32_t start = 0;
  std::chrono::steady_clock::time_point began{};
  bool logged = false;
};
thread_local StallWatch t_stall;

// The ring position and lap the current ring_progress wait (TU6 sub_82743A10) waits for, for the stall log.
thread_local uint32_t t_progress_position = 0;
thread_local uint32_t t_progress_lap = 0;

// Device fields of the command ring and its deferred-submit state (TU6 offsets), for the stall log.
constexpr uint32_t kRingFields[] = {48,    52,    56,    10812, 10824, 10872, 12944, 12948, 13000, 13004,
                                    13008, 13012, 13140, 14520, 14524, 14528, 14532, 14536, 14540, 14544,
                                    14548, 14552, 14556, 14560, 21156, 21296};

std::string RingState(uint8_t* base, uint32_t device) {
  std::string out;
  for (const uint32_t offset : kRingFields) {
    out += std::format(" +{}={:08X}", offset, LoadGuest32(base, device + offset));
  }
  // The last primary ring entries before the write index (each kick is a 3-word INDIRECT_BUFFER).
  const uint32_t ring = LoadGuest32(base, device + 14520);
  const uint32_t mask = LoadGuest32(base, device + 14524);
  const uint32_t write = LoadGuest32(base, device + 10824);
  if (ring && mask && mask < 0x10000) {
    out += " | primary tail";
    for (uint32_t back = 12; back > 0; --back) {
      out += std::format(" {:08X}", LoadGuest32(base, ring + ((write - back) & mask) * 4));
    }
  }
  // The CPU callback scratch mirror (0x578 CPU mask, 0x57C callback, 0x57D argument) and the six deferred-submit
  // runner contexts (device + 11200 + 56 * CPU: list, generation, ..., event at +32).
  const uint32_t scratch = LoadGuest32(base, device + 10772);
  if (scratch && !(scratch & 3)) {
    out += std::format(" | scratch {:08X} {:08X} {:08X}", LoadGuest32(base, scratch), LoadGuest32(base, scratch + 16),
                       LoadGuest32(base, scratch + 20));
  }
  out += std::format(" | +10904={:08X} runners", LoadGuest32(base, device + 10904));
  for (uint32_t cpu = 0; cpu < 6; ++cpu) {
    const uint32_t runner = device + 11200 + 56 * cpu;
    out += std::format(" [{}] {:08X} {:08X} ev {:08X} {:08X}", cpu, LoadGuest32(base, runner), LoadGuest32(base, runner + 4),
                       LoadGuest32(base, runner + 32), LoadGuest32(base, runner + 36));
  }
  return out;
}

// Ring wrap onto drawn but unmarked data (TU6). The data allocator (sub_82743CD0 -> sub_82743AC8) hands out ring space in
// laps and, before reusing the previous lap's space, waits (sub_82743A10) for the progress word at writeback + 4. Only
// a kick writes it (KickOff, sub_82744538, ends each kicked segment with an EVENT_WRITE_SHD of its own ring position
// and lap). A tiled frame does not kick: its segments go to the deferred-submit list (device + 13000) that the runner
// thread (sub_82757470, state at device + 10816) replays per tile, and those segments carry no progress write. At crowd
// 2000 one tiled frame's data could fill the whole 7 MB ring (soak 10), or two in a row could (soak 11), so the
// allocator waited for previous-lap space the GPU had long finished, behind a progress mark only the next kick, still
// in the waiting thread's own unkicked commands, would write: every GPU wait after it waited forever. Kicking those
// commands from inside the allocation is not safe (the caller may be mid-packet: it split a callback packet and the
// command processor read garbage). Instead, when the command processor has executed every kicked entry (its written-
// back read index has no INDIRECT_BUFFER left before the ring write index) and the runner is idle with no list pending, everything kicked has been
// consumed; space the allocator must not reuse (unkicked commands, a tiled frame's reservation) it already refuses on
// its own. So the progress word is set as the GPU would have written it (tested by hand on a frozen copy: it ran on).
constexpr uint32_t kRunnerState = 10816;  // sub_82757280's state: +0 lock, +48 nesting, +88 pending list (= +10904)
constexpr auto kIdleReleaseAfter = std::chrono::milliseconds(20);
constexpr uint32_t kTiledReservation = 12944;  // nonzero while a tiled frame records into the deferred list
thread_local bool t_in_progress_wait = false;
std::atomic<uint32_t> g_idle_releases{0};

bool ProgressReached(uint32_t progress, uint32_t position, uint32_t lap) {
  const uint32_t behind = (lap - progress) & 3;
  return behind == 0 || (behind == 1 && position <= (progress & ~3u));
}

void ReleaseIdleRingSpace(uint8_t* base, uint32_t device) {
  if (!t_in_progress_wait || !device || DeviceStopped(base, device)) return;
  const uint32_t block = LoadGuest32(base, device + kDeviceWritebackOffset);
  if (!block || (block & 3)) return;
  const uint32_t progress = LoadGuest32(base, block + 4);
  if (ProgressReached(progress, t_progress_position, t_progress_lap)) return;
  const uint32_t mask = LoadGuest32(base, device + 14524);
  if (!mask || mask >= 0x10000) return;
  // The command processor has run every kicked buffer when no INDIRECT_BUFFER is left between its written-back read
  // index and the ring write index. The runner leaves its last bin select (SET_BIN_SELECT 0xFFFFFFFF) there unkicked
  // after a tiled replay; a state packet writes no progress.
  const uint32_t ring = LoadGuest32(base, device + 14520);
  const uint32_t write = LoadGuest32(base, device + 10824) & mask;
  if (!ring) return;
  for (uint32_t i = LoadGuest32(base, block + 60) & mask, steps = 0; i != write; i = (i + 1) & mask) {
    if (++steps > 64 || LoadGuest32(base, ring + i * 4) == 0xC0013F00) return;
  }
  const uint32_t runner = device + kRunnerState;
  if (LoadGuest32(base, runner) != 0 || LoadGuest32(base, runner + 48) != 0 || LoadGuest32(base, runner + 88) != 0) {
    return;  // the runner is replaying a list or has one pending
  }
  // Outside a tiled frame everything before the first unkicked byte (device + 14552) is consumed, so the release
  // covers the rest of that lap and the waits after this one go through at once. During a tiled frame the deferred
  // list's data is not kicked yet either: only the previous-lap position this wait needs is released.
  const uint32_t lap = LoadGuest32(base, device + 14544);
  const uint32_t position = LoadGuest32(base, device + 14540);
  const uint32_t unkicked = LoadGuest32(base, device + 14552);
  uint32_t released = ((t_progress_position + 3) & ~3u) | ((t_progress_lap - 1) & 3);
  if (LoadGuest32(base, device + kTiledReservation) == 0 && unkicked && !(unkicked & 3)) {
    const uint32_t whole = unkicked | ((unkicked <= position ? lap : lap - 1) & 3);
    if (ProgressReached(whole, t_progress_position, t_progress_lap)) released = whole;
  }
  __atomic_store_n(rex::memory::GuestPtr<uint32_t*>(base, block + 4), std::byteswap(released), __ATOMIC_RELEASE);
  const uint32_t count = g_idle_releases.fetch_add(1, std::memory_order_relaxed) + 1;
  if (count <= 5 || count % 100 == 0) {
    REXLOG_INFO("[GPUWRAP] GPU idle with the allocator waiting for {:08X} lap {}: progress {:08X} -> {:08X} ({} times)",
                t_progress_position, t_progress_lap & 3, progress, released, count);
  }
}

void WatchForStall(uint8_t* base, size_t site, uint32_t object, bool waiting) {
  StallWatch& watch = t_stall;
  if (!waiting) {
    watch = {};
    return;
  }
  const uint32_t start = LoadGuest32(base, object + kWaitStartOffset);
  const auto now = std::chrono::steady_clock::now();
  if (watch.object != object || watch.start != start) {
    watch = {object, start, now, false};
    return;
  }
  if (site == kRingProgressSite && now - watch.began >= kIdleReleaseAfter) {
    ReleaseIdleRingSpace(base, LoadGuest32(base, object));
  }
  if (watch.logged || now - watch.began < kStallLogAfter) {
    return;
  }
  watch.logged = true;
  const uint32_t device = LoadGuest32(base, object);
  const uint32_t block = device ? LoadGuest32(base, device + kDeviceWritebackOffset) : 0;
  std::array<uint32_t, 8> wait_words{};
  for (size_t i = 0; i < wait_words.size(); ++i) {
    wait_words[i] = LoadGuest32(base, object + uint32_t(i * 4));
  }
  std::array<uint32_t, 16> block_words{};
  if (block && !(block & 3)) {
    for (size_t i = 0; i < block_words.size(); ++i) {
      block_words[i] = LoadGuest32(base, block + uint32_t(i * 4));
    }
  }
  REXLOG_ERROR(
      "[GPUSTALL] {} wait over {} s: object {:08X} device {:08X} stopped {} writeback {:08X} | wait {:08X} {:08X} "
      "{:08X} {:08X} {:08X} {:08X} {:08X} {:08X} | block +0 {:08X} +4 {:08X} +8 {:08X} +12 {:08X} +16 {:08X} "
      "+20 {:08X} +24 {:08X} +28 {:08X} +32 {:08X} +36 {:08X} +40 {:08X} +44 {:08X} +48 {:08X} +52 {:08X} "
      "+56 {:08X} +60 {:08X} | blocking {}",
      Sites()[site].name, kStallLogAfter.count(), object, device, device ? DeviceStopped(base, device) : false,
      block, wait_words[0], wait_words[1], wait_words[2], wait_words[3], wait_words[4], wait_words[5],
      wait_words[6], wait_words[7], block_words[0], block_words[1], block_words[2], block_words[3],
      block_words[4], block_words[5], block_words[6], block_words[7], block_words[8], block_words[9],
      block_words[10], block_words[11], block_words[12], block_words[13], block_words[14], block_words[15],
      g_site_state[site].blocking.load(std::memory_order_relaxed));
  if (device) {
    REXLOG_ERROR("[GPUSTALL] waits for position {:08X} lap {} | ring{}", t_progress_position, t_progress_lap & 3,
                 RingState(base, device));
  }
}

}  // namespace

void crackdown::hooks::GpuPoll(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  ThrowIfStopRequested(ctx);
  const uint32_t object = ctx.r3.u32;
  const size_t site = SiteIndex(uint32_t(ctx.lr));
  original(ctx, base);
  if (site != kOtherSite) {
    WatchForStall(base, site, object, ctx.r3.u32 != 0);
  }
  if (site == kOtherSite || !Sites()[site].blocks || !ctx.r3.u32 ||
      !g_site_state[site].blocking.load(std::memory_order_relaxed)) {
    return;
  }
  WaitState& wait = t_wait;
  const uint32_t device = LoadGuest32(base, object);
  const uint32_t start = LoadGuest32(base, object + kWaitStartOffset);
  if (!wait.word || wait.object != object || wait.device != device || wait.start != start) {
    wait = {};
    if (!ResolveWaitWord(base, device, Sites()[site].word_offset, wait)) {
      wait = {};
      return;
    }
    wait.object = object;
    wait.start = start;
    wait.seen = LoadWord(wait.word);
    return;
  }
  if (DeviceStopped(base, device) || LoadGuest32(base, device + kDeviceWritebackOffset) != wait.block) {
    wait = {};
    return;
  }
  const uint32_t current = LoadWord(wait.word);
  if (current != wait.seen) {
    wait.seen = current;
    return;
  }
  BlockUntilWordWritten(site, wait);
}

void crackdown::hooks::RingProgressWait(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  t_progress_position = ctx.r4.u32;
  t_progress_lap = ctx.r5.u32;
  t_in_progress_wait = true;
  original(ctx, base);
  t_in_progress_wait = false;
}

#endif  // _WIN32 || __linux__

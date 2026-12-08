// Diagnostic (crackdown_debug_watch_knockdown): hardware write watchpoints on each player character's +184 (physical-state byte +187) and +2716
// words, the fields that differed between co-op copies when a player was knocked down on one copy only (see
// docs/decomp/character_controller.md). Each change (any change of +240, a flip of bit 0x80000 in +2716) is queued
// from the exception handler with the generated function that wrote it and the guest lr, then logged as [KDWATCH]
// from the simulation step. Off by default; for finding the knockdown and get-up code.

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <thread>
#include <vector>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/ppc/func.h>
#include <rex/system/thread_state.h>

#include "guest_hooks.h"
#include "guest_image.h"
#include "guest_memory.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <tlhelp32.h>
#endif

REXCVAR_DEFINE_BOOL(crackdown_debug_watch_knockdown, false, "Crackdown",
                    "Diagnostic: log the guest code that changes the players' knockdown fields");
REXCVAR_DEFINE_BOOL(crackdown_debug_watch_aim, false, "Crackdown",
                    "Diagnostic: log each distinct guest writer of the players' body aim point (+5760) and facing (+5712)");

namespace crackdown {
uint32_t CoopPlayerCharacter(uint8_t* base, int player);  // crowd_capacity.cpp
uint32_t CoopPlayerBody(uint8_t* base, int player);       // crowd_capacity.cpp
}  // namespace crackdown

namespace {
namespace guest = crackdown::guest;

#if defined(_WIN32)
constexpr uint32_t kFields[2] = {184, 2716};
constexpr uint32_t kAimFields[2] = {5760, 5712};  // body offsets in aim mode
bool g_aim_mode = false;

struct Event {
  uint32_t slot, old_value, new_value, function, lr, thread;
};
constexpr uint32_t kRing = 512;
Event g_ring[kRing];
std::atomic<uint32_t> g_written{0};
uint32_t g_read = 0;

uintptr_t g_watch[4] = {};               // host addresses, slot = player * 2 + field
std::atomic<uint32_t> g_last[4] = {};    // last value seen per slot
uint32_t g_characters[2] = {};
uint32_t g_armed_tick = 0;
bool g_handler = false;

uint32_t GuestFunctionAt(uintptr_t host) {
  uint32_t guest_fn = 0;
  uintptr_t best = 0;
  for (const PPCFuncMapping* m = crackdown::SelectedGuest().image->func_mappings; m->guest != 0; ++m) {
    const uintptr_t candidate = reinterpret_cast<uintptr_t>(m->host);
    if (candidate <= host && host - candidate < 0x40000 && candidate > best) {
      best = candidate;
      guest_fn = uint32_t(m->guest);
    }
  }
  return guest_fn;
}

uint32_t LoadBe32(uintptr_t host) {
  const uint32_t v = *reinterpret_cast<const volatile uint32_t*>(host);
  return _byteswap_ulong(v);
}

LONG CALLBACK OnWatch(EXCEPTION_POINTERS* info) {
  if (info->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP) return EXCEPTION_CONTINUE_SEARCH;
  const DWORD64 dr6 = info->ContextRecord->Dr6;
  if ((dr6 & 0xF) == 0) return EXCEPTION_CONTINUE_SEARCH;
  for (uint32_t slot = 0; slot < 4; ++slot) {
    if (!(dr6 & (1ull << slot)) || !g_watch[slot]) continue;
    const uint32_t now = LoadBe32(g_watch[slot]);
    const uint32_t was = g_last[slot].exchange(now);
    const bool interesting = g_aim_mode || ((slot % 2 == 0) ? now != was : ((now ^ was) & 0x80000u) != 0);
    if (!interesting) continue;
    uint32_t lr = 0;
    if (const rex::runtime::ThreadState* t = rex::runtime::ThreadState::Get(); t && t->context()) {
      lr = uint32_t(t->context()->lr);
    }
    const uint32_t i = g_written.fetch_add(1);
    if (i - g_read < kRing) {
      g_ring[i % kRing] = {slot, was, now, GuestFunctionAt(info->ContextRecord->Rip), lr, GetCurrentThreadId()};
    }
  }
  info->ContextRecord->Dr6 = 0;
  return EXCEPTION_CONTINUE_EXECUTION;
}

// Sets DR0-3 on every thread of the process but the one doing it (run from a helper thread).
void ArmAllThreads() {
  DWORD64 dr7 = 0;
  for (int n = 0; n < 4; ++n) {
    if (!g_watch[n]) continue;
    dr7 |= 1ull << (n * 2);              // local enable
    dr7 |= 0b01ull << (16 + n * 4);      // break on write
    dr7 |= 0b11ull << (18 + n * 4);      // 4 bytes
  }
  const DWORD self = GetCurrentThreadId(), pid = GetCurrentProcessId();
  std::vector<DWORD> ids;
  const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
  if (snap == INVALID_HANDLE_VALUE) return;
  THREADENTRY32 te{sizeof(te)};
  for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
    if (te.th32OwnerProcessID == pid && te.th32ThreadID != self) ids.push_back(te.th32ThreadID);
  }
  CloseHandle(snap);
  for (const DWORD id : ids) {
    const HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT, FALSE, id);
    if (!h) continue;
    if (SuspendThread(h) != DWORD(-1)) {
      CONTEXT c{};
      c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
      if (GetThreadContext(h, &c)) {
        c.Dr0 = g_watch[0];
        c.Dr1 = g_watch[1];
        c.Dr2 = g_watch[2];
        c.Dr3 = g_watch[3];
        c.Dr7 = dr7;
        SetThreadContext(h, &c);
      }
      ResumeThread(h);
    }
    CloseHandle(h);
  }
}
#endif
}  // namespace

namespace crackdown {
// Called from the gang update each simulation step (game thread).
void DebugWatchStep(uint8_t* base, uint32_t tick) {
#if defined(_WIN32)
  g_aim_mode = REXCVAR_GET(crackdown_debug_watch_aim);
  if (!REXCVAR_GET(crackdown_debug_watch_knockdown) && !g_aim_mode) return;
  if (!g_handler) {
    AddVectoredExceptionHandler(1, OnWatch);
    g_handler = true;
  }
  uint32_t characters[2] = {g_aim_mode ? CoopPlayerBody(base, 0) : CoopPlayerCharacter(base, 0),
                           g_aim_mode ? CoopPlayerBody(base, 1) : CoopPlayerCharacter(base, 1)};
  const uint32_t* fields = g_aim_mode ? kAimFields : kFields;
  // Re-arm when a character changes, and every 30 s for threads started since.
  if (characters[0] != g_characters[0] || characters[1] != g_characters[1] || tick - g_armed_tick > 1800) {
    const bool rearm_only = characters[0] == g_characters[0] && characters[1] == g_characters[1];
    for (int p = 0; p < 2; ++p) {
      g_characters[p] = characters[p];
      for (int f = 0; f < 2; ++f) {
        const int slot = p * 2 + f;
        g_watch[slot] = guest::Plausible(characters[p]) ? reinterpret_cast<uintptr_t>(base) + characters[p] + fields[f] : 0;
        if (g_watch[slot]) g_last[slot].store(LoadBe32(g_watch[slot]));
      }
    }
    std::thread(ArmAllThreads).join();
    if (!rearm_only) {
      REXLOG_INFO("[KDWATCH] tick {} watching P1 0x{:08X} P2 0x{:08X} (+184 any change, +2716 bit 0x80000)", tick, characters[0],
                  characters[1]);
    }
    g_armed_tick = tick;
  }
  const uint32_t written = g_written.load();
  for (; g_read != written; ++g_read) {
    if (written - g_read > kRing) continue;
    const Event& e = g_ring[g_read % kRing];
    if (g_aim_mode) {
      // Writes happen every step: log each distinct (slot, writer, caller) once, then a count every 60 s.
      static std::vector<std::pair<uint64_t, uint32_t>> seen;
      const uint64_t key = (uint64_t(e.slot) << 60) ^ (uint64_t(e.function) << 30) ^ e.lr;
      auto it = std::find_if(seen.begin(), seen.end(), [&](const auto& x) { return x.first == key; });
      if (it == seen.end()) {
        seen.push_back({key, 1});
        REXLOG_INFO("[AIMWATCH] tick {} P{} body+{} first written by sub_{:08X} lr 0x{:08X} (0x{:08X})", tick,
                    e.slot / 2 + 1, kAimFields[e.slot % 2], e.function, e.lr, e.new_value);
      } else if (++it->second % 1800 == 0) {
        REXLOG_INFO("[AIMWATCH] tick {} P{} body+{} sub_{:08X} lr 0x{:08X}: {} writes", tick, e.slot / 2 + 1,
                    kAimFields[e.slot % 2], e.function, e.lr, it->second);
      }
      continue;
    }
    REXLOG_INFO("[KDWATCH] tick {} P{} +{} 0x{:08X} -> 0x{:08X} by sub_{:08X} lr 0x{:08X} thread {}", tick,
                e.slot / 2 + 1, kFields[e.slot % 2], e.old_value, e.new_value, e.function, e.lr, e.thread);
  }
#else
  (void)base;
  (void)tick;
#endif
}
}  // namespace crackdown

// The character physics switches (virtual, so no static callers): log the guest call chain when one runs on a player.
namespace {
void LogPlayerCall(PPCContext& ctx, uint8_t* base, const char* what) {
  if (!REXCVAR_GET(crackdown_debug_watch_knockdown)) return;
  const uint32_t object = ctx.r3.u32;
  int player = -1;
  for (int p = 0; p < 2; ++p) {
    if (object && crackdown::CoopPlayerCharacter(base, p) == object) player = p;
  }
  if (player < 0) return;
  static std::atomic<uint32_t> logged{0};
  if (logged.fetch_add(1) > 400) return;
  // Back chain: each frame's first word points at the caller's frame; the caller's saved lr is 8 bytes below it.
  uint32_t chain[5] = {};
  uint32_t sp = ctx.r1.u32;
  for (int i = 0; i < 5 && guest::Plausible(sp); ++i) {
    sp = guest::Load32(base, sp);
    if (!guest::Plausible(sp)) break;
    chain[i] = guest::Load32(base, sp - 8);
  }
  REXLOG_INFO("[KDWATCH] {} P{} r4 0x{:08X} +187 0x{:02X} lr 0x{:08X} chain {:08X} {:08X} {:08X} {:08X} {:08X}", what,
              player + 1, ctx.r4.u32, guest::Load8(base, object + 187), uint32_t(ctx.lr), chain[0], chain[1], chain[2],
              chain[3], chain[4]);
}
}  // namespace

void crackdown::hooks::CharPhysicsOff(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  LogPlayerCall(ctx, base, "physics off (sub_822CA8B8)");
  original(ctx, base);
}
void crackdown::hooks::CharPhysicsOn(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  LogPlayerCall(ctx, base, "physics on (sub_822CA860)");
  original(ctx, base);
}
void crackdown::hooks::EntityControllerOn(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  LogPlayerCall(ctx, base, "controller on (sub_823DA140)");
  original(ctx, base);
}

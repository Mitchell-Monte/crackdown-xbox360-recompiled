// Co-op authority resync. Both copies simulate both players from the shared inputs, but a few things still run
// differently per copy (the crowd job's tick boundary, streaming around each copy's own camera, swim and camera
// probes), and a tiny difference in a player's position ends the session with error 8. Each copy owns its local
// player: at every simulation step, just before the retail checksum (sub_8234EE60) sums the positions, the owner
// publishes that player's state for the step in shared memory, and the other copy waits for it and, if its own copy
// of that player differs, takes the owner's state (position and orientation through the character's SetTransform or
// SetPosition, then the
// controller's camera, velocity, facing and aim words). Both copies then checksum the same numbers. Both copies run
// on the same PC, so a named file mapping is enough. Off with crackdown_coop_resync = false.

#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include <fmt/format.h>
#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ppc.h>

#include "cheat_hooks.h"
#include "guest_hooks.h"
#include "guest_layout.h"
#include "guest_memory.h"

REXCVAR_DEFINE_BOOL(crackdown_coop_resync, true, "Crackdown",
                    "Co-op: each copy keeps the other copy's player in step with that copy's own simulation");
REXCVAR_DEFINE_BOOL(crackdown_coop_test_ammo, false, "Crackdown",
                    "Testing: in co-op both players' held weapons refill every second, on the same step on both copies");
REXCVAR_DEFINE_INT32(crackdown_coop_resync_test_tick, 0, "Crackdown",
                     "Testing: on this tick copy A turns its copy of player 2 by 0.3 rad (a forced desync)");

REXCVAR_DEFINE_BOOL(crackdown_coop_reseat, false, "Crackdown",
                    "Co-op: re-seat the other copy's player in the physics world when fixes stop sticking");
REXCVAR_DEFINE_BOOL(crackdown_coop_sync_lockon, true, "Crackdown",
                    "Co-op: the other copy's player locks on to what its owner locked on to");

REXCVAR_DECLARE(bool, crackdown_coop_diag);  // checksum_diag.cpp

namespace crackdown {
uint32_t CoopPlayerCharacter(uint8_t* base, int player);                                      // crowd_capacity.cpp
uint32_t CoopPlayerBody(uint8_t* base, int player);                                           // crowd_capacity.cpp
void CoopSetCharacterPosition(PPCContext& ctx, uint8_t* base, uint32_t character, const float pos[3]);  // crowd_capacity.cpp
void CoopSetCharacterTransform(PPCContext& ctx, uint8_t* base, uint32_t character, const float rot[3][3],
                               const float pos[3]);  // crowd_capacity.cpp
}  // namespace crackdown

namespace {
namespace guest = crackdown::guest;

// Controller ("body") words that steer the player: position, horizontal velocity, facing direction, aim point,
// camera pitch/yaw and their speeds, facing quaternion. The title leaves garbage in the w lane of its xyz vectors, so
// those compare and copy three lanes; the camera scalars and the quaternion use all four.
constexpr uint32_t kPosition = 304;
// The character keeps its matrix at +272 (sub_822E81F8, the base of SetPosition); the body sits above that point.
constexpr uint32_t kCharacterPosition = 272 + 48;
// The matrix's rotation rows (+272 right, +288 up, +304 forward; xyz, the w lanes hold nothing). Some states turn the
// character from its matrix rather than from the body's facing (+5712), so a facing fix alone was undone every step
// (soak 23: player 2 snapped back to the same facing for 1000+ steps); those copy the owner's whole transform.
constexpr uint32_t kCharacterMatrix = 272;
constexpr std::array<uint32_t, 6> kVectors = {5696, 5712, 5760, 5880, 5920, 304};
constexpr std::array<uint32_t, 6> kLanes = {3, 3, 3, 4, 4, 3};
constexpr uint32_t kWords = uint32_t(kVectors.size()) * 4;

struct Record {
  std::atomic<uint32_t> seq;
  uint32_t tick;
  int64_t stamp_ms;
  float pos[3];  // the character's own position: its matrix translation at +320, what SetPosition takes
  float rot[3][3];  // the character's rotation rows, xyz
  uint32_t words[kWords];
  // Lock-on (see SyncLockOn): the targeting object's target entity, that entity's vtable and position, the bone byte
  // (+1993) and the has-target byte (+1997).
  uint32_t target, target_vtable;
  float target_pos[3];
  uint8_t bone, locked;
};
constexpr uint32_t kSlots = 256;
struct Shared {
  uint32_t magic;
  uint32_t version;
  std::atomic<uint32_t> dump_tick;  // diagnostic: the tick of the first aim split, so both copies dump their ring
  Record ring[2][kSlots];
};
constexpr uint32_t kMagic = 0x43445253;  // "CDRS"

Shared* g_shared = nullptr;
bool g_tried = false;
int g_local = -1;
uint64_t g_fixes = 0, g_timeouts = 0, g_steps = 0, g_wait_us = 0;
uint32_t g_logged = 0;
int64_t g_last_summary = 0;

// Diagnostic: each player's targeting block (character +7456, the lock-on state whose target point becomes the aim
// point +5760) for the last 16 steps. At the first aim split both copies write it to logs/targetring_<tick>.bin
// (per step: u32 tick, then player 1's and player 2's 2000 bytes, guest byte order), to diff which field split first.
constexpr uint32_t kTargetBlock = 7456, kTargetBytes = 2000, kTargetTicks = 16;
std::array<uint32_t, kTargetTicks> g_tring_tick{};
std::vector<uint8_t> g_tring(size_t(kTargetTicks) * 2 * kTargetBytes);
bool g_tdumped = false;

void RecordTargets(uint8_t* base, uint32_t tick) {
  const uint32_t slot = tick % kTargetTicks;
  g_tring_tick[slot] = tick;
  for (int p = 0; p < 2; ++p) {
    uint8_t* out = g_tring.data() + (size_t(slot) * 2 + p) * kTargetBytes;
    const uint32_t character = crackdown::CoopPlayerCharacter(base, p);
    if (guest::Plausible(character)) std::memcpy(out, base + character + kTargetBlock, kTargetBytes);
    else std::memset(out, 0, kTargetBytes);
  }
}

void DumpTargets(uint32_t key) {
  g_tdumped = true;
  if (FILE* f = std::fopen(fmt::format("logs/targetring_{}.bin", key).c_str(), "wb")) {
    for (uint32_t i = 0; i < kTargetTicks; ++i) {
      std::fwrite(&g_tring_tick[i], 4, 1, f);
      std::fwrite(g_tring.data() + size_t(i) * 2 * kTargetBytes, 1, 2 * kTargetBytes, f);
    }
    std::fclose(f);
  }
  REXLOG_WARN("[RESYNC] targeting ring written to logs/targetring_{}.bin", key);
}

int64_t NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

Shared* Map() {
  if (g_shared || g_tried) return g_shared;
  g_tried = true;
#ifdef _WIN32
  HANDLE h = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, DWORD(sizeof(Shared)),
                                L"Local\\CrackdownCoopResync2");
  if (!h) {
    REXLOG_WARN("[RESYNC] no shared memory (error {}); co-op resync off", GetLastError());
    return nullptr;
  }
  void* p = MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Shared));
  if (!p) {
    REXLOG_WARN("[RESYNC] cannot map shared memory (error {}); co-op resync off", GetLastError());
    return nullptr;
  }
  g_shared = static_cast<Shared*>(p);
  if (g_shared->magic != kMagic) {
    g_shared->version = 1;
    g_shared->magic = kMagic;
  }
  REXLOG_INFO("[RESYNC] co-op resync ready");
#endif
  return g_shared;
}

// ---- Lock-on -------------------------------------------------------------------------------------------------------
// The player's active targeting object is the pointer at character +3188 (character +7456 or +9456, picked by
// sub_82567C58; class vtable 0x820D2400, updated by sub_825E1C20). Its primary target record is at +736: a handle
// node (+4/+8 links into the target's reference list, whose sentinel is at the referenced object +4) holding the
// target at +12 (= targeting +748; the entity is that minus 32), then hit history the update refills. sub_825DF090
// clears a record (unlinks it and resets the rest). +1993 is the hit location, +1997 "has target".
constexpr uint32_t kTargeting = 3188, kTargetRecord = 736, kTargetRef = 748, kTargetBone = 1993, kTargetLocked = 1997;
constexpr uint32_t kClearTargetRecord = 0x825DF090;

uint32_t Targeting(uint8_t* base, uint32_t character) {
  const uint32_t t = guest::Load32(base, character + kTargeting);
  return guest::Plausible(t) ? t : 0;
}

void CaptureLock(uint8_t* base, uint32_t character, Record& out) {
  out.target = out.target_vtable = 0;
  out.target_pos[0] = out.target_pos[1] = out.target_pos[2] = 0.0f;
  out.bone = out.locked = 0;
  const uint32_t t = Targeting(base, character);
  if (!t) return;
  out.locked = guest::Load8(base, t + kTargetLocked);
  out.bone = guest::Load8(base, t + kTargetBone);
  const uint32_t ref = guest::Load32(base, t + kTargetRef);
  if (!guest::Plausible(ref)) return;
  out.target = ref - 32;
  out.target_vtable = guest::Load32(base, out.target);
  for (int i = 0; i < 3; ++i) out.target_pos[i] = guest::LoadFloat(base, out.target + kCharacterPosition + 4 * i);
}

void Capture(uint8_t* base, uint32_t character, uint32_t body, Record& out);
constexpr uint32_t kReseatAfter = 30;
uint32_t g_fix_run = 0;
uint64_t g_reseats = 0;
uint64_t g_lock_same = 0, g_lock_moved = 0, g_lock_cleared = 0, g_lock_missing = 0;

using GuestFn = void (*)(PPCContext&, uint8_t*);
GuestFn LookupGuestTu6(uint8_t* base, uint32_t address) {
  constexpr uint64_t kImageBase = 0x82000000ull, kImageSize = 0x16C0000ull, kCodeBase = 0x82140000ull,
                     kCodeSize = 0xAC2DF4ull;
  if (uint64_t(address) - kCodeBase >= kCodeSize) return nullptr;
  return *reinterpret_cast<GuestFn*>(base + kImageBase + kImageSize + (uint64_t(address) - kCodeBase) * 2);
}

void ClearTargetRecord(PPCContext& ctx, uint8_t* base, uint32_t record) {
  const GuestFn clear = LookupGuestTu6(base, kClearTargetRecord);
  if (!clear) return;
  const PPCContext saved = ctx;
  ctx.r1.u64 = (saved.r1.u32 - 0x200) & ~0xFull;
  ctx.r3.u64 = record;
  ctx.lr = 0;
  clear(ctx, base);
  ctx = saved;
}

// Links an empty record to the referenced object, as sub_825DF090's own link code does.
void LinkTargetRecord(uint8_t* base, uint32_t record, uint32_t ref) {
  const uint32_t head = ref + 4;
  guest::Store32(base, record + 12, ref);
  guest::Store32(base, record + 8, head);
  const uint32_t first = guest::Load32(base, head + 4);
  guest::Store32(base, record + 4, first);
  guest::Store32(base, head + 4, record);
  guest::Store32(base, first + 8, record);
}

// The owner decides what its player is locked on to. On the other copy the remote player's lock is moved to the same
// entity when it exists there too (same address and vtable, within a metre), and dropped when the owner has none; a
// target that only exists on the owner's copy leaves the lock alone (the aim point still comes from the owner).
void SyncLockOn(PPCContext& ctx, uint8_t* base, uint32_t character, const Record& owner) {
  const uint32_t t = Targeting(base, character);
  if (!t) return;
  const uint32_t ref = guest::Load32(base, t + kTargetRef);
  const uint32_t mine = guest::Plausible(ref) ? ref - 32 : 0;
  if (!owner.target) {
    if (mine) {
      ClearTargetRecord(ctx, base, t + kTargetRecord);
      ++g_lock_cleared;
    }
    guest::Store8(base, t + kTargetLocked, owner.locked);
    return;
  }
  const bool here = guest::Plausible(owner.target) && guest::Load32(base, owner.target) == owner.target_vtable &&
                    [&] {
                      float d2 = 0.0f;
                      for (int i = 0; i < 3; ++i) {
                        const float d = guest::LoadFloat(base, owner.target + kCharacterPosition + 4 * i) - owner.target_pos[i];
                        d2 += d * d;
                      }
                      return d2 < 1.0f;
                    }();
  if (!here) {
    ++g_lock_missing;
    return;
  }
  if (mine == owner.target) {
    ++g_lock_same;
  } else {
    if (mine) ClearTargetRecord(ctx, base, t + kTargetRecord);
    LinkTargetRecord(base, t + kTargetRecord, owner.target + 32);
    ++g_lock_moved;
  }
  guest::Store8(base, t + kTargetBone, owner.bone);
  guest::Store8(base, t + kTargetLocked, owner.locked);
}

void Capture(uint8_t* base, uint32_t character, uint32_t body, Record& out) {
  for (int i = 0; i < 3; ++i) out.pos[i] = guest::LoadFloat(base, character + kCharacterPosition + 4 * i);
  for (int r = 0; r < 3; ++r)
    for (int i = 0; i < 3; ++i) out.rot[r][i] = guest::LoadFloat(base, character + kCharacterMatrix + 16 * r + 4 * i);
  for (uint32_t v = 0; v < kVectors.size(); ++v)
    for (uint32_t i = 0; i < 4; ++i) out.words[v * 4 + i] = i < kLanes[v] ? guest::Load32(base, body + kVectors[v] + 4 * i) : 0;
  CaptureLock(base, character, out);
}

void Publish(uint8_t* base, int player, uint32_t tick, uint32_t character, uint32_t body) {
  Record& r = g_shared->ring[player][tick % kSlots];
  const uint32_t s = r.seq.load(std::memory_order_relaxed);
  r.seq.store(s | 1, std::memory_order_relaxed);
  std::atomic_thread_fence(std::memory_order_release);
  r.tick = tick;
  r.stamp_ms = NowMs();
  Capture(base, character, body, r);
  std::atomic_thread_fence(std::memory_order_release);
  r.seq.store((s | 1) + 1, std::memory_order_release);
}

// Waits (up to wait_ms) for the owner's record of this tick.
bool Fetch(int player, uint32_t tick, Record& out, int wait_ms) {
  const Record& r = g_shared->ring[player][tick % kSlots];
  const auto start = std::chrono::steady_clock::now();
  const auto deadline = start + std::chrono::milliseconds(wait_ms);
  for (uint32_t spin = 0;; ++spin) {
    const uint32_t s1 = r.seq.load(std::memory_order_acquire);
    if (!(s1 & 1) && r.tick == tick) {
      out.tick = r.tick;
      out.stamp_ms = r.stamp_ms;
      std::memcpy(out.pos, r.pos, sizeof(out.pos));
      std::memcpy(out.rot, r.rot, sizeof(out.rot));
      out.target = r.target;
      out.target_vtable = r.target_vtable;
      std::memcpy(out.target_pos, r.target_pos, sizeof(out.target_pos));
      out.bone = r.bone;
      out.locked = r.locked;
      std::memcpy(out.words, r.words, sizeof(out.words));
      std::atomic_thread_fence(std::memory_order_acquire);
      if (r.seq.load(std::memory_order_relaxed) == s1 && out.tick == tick && NowMs() - out.stamp_ms < 3000) {
        g_wait_us += uint64_t(
            std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count());
        return true;
      }
    }
    if (std::chrono::steady_clock::now() >= deadline) return false;
    if (spin > 64) std::this_thread::yield();
  }
}

float F(uint32_t u) { return std::bit_cast<float>(u); }

int LocalPlayer(uint8_t* base) {
  const uint32_t local = crackdown::cheats::LocalPlayerCharacter(base);
  if (!guest::Plausible(local)) return -1;
  for (int p = 0; p < 2; ++p)
    if (crackdown::CoopPlayerCharacter(base, p) == local) return p;
  return -1;
}

}  // namespace

namespace crackdown {

// Called by the checksum step hook before the retail checksum runs.
void CoopResyncStep(PPCContext& ctx, uint8_t* base, uint32_t tick) {
  static bool once = false;
  if (!once) {
    once = true;
    REXLOG_INFO("[RESYNC] first co-op step at tick {} (resync {})", tick, REXCVAR_GET(crackdown_coop_resync));
  }
  if (!REXCVAR_GET(crackdown_coop_resync) || !Map()) return;
  const int local = LocalPlayer(base);
  if (local < 0) return;
  if (local != g_local) {
    g_local = local;
    REXLOG_INFO("[RESYNC] this copy owns player {}", local + 1);
  }
  const int remote = 1 - local;
  const uint32_t own_body = CoopPlayerBody(base, local), other_body = CoopPlayerBody(base, remote);
  const uint32_t own_character = CoopPlayerCharacter(base, local), other_character = CoopPlayerCharacter(base, remote);
  if (!guest::Plausible(own_body) || !guest::Plausible(other_body) || !guest::Plausible(own_character) ||
      !guest::Plausible(other_character))
    return;
  Publish(base, local, tick, own_character, own_body);
  ++g_steps;
  const bool diag = REXCVAR_GET(crackdown_coop_diag);
  if (diag) RecordTargets(base, tick);
  if (const uint32_t want = g_shared->dump_tick.load(std::memory_order_acquire); diag && !g_tdumped && want && tick >= want &&
                                                                                  tick < want + kTargetTicks)
    DumpTargets(want);

  Record theirs{};
  // A hitch on the other copy (a shader compile, a slow crowd job) can hold its step for over a second, so wait up to
  // 5 s (lockstep keeps the copies within a few steps anyway); after three misses in a row the other game is gone or
  // stuck, so only look (no wait) until it is back.
  static uint32_t missed = 0;
  const int wait_ms = missed >= 3 ? 0 : 5000;
  if (!Fetch(remote, tick, theirs, wait_ms)) {
    ++missed;
    if (g_timeouts++ < 20) REXLOG_WARN("[RESYNC] tick {}: no state from player {} within {} ms", tick, remote + 1, wait_ms);
    return;
  }
  if (missed >= 3) REXLOG_INFO("[RESYNC] tick {}: player {}'s state is back", tick, remote + 1);
  missed = 0;
  Record mine{};
  Capture(base, other_character, other_body, mine);
  const bool pos_diff = std::memcmp(mine.pos, theirs.pos, sizeof(mine.pos)) != 0;
  const bool words_diff = std::memcmp(mine.words, theirs.words, sizeof(mine.words)) != 0;
  const bool rot_diff = std::memcmp(mine.rot, theirs.rot, sizeof(mine.rot)) != 0;
  if (pos_diff || words_diff || rot_diff) {
    ++g_fixes;
    if (diag && !g_tdumped && std::memcmp(&mine.words[2 * 4], &theirs.words[2 * 4], 12) != 0) {
      uint32_t none = 0;
      g_shared->dump_tick.compare_exchange_strong(none, tick, std::memory_order_acq_rel);
      DumpTargets(g_shared->dump_tick.load(std::memory_order_acquire));
    }
    if (g_logged++ < 200 || g_fixes % 500 == 0) {
      std::string what;
      for (uint32_t v = 0; v < kVectors.size(); ++v) {
        for (uint32_t i = 0; i < 4; ++i) {
          const uint32_t k = v * 4 + i;
          if (mine.words[k] != theirs.words[k]) what += fmt::format(" +{}:{:.5g}>{:.5g}", kVectors[v] + 4 * i, F(mine.words[k]), F(theirs.words[k]));
        }
      }
      if (pos_diff)
        what += fmt::format(" position {:.4f},{:.4f},{:.4f}>{:.4f},{:.4f},{:.4f}", mine.pos[0], mine.pos[1], mine.pos[2],
                            theirs.pos[0], theirs.pos[1], theirs.pos[2]);
      if (rot_diff)
        what += fmt::format(" forward {:.4f},{:.4f}>{:.4f},{:.4f}", mine.rot[2][0], mine.rot[2][2], theirs.rot[2][0],
                            theirs.rot[2][2]);
      REXLOG_WARN("[RESYNC] tick {}: player {} differed from its owner, fixed:{}", tick, remote + 1, what);
    }
    if (rot_diff) CoopSetCharacterTransform(ctx, base, other_character, theirs.rot, theirs.pos);
    else if (pos_diff) CoopSetCharacterPosition(ctx, base, other_character, theirs.pos);
    // A player that still needs fixing after kReseatAfter steps in a row is in a different movement state on this copy
    // (soak 28: after a forced turn, player 2's ground-contact state at +6432/+6532 and the state words +6504..+6512
    // differed, so each fix was undone the next step). SetPosition takes the body out of the physics world and puts it
    // back, which makes the game work out its contact state again; that re-seat is done once per run of fixes.
    if (++g_fix_run == kReseatAfter && REXCVAR_GET(crackdown_coop_reseat)) {
      CoopSetCharacterPosition(ctx, base, other_character, theirs.pos);
      ++g_reseats;
      if (g_reseats <= 20 || g_reseats % 100 == 0)
        REXLOG_WARN("[RESYNC] tick {}: player {} still differed after {} fixes in a row, re-seated ({} times)", tick,
                    remote + 1, kReseatAfter, g_reseats);
    }
    for (uint32_t v = 0; v < kVectors.size(); ++v)
      for (uint32_t i = 0; i < kLanes[v]; ++i) guest::Store32(base, other_body + kVectors[v] + 4 * i, theirs.words[v * 4 + i]);
  } else {
    g_fix_run = 0;
  }
  if (REXCVAR_GET(crackdown_coop_sync_lockon)) SyncLockOn(ctx, base, other_character, theirs);
  const int64_t now = NowMs();
  if (now - g_last_summary >= 60000) {
    g_last_summary = now;
    REXLOG_INFO("[RESYNC] {} steps, {} fixes, {} re-seats, {} timeouts, average wait {} us; lock-on: {} same, {} moved, "
                "{} dropped, {} not on this copy",
                g_steps, g_fixes, g_reseats, g_timeouts, g_steps ? g_wait_us / g_steps : 0, g_lock_same, g_lock_moved,
                g_lock_cleared, g_lock_missing);
  }
}

// Testing: after the checksum of the test tick, copy A (player 1's owner) turns its copy of player 2, a desync the
// resync must undo on the next step; 300 ticks later it moves player 2 half a metre (the position path).
void CoopResyncTest(PPCContext& ctx, uint8_t* base, uint32_t tick) {
  if (REXCVAR_GET(crackdown_coop_test_ammo) && tick % 30 == 0) {
    for (int p = 0; p < 2; ++p) cheats::RefillCharacterWeapons(base, CoopPlayerCharacter(base, p));
  }
  const int32_t at = REXCVAR_GET(crackdown_coop_resync_test_tick);
  if (at <= 0 || g_local != 0) return;
  const uint32_t body = CoopPlayerBody(base, 1);
  if (!guest::Plausible(body)) return;
  if (tick == uint32_t(at) + 300) {
    const uint32_t character = CoopPlayerCharacter(base, 1);
    if (!guest::Plausible(character)) return;
    const float pos[3] = {guest::LoadFloat(base, character + kCharacterPosition) + 0.5f,
                          guest::LoadFloat(base, character + kCharacterPosition + 4),
                          guest::LoadFloat(base, character + kCharacterPosition + 8)};
    CoopSetCharacterPosition(ctx, base, character, pos);
    REXLOG_WARN("[RESYNC] test: moved player 2 by 0.5 m at tick {}", tick);
    return;
  }
  if (tick != uint32_t(at)) return;
  guest::StoreFloat(base, body + 5884, guest::LoadFloat(base, body + 5884) + 0.3f);
  REXLOG_WARN("[RESYNC] test: turned player 2 by 0.3 rad at tick {}", tick);
}

}  // namespace crackdown

// Both players stay fully simulated on both copies. The game's simulation-level manager (TU6 sub_82141C30, per step)
// keeps a mask at entity +240 of the viewers in range (sub_821464B8: squared distance to each viewer against its
// radius; sub_823DA648 sets or clears the viewer's bit). Once no viewer is in range it demotes the entity through
// sub_82142338(manager r3, entity r4): the entity's vfunc +124 (for characters sub_822CA8B8) takes the character
// controller out of the physics world (+187 bit 1 clear), then vfunc +104 can take the body out too. Each copy has only
// its own local player's viewer, so when the players split up each copy demoted the other copy's player, which then
// simulated differently there; the resync corrected it every step until the players met again (soak 17/18, the
// "knocked down on one copy" state; soak 21/22 traced it). Player characters skip the demotion in co-op.
REXCVAR_DEFINE_BOOL(crackdown_coop_keep_players_active, true, "Crackdown",
                    "Co-op: never put a player character to sleep for being far from this copy's camera");

void crackdown::hooks::SimLevelDemote(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  const uint32_t entity = ctx.r4.u32;
  if (REXCVAR_GET(crackdown_coop_keep_players_active) && guest::Load32(base, crackdown::Layout().coop_session) != 0 &&
      entity != 0) {
    for (int p = 0; p < 2; ++p) {
      if (crackdown::CoopPlayerCharacter(base, p) != entity) continue;
      static std::atomic<uint32_t> kept{0};
      const uint32_t n = kept.fetch_add(1, std::memory_order_relaxed) + 1;
      if (n <= 10 || n % 1000 == 0) {
        REXLOG_INFO("[RESYNC] kept player {} fully simulated (out of this copy's view; {} times)", p + 1, n);
      }
      return;
    }
  }
  original(ctx, base);
}

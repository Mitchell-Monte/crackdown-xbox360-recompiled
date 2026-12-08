// Bigger GPU command ring. The render setup (TU6 sub_8235AAA0) allocates its own Direct3D ring
// buffers with the physical allocator sub_823C0E80(size, flags) (a 128 KB primary and a 7 MB secondary, flags
// 0x87000000) and hands them to the ring setup sub_82744CE8(device, params: +4 primary size, +8 primary, +12 secondary
// size, +16 secondary, +20 segment count, 0 = 32). When a frame's commands don't fit in the free part of the secondary
// ring, the allocator (sub_82743AC8) waits for the GPU to retire older segments. With 100+ traffic cars on screen
// that wait stalled the game for ~60 ms each time the camera faced the busy street. crackdown_gpu_ring_mb sizes the
// secondary ring instead (same 224 KB segments, so more of them), so the CPU can run further ahead of the GPU.
// Purely a rendering buffer: it never touches the simulation, so co-op copies may differ.

#include <algorithm>
#include <atomic>
#include <cstdint>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ppc.h>

#include "guest_hooks.h"
#include "guest_memory.h"

REXCVAR_DEFINE_INT32(crackdown_gpu_ring_mb, 0, "Crackdown",
                     "GPU command ring in MB: 0 keeps the original 7, else 7 to 56 (needs a restart)")
    .range(0, 56);

namespace {
constexpr uint32_t kOriginalSecondary = 0x700000;
constexpr uint32_t kRingFlags = 0x87000000;
constexpr uint32_t kOriginalSegments = 32;
std::atomic<uint32_t> g_ring_block{0};  // the bigger secondary ring once allocated
std::atomic<uint32_t> g_ring_size{0};

uint32_t WantedRingBytes() {
  const int mb = REXCVAR_GET(crackdown_gpu_ring_mb);
  if (mb <= 7) return 0;
  return uint32_t(std::min(mb, 56)) << 20;
}
}  // namespace

// sub_823C0E80(size r3, flags r4): the game's physical allocator. Only the 7 MB ring request is enlarged.
void crackdown::hooks::GpuRingAlloc(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  const uint32_t want = WantedRingBytes();
  const bool ring = want != 0 && g_ring_block.load() == 0 && ctx.r3.u32 == kOriginalSecondary && ctx.r4.u32 == kRingFlags;
  if (ring) ctx.r3.u64 = want;
  original(ctx, base);
  if (!ring) return;
  if (ctx.r3.u32 != 0) {
    g_ring_size = want;
    g_ring_block = ctx.r3.u32;
    return;
  }
  // No room for the bigger one: fall back to the original size.
  REXLOG_WARN("[GPU] no physical memory for a {} MB command ring; keeping 7 MB", want >> 20);
  ctx.r3.u64 = kOriginalSecondary;
  ctx.r4.u64 = kRingFlags;
  original(ctx, base);
}

// sub_82744CE8(device r3, params r4): the ring setup. Point it at the bigger ring when the game passes the one above.
void crackdown::hooks::GpuRingSetup(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  const uint32_t params = ctx.r4.u32;
  const uint32_t block = g_ring_block.load(), size = g_ring_size.load();
  if (params != 0 && block != 0 && guest::Load32(base, params + 16) == block &&
      guest::Load32(base, params + 12) == kOriginalSecondary) {
    const uint32_t segments = guest::Load32(base, params + 20);
    const uint32_t original_segments = segments ? segments : kOriginalSegments;
    const uint32_t new_segments = original_segments * (size / kOriginalSecondary);
    guest::Store32(base, params + 12, size);
    guest::Store32(base, params + 20, new_segments);
    REXLOG_INFO("[GPU] command ring {} MB in {} segments (was 7 MB in {})", size >> 20, new_segments,
                original_segments);
  }
  original(ctx, base);
}

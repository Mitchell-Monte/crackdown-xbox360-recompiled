// Guards for guest functions that the retail game calls with a null object when an entity pool is full.
//
// The harpoon bolt (sub_823AD3D0) creates its "HarpoonBoltRender" entity through the entity factory (sub_8214C0F0)
// and passes the result straight to sub_823A3CA8, which reads the object's vtable first. When the render entity pool
// is full (many bolts stuck in the world, as with unlimited ammo) the factory returns 0 and the game faults on a
// read of guest address 0. The caller does not use the result, so skipping the call only leaves that bolt without
// its render entity. Both co-op copies take the same path, so the skip stays in lockstep.

#include <atomic>
#include <cstdint>

#include <rex/logging/log_category.h>

#include "guest_hooks.h"

void crackdown::hooks::BoltRenderAttach(PPCContext& ctx, uint8_t* base, GuestFunction original) {
  if (ctx.r3.u32 == 0) {
    static std::atomic<uint32_t> skipped{0};
    const uint32_t count = skipped.fetch_add(1, std::memory_order_relaxed) + 1;
    if (count <= 5 || count % 100 == 0) {
      REXLOG_WARN("[NULLGUARD] harpoon bolt render attach skipped: entity pool full ({} times)", count);
    }
    return;
  }
  original(ctx, base);
}

// Compatibility guards for title audio: a null-handle bypass for one audio teardown caller, and the escape that
// lets the audio workers leave their rendezvous when the title is terminated.

#include <cstring>

#include <rex/hook.h>
#include <rex/system/kernel_state.h>

#include "guest_hooks.h"
#include "guest_layout.h"

namespace {

// The slot teardown selects its no-release path through the out byte, which also skips the slot's own idle reset
// (offsets 64, 70-73), so the reset is done here.
void SkipNullAudioObject(uint8_t* base, uint32_t out_flag, uint32_t slot) {
  *rex::memory::GuestPtr<uint8_t*>(base, out_flag) = 1;
  std::memset(rex::memory::GuestPtr<uint8_t*>(base, slot + 12), 0, sizeof(uint32_t));
  *rex::memory::GuestPtr<uint8_t*>(base, slot + 64) = 0;
  *rex::memory::GuestPtr<uint8_t*>(base, slot + 70) = 0;
  *rex::memory::GuestPtr<uint8_t*>(base, slot + 71) = 0;
  *rex::memory::GuestPtr<uint8_t*>(base, slot + 72) = 0;
  *rex::memory::GuestPtr<uint8_t*>(base, slot + 73) = 1;
}

}  // namespace

// Codegen hook at the one teardown call of the handle release that can pass a null handle (r3 = handle, r4 = the
// out byte, r31 = the slot): a null handle takes the no-release path here and the call is skipped (jump past it with
// r3 = 0). A call-site hook rather than a wrapper of the release itself, because r31 is the caller's register and is
// not in ctx once non-volatile registers are generated as locals.
bool crackdown_null_audio_release(PPCRegister& handle, PPCRegister& out_flag, PPCRegister& slot) {
  if (handle.u32 != 0) return false;
  uint8_t* base = rex::system::kernel_state()->memory()->virtual_membase();
  SkipNullAudioObject(base, out_flag.u32, slot.u32);
  handle.u64 = 0;
  return true;
}

// Codegen hook at the spin of the XAudio rendezvous, also polled by the host rendezvous in audio_guest_sync.cpp. The audio workers wait there for each other without a kernel wait, so one whose partner
// already stopped for title termination would wait forever.
bool crackdown_audio_barrier_escape() {
  const auto* kernel = rex::system::kernel_state();
  return kernel && kernel->is_terminating_title();
}

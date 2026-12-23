#pragma once

#include "guest_hooks.h"

namespace crackdown {

// The title's controller call, made for the controller this copy is pinned to (crackdown.controller).
void CallForPinnedPad(PPCContext& ctx, uint8_t* base, hooks::GuestFunction original);

// The title's keystroke read for that controller, with the automated tests' key presses added.
void TitleKeystroke(PPCContext& ctx, uint8_t* base, hooks::GuestFunction original);

}  // namespace crackdown

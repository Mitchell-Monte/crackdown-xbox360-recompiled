#pragma once

#include <cstdint>

namespace crackdown {

// The title only plays user 0. With `crackdown.controller` set to 0-3, only the pad in that slot plays this copy, so two
// copies on one PC each take their own controller.
inline constexpr uint32_t kAnyPadUser = 0xFF;
inline constexpr uint32_t kErrorDeviceNotConnected = 1167;

// The pad slot a title call for `user` reads: `user` itself while no pad is pinned, -1 for a user that has no pad.
constexpr int PinnedPadSlot(int pinned, uint32_t user) {
  if (pinned < 0) return int(user);
  return user == 0 || user == kAnyPadUser ? pinned : -1;
}

}  // namespace crackdown

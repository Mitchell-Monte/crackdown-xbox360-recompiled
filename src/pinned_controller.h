#pragma once

// One controller per copy: only the physical pad with connection order `ordinal` (plus synthetic
// keyboard/mouse devices) drives guest user 0. Two copies on one PC in a System Link co-op game can
// then each take their own controller instead of every pad driving both.

#include <cstdint>
#include <vector>

#include <rex/input/device_assignment.h>

namespace crackdown {

class PinnedControllerAssignment final : public rex::input::DeviceAssignment {
 public:
  explicit PinnedControllerAssignment(uint32_t ordinal) : ordinal_(ordinal) {}

  void OnDevicesChanged(const std::vector<rex::input::DeviceInfo>& devices) override {
    user0_.clear();
    for (const auto& device : devices) {
      if (device.synthetic || device.ordinal == ordinal_) {
        user0_.push_back(device.id);
      }
    }
  }

  void DevicesForUser(uint32_t user_index, std::vector<rex::input::DeviceId>& out) const override {
    out.clear();
    if (user_index == 0) {
      out = user0_;
    }
  }

 private:
  uint32_t ordinal_;
  std::vector<rex::input::DeviceId> user0_;
};

}  // namespace crackdown

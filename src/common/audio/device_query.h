#pragma once

#include <future>
#include <optional>
#include <thread>
#include <vector>

#include "common/audio/pulse_device.h"

namespace vinput::pulse {

// One bounded device probe off the input thread; only Poll transfers a completed snapshot.
class DeviceQuery {
public:
  bool Start();
  [[nodiscard]] std::optional<std::vector<DeviceInfo>> Poll();
  void Cancel();

private:
  std::future<std::vector<DeviceInfo>> result_;
  std::jthread worker_;
};

} // namespace vinput::pulse

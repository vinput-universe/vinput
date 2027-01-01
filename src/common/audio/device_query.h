#pragma once

#include <functional>
#include <future>
#include <optional>
#include <stop_token>
#include <thread>
#include <utility>

#include "common/audio/pulse_device.h"

namespace vinput::pulse {

// One bounded device probe off the input thread; only Poll transfers a completed snapshot.
class DeviceQuery {
public:
  using ProbeFn = std::function<AudioServerSnapshot(const std::stop_token&)>;

  DeviceQuery() = default;
  explicit DeviceQuery(ProbeFn probe) : probe_(std::move(probe)) {}

  void SetProbe(ProbeFn probe);
  bool Start();
  [[nodiscard]] std::optional<AudioServerSnapshot> Poll();
  void Cancel();

private:
  ProbeFn probe_;
  std::future<AudioServerSnapshot> result_;
  std::jthread worker_;
};

} // namespace vinput::pulse

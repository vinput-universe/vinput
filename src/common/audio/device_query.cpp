#include "common/audio/device_query.h"

#include <chrono>
#include <exception>
#include <future>
#include <optional>
#include <stop_token>
#include <system_error>
#include <thread>
#include <utility>

#include "common/audio/pulse_device.h"

namespace vinput::pulse {

bool DeviceQuery::Start() {
  if (result_.valid()) {
    return false;
  }
  std::promise<AudioServerSnapshot> promise;
  auto result = promise.get_future();
  try {
    worker_ = std::jthread([promise = std::move(promise)](const std::stop_token& stop) mutable {
      try {
        promise.set_value(QueryAudioServerSnapshot(1500, stop));
      } catch (...) {
        promise.set_exception(std::current_exception());
      }
    });
  } catch (const std::system_error&) {
    return false;
  }
  result_ = std::move(result);
  return true;
}

std::optional<AudioServerSnapshot> DeviceQuery::Poll() {
  if (!result_.valid() ||
      result_.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) {
    return std::nullopt;
  }
  AudioServerSnapshot snapshot;
  try {
    snapshot = result_.get();
  } catch (...) {
    return AudioServerSnapshot{};
  }
  return snapshot;
}

void DeviceQuery::Cancel() {
  worker_.request_stop();
  worker_ = std::jthread{};
  result_ = {};
}

} // namespace vinput::pulse

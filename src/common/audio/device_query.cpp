#include "common/audio/device_query.h"

#include <chrono>
#include <exception>
#include <future>
#include <optional>
#include <stop_token>
#include <system_error>
#include <utility>
#include <vector>

#include "common/audio/pulse_device.h"

namespace vinput::pulse {

bool DeviceQuery::Start() {
  if (result_.valid()) {
    return false;
  }
  std::promise<std::vector<DeviceInfo>> promise;
  auto result = promise.get_future();
  try {
    worker_ = std::jthread([promise = std::move(promise)](const std::stop_token& stop) mutable {
      try {
        promise.set_value(QueryAudioServerSnapshot(1500, stop).sources);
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

std::optional<std::vector<DeviceInfo>> DeviceQuery::Poll() {
  if (!result_.valid() ||
      result_.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) {
    return std::nullopt;
  }
  std::vector<DeviceInfo> devices;
  try {
    devices = result_.get();
  } catch (const std::exception&) {
    devices.clear();
  }
  return devices;
}

void DeviceQuery::Cancel() {
  worker_.request_stop();
  worker_ = std::jthread{};
  result_ = {};
}

} // namespace vinput::pulse

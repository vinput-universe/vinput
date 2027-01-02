#include <algorithm>
#include <chrono>
#include <pulse/context.h>
#include <pulse/introspect.h>
#include <stop_token>
#include <vector>

#include "common/audio/pulse_device.h"
#include "common/audio/pulse_raii.h"
#include "common/audio/pulse_source_collector.h"

namespace vinput::pulse {

namespace {

void OnServerInfo(pa_context* /*ctx*/, const pa_server_info* info, void* userdata) noexcept {
  if (info == nullptr || userdata == nullptr) {
    return;
  }
  try {
    auto* snapshot = static_cast<AudioServerSnapshot*>(userdata);
    if (info->default_source_name != nullptr) {
      snapshot->default_source_name = info->default_source_name;
    }
    if (info->default_sink_name != nullptr) {
      snapshot->default_sink_name = info->default_sink_name;
    }
  } catch (...) {
    auto* snapshot = static_cast<AudioServerSnapshot*>(userdata);
    snapshot->default_source_name.clear();
    snapshot->default_sink_name.clear();
  }
}

} // namespace

AudioServerSnapshot QueryAudioServerSnapshot(int timeout_ms, const std::stop_token& stop) {
  AudioServerSnapshot snapshot;
  const int clamped_ms = std::max(timeout_ms, 50);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(clamped_ms);

  PulseSyncSession session(stop);
  if (!session.Connect("vinput-device-probe", deadline)) {
    return snapshot;
  }
  snapshot.connected = true;

  (void)session.RunOperation(
      pa_context_get_server_info(session.Context(), &OnServerInfo, &snapshot), deadline);
  SourceListCollector collector(snapshot);
  const bool sources_done =
      session.RunOperation(pa_context_get_source_info_list(
                               session.Context(), &SourceListCollector::Callback, &collector),
                           deadline);
  collector.Finish(sources_done, stop.stop_requested());

  std::ranges::sort(snapshot.sources, [](const DeviceInfo& a, const DeviceInfo& b) {
    if (a.is_sink_monitor != b.is_sink_monitor) {
      return !a.is_sink_monitor;
    }
    return a.id < b.id;
  });

  return snapshot;
}

std::vector<DeviceInfo> EnumerateAudioSources(int timeout_ms) {
  return QueryAudioServerSnapshot(timeout_ms).sources;
}

} // namespace vinput::pulse

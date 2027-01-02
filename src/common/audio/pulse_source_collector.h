#pragma once

#include <functional>
#include <pulse/context.h>
#include <pulse/def.h>
#include <pulse/introspect.h>

#include "common/audio/pulse_device.h"

namespace vinput::pulse {

// Owns the source-list callback state for one synchronous operation. An error is sticky:
// neither later entries nor a positive eol may turn a partial list into a complete snapshot.
class SourceListCollector {
public:
  explicit SourceListCollector(AudioServerSnapshot& snapshot) : snapshot_(snapshot) {}

  static void Callback(pa_context* /*context*/, const pa_source_info* info, int eol,
                       void* userdata) noexcept {
    if (userdata == nullptr) {
      return;
    }
    auto& collector = *static_cast<SourceListCollector*>(userdata);
    if (eol < 0) {
      collector.Fail();
      return;
    }
    if (eol > 0) {
      collector.ended_ = true;
      return;
    }
    if (collector.failed_ || collector.ended_) {
      return;
    }
    if (info == nullptr || info->name == nullptr || info->name[0] == '\0') {
      collector.Fail();
      return;
    }
    try {
      collector.snapshot_.get().sources.push_back(DeviceInfo{
          .id = info->index,
          .name = info->name,
          .description = info->description != nullptr && info->description[0] != '\0'
                             ? info->description
                             : info->name,
          .is_sink_monitor = info->monitor_of_sink != PA_INVALID_INDEX,
      });
    } catch (...) {
      collector.Fail();
    }
  }

  void Finish(bool operation_done, bool cancelled) noexcept {
    auto& snapshot = snapshot_.get();
    snapshot.sources_complete = operation_done && ended_ && !failed_ && !cancelled;
    if (!snapshot.sources_complete) {
      snapshot.sources.clear();
    }
  }

private:
  void Fail() noexcept {
    failed_ = true;
    snapshot_.get().sources.clear();
  }

  std::reference_wrapper<AudioServerSnapshot> snapshot_;
  bool ended_{false};
  bool failed_{false};
};

} // namespace vinput::pulse

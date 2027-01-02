#pragma once

#include <functional>
#include <mutex>
#include <stop_token>
#include <utility>

#include "common/audio/pulse_device.h"

namespace vinput::test {

using SnapshotProbe = std::function<pulse::AudioServerSnapshot(const std::stop_token&)>;

struct SnapshotProbeState {
  std::mutex mutex;
  SnapshotProbe probe;
};

inline SnapshotProbeState& SnapshotProbes() {
  static SnapshotProbeState state;
  return state;
}

// Test-binary link substitution only. Callers must cancel/join their query before
// destroying this guard or replacing it: a worker may already own a callback copy.
class ScopedSnapshotProbe {
public:
  explicit ScopedSnapshotProbe(SnapshotProbe probe) {
    auto& state = SnapshotProbes();
    const std::scoped_lock lock(state.mutex);
    state.probe = std::move(probe);
  }

  ~ScopedSnapshotProbe() {
    auto& state = SnapshotProbes();
    const std::scoped_lock lock(state.mutex);
    state.probe = {};
  }

  ScopedSnapshotProbe(const ScopedSnapshotProbe&) = delete;
  ScopedSnapshotProbe& operator=(const ScopedSnapshotProbe&) = delete;
  ScopedSnapshotProbe(ScopedSnapshotProbe&&) = delete;
  ScopedSnapshotProbe& operator=(ScopedSnapshotProbe&&) = delete;
};

inline pulse::AudioServerSnapshot RunSnapshotProbe(const std::stop_token& stop) {
  SnapshotProbe probe;
  {
    auto& state = SnapshotProbes();
    const std::scoped_lock lock(state.mutex);
    probe = state.probe;
  }
  return probe ? probe(stop) : pulse::AudioServerSnapshot{};
}

} // namespace vinput::test

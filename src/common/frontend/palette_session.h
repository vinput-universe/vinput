#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "common/audio/device_query.h"
#include "common/audio/pulse_device.h"
#include "common/config/core_config_types.h"
#include "common/dbus/dbus_interface.h"

namespace vinput::frontend {

enum class PaletteKind : std::uint8_t {
  CommandEntry,
  Asr,
  Scene,
  CommandModel,
  Process,
  Device,
};

struct PaletteItem {
  PaletteKind kind = PaletteKind::Scene;
  std::string id;
  std::string title;
  std::string text;
  std::string comment;
  std::string search_text;
  std::string provider_id;
  std::string model_id;
  std::string command_token;
  bool active = false;
};

struct PaletteContinueQuery {
  std::string next_query;
};

struct PaletteDone {
  std::string message;
  std::string updated_scene;
};

struct PaletteError {
  std::string message;
};

using PaletteActionOutcome = std::variant<PaletteContinueQuery, PaletteDone, PaletteError>;

struct PaletteBackendOps {
  std::function<bool(std::string* error)> reload_asr;
  std::function<bool(const std::string& client_id, std::string* error)> start_client;
  std::function<bool(const std::string& client_id, std::string* error)> stop_client;
  std::function<bool(std::vector<vinput::dbus::ClientStatus>* statuses)> get_client_statuses;
};

enum class DeviceQueryStatus : std::uint8_t {
  Pending,
  CompletedNoRedraw,
  CompletedRefresh,
};

struct DevicePollResult {
  DeviceQueryStatus status = DeviceQueryStatus::Pending;
  int focus_index = -1;
};

class PaletteSession {
public:
  void Reload(const std::vector<vinput::dbus::ClientStatus>* cached_statuses = nullptr);
  void ReloadFromConfig(const CoreConfig& config,
                        const std::vector<vinput::dbus::ClientStatus>* cached_statuses = nullptr);
  int ReloadPreservingFocus(const std::vector<vinput::dbus::ClientStatus>* cached_statuses,
                            int focused_index = -1);
  void SetQuery(std::string query);
  void SetDeviceProbe(vinput::pulse::DeviceQuery::ProbeFn probe);
  bool StartDeviceQueryIfNeeded();
  [[nodiscard]] DevicePollResult PollDeviceQuery(int focused_index = -1);
  void CancelDeviceQuery();
  int UpdateDevices(vinput::pulse::AudioServerSnapshot snapshot, int focused_index = -1);
  [[nodiscard]] bool IsDeviceQuery() const;
  [[nodiscard]] bool HasDeviceSnapshot() const noexcept {
    return device_query_phase_ == DeviceQueryPhase::Succeeded;
  }
  void Clear();

  [[nodiscard]] const std::string& Query() const noexcept { return query_; }
  [[nodiscard]] std::size_t VisibleCount() const noexcept { return filtered_indices_.size(); }
  [[nodiscard]] const PaletteItem* VisibleItem(std::size_t visible_index) const noexcept;
  [[nodiscard]] int ActiveVisibleIndex() const noexcept;
  [[nodiscard]] int FindVisibleIndex(PaletteKind kind, std::string_view id) const noexcept;
  [[nodiscard]] std::string MenuTitle() const;
  [[nodiscard]] PaletteActionOutcome ExecuteVisible(std::size_t visible_index,
                                                    const PaletteBackendOps& ops) const;

private:
  enum class DeviceQueryPhase : std::uint8_t {
    Idle,
    Running,
    Succeeded,
    Failed,
  };

  struct FocusTarget {
    PaletteKind kind = PaletteKind::Scene;
    std::string id;
  };

  struct VisibleRow {
    PaletteKind kind = PaletteKind::Scene;
    std::string id;
    std::string text;
    std::string comment;
    bool active = false;
    bool operator==(const VisibleRow&) const = default;
  };

  [[nodiscard]] std::optional<FocusTarget> FocusTargetAt(int visible_index) const;
  [[nodiscard]] std::vector<VisibleRow> CaptureVisibleRows() const;
  [[nodiscard]] int ResolveFocusAfter(const std::optional<FocusTarget>& target) const noexcept;
  void RefreshFilter();

  vinput::pulse::DeviceQuery device_query_;
  std::vector<vinput::pulse::DeviceInfo> devices_;
  std::string selected_device_;
  DeviceQueryPhase device_query_phase_{DeviceQueryPhase::Idle};
  std::vector<PaletteItem> items_;
  std::vector<std::size_t> filtered_indices_;
  std::string query_;
};

[[nodiscard]] std::string PaletteItemDisplayTitle(const PaletteItem& item);
void AppendCodepointUtf8(std::uint32_t cp, std::string* out);

} // namespace vinput::frontend

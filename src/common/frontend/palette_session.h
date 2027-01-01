#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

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

struct PaletteDevice {
  std::string id;
  std::string label;
  bool is_sink_monitor{false};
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

class PaletteSession {
public:
  PaletteSession();
  explicit PaletteSession(std::function<std::vector<PaletteDevice>()> enumerate_devices);

  void Reload(const std::vector<vinput::dbus::ClientStatus>* cached_statuses = nullptr);
  void ReloadFromConfig(const CoreConfig& config,
                        const std::vector<vinput::dbus::ClientStatus>* cached_statuses = nullptr);
  void SetQuery(std::string query);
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
  void EnsureDeviceItems();
  void RefreshFilter();

  std::function<std::vector<PaletteDevice>()> enumerate_devices_;
  std::string selected_device_;
  bool device_items_loaded_{false};
  std::vector<PaletteItem> items_;
  std::vector<std::size_t> filtered_indices_;
  std::string query_;
};

[[nodiscard]] std::string PaletteItemDisplayTitle(const PaletteItem& item);
void AppendCodepointUtf8(std::uint32_t cp, std::string* out);

} // namespace vinput::frontend

#include "common/frontend/palette_session.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <fmt/printf.h>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "config.h"
#if VINPUT_ENABLE_LOCAL_ASR
#include "common/frontend/palette_core.h"
#endif
#include "common/asr/model_manager.h"
#include "common/asr/selection.h"
#include "common/audio/device_query.h"
#include "common/audio/pulse_device.h"
#include "common/client/client_manager.h"
#include "common/config/core_config.h"
#include "common/config/core_config_types.h"
#include "common/config/core_config_view.h"
#include "common/dbus/dbus_interface.h"
#include "common/i18n.h"
#include "common/llm/provider_model_cache.h"
#include "common/registry/registry_i18n.h"
#include "common/scene/postprocess_scene.h"

namespace vinput::frontend {

namespace {

struct CommandMeta {
  const char* name;
  const char* alias;
  PaletteKind target;
  const char* title_msgid;
  const char* desc_msgid;
};

constexpr CommandMeta kCommands[] = {
    {.name = "model",
     .alias = "m",
     .target = PaletteKind::CommandModel,
     .title_msgid = N_("Cmd-Model"),
     .desc_msgid = N_("Switch command model")},
    {.name = "asr",
     .alias = "a",
     .target = PaletteKind::Asr,
     .title_msgid = N_("ASR"),
     .desc_msgid = N_("Switch ASR provider or model")},
    {.name = "scene",
     .alias = "s",
     .target = PaletteKind::Scene,
     .title_msgid = N_("Scene"),
     .desc_msgid = N_("Switch dictation scene")},
    {.name = "proc",
     .alias = "p",
     .target = PaletteKind::Process,
     .title_msgid = N_("Process"),
     .desc_msgid = N_("Manage client processes")},
    {.name = "device",
     .alias = "d",
     .target = PaletteKind::Device,
     .title_msgid = N_("Recording Device"),
     .desc_msgid = N_("Switch recording device")},
};

struct ParsedQuery {
  const CommandMeta* command = nullptr;
  std::string terms;
  bool slash_mode = false;
};

std::string LowerAscii(std::string text) {
  std::ranges::transform(text, text.begin(),
                         [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
  return text;
}

bool MatchesAllTerms(const std::string& haystack, const std::string& terms) {
  if (terms.empty()) {
    return true;
  }
  const std::string lower_hay = LowerAscii(haystack);
  std::istringstream iss(LowerAscii(terms));
  std::string tok;
  while (iss >> tok) {
    if (lower_hay.find(tok) == std::string::npos) {
      return false;
    }
  }
  return true;
}

const CommandMeta* FindCommand(std::string_view token) {
  const std::string lower = LowerAscii(std::string(token));
  for (const auto& cmd : kCommands) {
    if (lower == cmd.name || lower == cmd.alias) {
      return &cmd;
    }
  }
  return nullptr;
}

ParsedQuery ParseQuery(std::string_view raw) {
  ParsedQuery out;
  while (!raw.empty() && std::isspace(static_cast<unsigned char>(raw.front())) != 0) {
    raw.remove_prefix(1);
  }
  if (raw.empty()) {
    return out;
  }
  if (raw.front() == '/') {
    out.slash_mode = true;
    raw.remove_prefix(1);
    std::size_t end = 0;
    while (end < raw.size() && std::isspace(static_cast<unsigned char>(raw[end])) == 0 &&
           raw[end] != '/') {
      ++end;
    }
    if (end > 0) {
      out.command = FindCommand(raw.substr(0, end));
    }
    raw.remove_prefix(end);
  }
  while (!raw.empty() &&
         (std::isspace(static_cast<unsigned char>(raw.front())) != 0 || raw.front() == '/')) {
    raw.remove_prefix(1);
  }
  out.terms = std::string(raw);
  return out;
}

bool IsVisible(const PaletteItem& item, const ParsedQuery& parsed, std::string_view raw_query) {
  if (item.kind == PaletteKind::CommandEntry) {
    if (raw_query.empty()) {
      return true;
    }
    return parsed.slash_mode && parsed.command == nullptr &&
           MatchesAllTerms(item.search_text, parsed.terms);
  }
  if (raw_query.empty()) {
    return false;
  }
  if (parsed.command != nullptr) {
    return item.kind == parsed.command->target && MatchesAllTerms(item.search_text, parsed.terms);
  }
  return !parsed.slash_mode && MatchesAllTerms(item.search_text, parsed.terms);
}

void AppendCommandItems(std::vector<PaletteItem>* items) {
  for (const auto& cmd : kCommands) {
    const std::string text = fmt::sprintf("/%s (/%s)", cmd.name, cmd.alias);
    const std::string desc = _(cmd.desc_msgid);
    items->push_back(PaletteItem{
        .kind = PaletteKind::CommandEntry,
        .id = cmd.name,
        .title = _(cmd.title_msgid),
        .text = text,
        .comment = desc,
        .search_text = std::string(cmd.name) + " " + cmd.alias + " " + desc,
        .provider_id = {},
        .model_id = {},
        .command_token = cmd.name,
        .active = false,
    });
  }
}

void AppendModelItems(const CoreConfig& config, std::vector<PaletteItem>* items) {
  for (const auto& m : vinput::llm::LoadActiveModels(config)) {
    const std::string display = m.provider_id + " / " + m.model;
    items->push_back(PaletteItem{
        .kind = PaletteKind::CommandModel,
        .id = m.full_id,
        .title = display,
        .text = display,
        .comment = m.active_for_command ? _("Cmd-Model *") : _("Cmd-Model"),
        .search_text = m.full_id + " " + m.provider_id + " " + m.model + " model cmd",
        .provider_id = m.provider_id,
        .model_id = m.model,
        .command_token = {},
        .active = m.active_for_command,
    });
  }
}

void AppendAsrItems(const CoreConfig& config, const vinput::registry::I18nMap& i18n_map,
                    std::vector<PaletteItem>* items) {
#if VINPUT_ENABLE_LOCAL_ASR
  const std::string local_id = ResolveLocalAsrProviderId(config);
  const bool local_active =
      config.asr.activeProvider.empty() || config.asr.activeProvider == local_id;
  const ModelManager model_mgr;
  for (const auto& m : model_mgr.ListDetailed(CoreConfigView(config).PreferredLocalModel())) {
    if (m.state == ModelState::Broken) {
      continue;
    }
    const bool active = local_active && (m.state == ModelState::Active);
    const std::string display = vinput::registry::LookupTitle(i18n_map, m.id);
    items->push_back(PaletteItem{
        .kind = PaletteKind::Asr,
        .id = m.id,
        .title = display,
        .text = display,
        .comment = active ? _("ASR *") : _("ASR"),
        .search_text = m.id + " " + display + " asr",
        .provider_id = local_id,
        .model_id = m.id,
        .command_token = {},
        .active = active,
    });
  }
#endif
  for (const auto& prov : config.asr.providers) {
    if (std::holds_alternative<LocalAsrProvider>(prov)) {
      continue;
    }
    const std::string pid = AsrProviderId(prov);
    if (pid.empty()) {
      continue;
    }
    const bool active = (pid == config.asr.activeProvider);
    const std::string title = vinput::registry::LookupTitle(i18n_map, pid);
    std::string search_text = pid;
    search_text += ' ';
    search_text += title;
    search_text += " asr";
    items->push_back(PaletteItem{
        .kind = PaletteKind::Asr,
        .id = pid,
        .title = title,
        .text = title,
        .comment = active ? _("ASR *") : _("ASR"),
        .search_text = std::move(search_text),
        .provider_id = pid,
        .model_id = {},
        .command_token = {},
        .active = active,
    });
  }
}

void AppendSceneItems(const CoreConfig& config, std::vector<PaletteItem>* items) {
  for (const auto& scene : config.scenes.definitions) {
    const bool active = (scene.id == config.scenes.activeScene);
    const std::string label = vinput::scene::DisplayLabel(scene);
    items->push_back(PaletteItem{
        .kind = PaletteKind::Scene,
        .id = scene.id,
        .title = label,
        .text = label,
        .comment = active ? _("Scene *") : _("Scene"),
        .search_text = scene.id + " " + label + " scene",
        .provider_id = {},
        .model_id = {},
        .command_token = {},
        .active = active,
    });
  }
}

void AppendClientGroup(const std::vector<ClientSpec>& clients, bool is_trigger,
                       const std::unordered_map<std::string, vinput::dbus::ClientStatus>& statuses,
                       const vinput::registry::I18nMap& i18n_map, std::vector<PaletteItem>* items) {
  for (const auto& client : clients) {
    bool running = false;
    pid_t pid = -1;
    if (const auto it = statuses.find(client.id); it != statuses.end()) {
      running = it->second.running;
      pid = static_cast<pid_t>(it->second.pid);
    } else {
      pid = vinput::client::GetPid(client.id);
      running = (pid > 0);
    }
    const std::string title = vinput::registry::LookupTitle(i18n_map, client.id);
    std::string status = _("stopped");
    if (running) {
      status = (pid > 0) ? fmt::sprintf(_("running (%d)"), pid) : _("running");
    }
    if (client.autoStart) {
      status += _(" [autostart]");
    }
    const std::string tag = is_trigger ? _("[Trigger]") : _("[Receiver]");
    std::string text = tag;
    text += ' ';
    text += title;
    std::string search_text = client.id;
    search_text += ' ';
    search_text += title;
    search_text += is_trigger ? " trigger proc" : " receiver proc";
    items->push_back(PaletteItem{
        .kind = PaletteKind::Process,
        .id = client.id,
        .title = title,
        .text = std::move(text),
        .comment = std::move(status),
        .search_text = std::move(search_text),
        .provider_id = {},
        .model_id = {},
        .command_token = {},
        .active = running,
    });
  }
}

void AppendDeviceItem(std::string id, std::string label, bool active, bool offline,
                      std::vector<PaletteItem>* items) {
  if (label.empty()) {
    label = id;
  }
  std::string comment = active ? _("Device *") : _("Device");
  if (offline) {
    comment = active ? _("Device (offline) *") : _("Device (offline)");
  }
  std::string search_text = id + " " + label + " device";
  if (offline) {
    search_text += " offline";
  }
  items->push_back(PaletteItem{
      .kind = PaletteKind::Device,
      .id = std::move(id),
      .title = label,
      .text = std::move(label),
      .comment = std::move(comment),
      .search_text = std::move(search_text),
      .provider_id = {},
      .model_id = {},
      .command_token = {},
      .active = active,
  });
}

void AppendDeviceItems(std::string_view active_target,
                       const std::vector<vinput::pulse::DeviceInfo>& devices, bool has_snapshot,
                       std::vector<PaletteItem>* items) {
  const std::string active = vinput::pulse::ResolveCaptureTarget(active_target).source_name;
  const bool default_active = active.empty();
  AppendDeviceItem("default", _("System default"), default_active, false, items);
  bool active_found = false;
  for (const auto& device : devices) {
    if (device.name.empty() || device.name == "default") {
      continue;
    }
    const bool is_active = !default_active && device.name == active;
    if (is_active) {
      active_found = true;
    }
    if (device.is_sink_monitor && !is_active) {
      continue;
    }
    AppendDeviceItem(device.name, device.description, is_active, false, items);
  }
  if (!default_active && !active_found) {
    AppendDeviceItem(active, active, true, has_snapshot, items);
  }
}

PaletteActionOutcome ExecuteDevice(const PaletteItem& item) {
  auto config = LoadCoreConfig();
  config.global.captureDevice = item.id;
  if (!SaveCoreConfig(config)) {
    return PaletteError{.message = _("Failed to save device config.")};
  }
  return PaletteDone{
      .message =
          fmt::sprintf(_("Recording device set to '%s'."), PaletteItemDisplayTitle(item).c_str()),
      .updated_scene = {},
  };
}

PaletteActionOutcome ExecuteAsr(const PaletteItem& item, const PaletteBackendOps& ops) {
  auto config = LoadCoreConfig();
  const std::string display_title = PaletteItemDisplayTitle(item);
  const ModelManager models;
  if (auto selected = vinput::asr::ApplySelection(config, item.id, models); !selected) {
    return PaletteError{.message = std::move(selected).error()};
  }
  if (!SaveCoreConfig(config)) {
    return PaletteError{.message = _("Failed to save ASR config.")};
  }
  if (ops.reload_asr) {
    std::string reload_err;
    if (!ops.reload_asr(&reload_err)) {
      return PaletteError{.message =
                              reload_err.empty() ? _("Failed to reload ASR backend.") : reload_err};
    }
  }
  return PaletteDone{
      .message = fmt::sprintf(_("ASR switch requested for '%s'."), display_title.c_str()),
      .updated_scene = {},
  };
}

PaletteActionOutcome ExecuteProcess(const PaletteItem& item, const PaletteBackendOps& ops) {
  bool running = vinput::client::IsRunning(item.id);
  std::vector<vinput::dbus::ClientStatus> statuses;
  if (ops.get_client_statuses && ops.get_client_statuses(&statuses)) {
    const auto it = std::ranges::find_if(statuses, [&](const auto& s) { return s.id == item.id; });
    if (it != statuses.end()) {
      running = it->running;
    }
  }
  const std::string display_title = PaletteItemDisplayTitle(item);
  std::string err;
  if (running) {
    if (!ops.stop_client || !ops.stop_client(item.id, &err)) {
      return PaletteError{.message = err.empty() ? _("Failed to stop client.") : err};
    }
    return PaletteDone{
        .message = fmt::sprintf(_("Client '%s' stopped."), display_title.c_str()),
        .updated_scene = {},
    };
  }
  if (!ops.start_client || !ops.start_client(item.id, &err)) {
    return PaletteError{.message = err.empty() ? _("Failed to start client.") : err};
  }
  return PaletteDone{
      .message = fmt::sprintf(_("Client '%s' started."), display_title.c_str()),
      .updated_scene = {},
  };
}

} // namespace

void PaletteSession::Reload(const std::vector<vinput::dbus::ClientStatus>* cached_statuses) {
  ReloadFromConfig(LoadCoreConfig(), cached_statuses);
}

void PaletteSession::ReloadFromConfig(
    const CoreConfig& config, const std::vector<vinput::dbus::ClientStatus>* cached_statuses) {
  selected_device_ = config.global.captureDevice;
  items_.clear();
  AppendCommandItems(&items_);

  const auto i18n_map =
      vinput::registry::LoadMergedCachedI18nMap(vinput::registry::DetectPreferredLocale(), nullptr);

  AppendModelItems(config, &items_);
  AppendAsrItems(config, i18n_map, &items_);
  AppendSceneItems(config, &items_);
  AppendDeviceItems(selected_device_, devices_, HasDeviceSnapshot(), &items_);

  std::unordered_map<std::string, vinput::dbus::ClientStatus> status_map;
  if (cached_statuses != nullptr) {
    for (const auto& st : *cached_statuses) {
      status_map.emplace(st.id, st);
    }
  }
  AppendClientGroup(config.triggers, true, status_map, i18n_map, &items_);
  AppendClientGroup(config.receivers, false, status_map, i18n_map, &items_);
  RefreshFilter();
}

int PaletteSession::ReloadPreservingFocus(
    const std::vector<vinput::dbus::ClientStatus>* cached_statuses, int focused_index) {
  const auto target = FocusTargetAt(focused_index);
  Reload(cached_statuses);
  return ResolveFocusAfter(target);
}

void PaletteSession::SetQuery(std::string query) {
  const bool was_device = IsDeviceQuery();
  query_ = std::move(query);
  const bool is_device = IsDeviceQuery();
  if (device_query_phase_ == DeviceQueryPhase::Failed && (!is_device || !was_device)) {
    device_query_phase_ = DeviceQueryPhase::Idle;
  }
  RefreshFilter();
}

void PaletteSession::SetDeviceProbe(vinput::pulse::DeviceQuery::ProbeFn probe) {
  if (device_query_phase_ == DeviceQueryPhase::Running) {
    device_query_phase_ = DeviceQueryPhase::Idle;
  }
  device_query_.SetProbe(std::move(probe));
}

bool PaletteSession::IsDeviceQuery() const {
  const ParsedQuery parsed = ParseQuery(query_);
  return parsed.command != nullptr && parsed.command->target == PaletteKind::Device;
}

bool PaletteSession::StartDeviceQueryIfNeeded() {
  if (!IsDeviceQuery()) {
    return false;
  }
  if (device_query_phase_ == DeviceQueryPhase::Succeeded ||
      device_query_phase_ == DeviceQueryPhase::Failed) {
    return false;
  }
  if (device_query_phase_ == DeviceQueryPhase::Running) {
    return true;
  }
  if (!device_query_.Start()) {
    device_query_phase_ = DeviceQueryPhase::Failed;
    return false;
  }
  device_query_phase_ = DeviceQueryPhase::Running;
  return true;
}

DevicePollResult PaletteSession::PollDeviceQuery(int focused_index) {
  if (device_query_phase_ != DeviceQueryPhase::Running) {
    return {.status = DeviceQueryStatus::CompletedNoRedraw, .focus_index = -1};
  }
  auto snapshot = device_query_.Poll();
  if (!snapshot.has_value()) {
    return {.status = DeviceQueryStatus::Pending, .focus_index = -1};
  }
  if (!snapshot->sources_complete) {
    device_query_phase_ = DeviceQueryPhase::Failed;
    return {.status = DeviceQueryStatus::CompletedNoRedraw, .focus_index = -1};
  }
  const auto before = CaptureVisibleRows();
  const int focus = UpdateDevices(std::move(*snapshot), focused_index);
  if (before == CaptureVisibleRows()) {
    return {.status = DeviceQueryStatus::CompletedNoRedraw, .focus_index = -1};
  }
  return {
      .status = DeviceQueryStatus::CompletedRefresh,
      .focus_index = focus,
  };
}

void PaletteSession::CancelDeviceQuery() {
  device_query_.Cancel();
  if (device_query_phase_ == DeviceQueryPhase::Running) {
    device_query_phase_ = DeviceQueryPhase::Idle;
  }
}

int PaletteSession::UpdateDevices(vinput::pulse::AudioServerSnapshot snapshot, int focused_index) {
  if (!snapshot.sources_complete) {
    device_query_phase_ = DeviceQueryPhase::Failed;
    return focused_index;
  }
  const auto target = FocusTargetAt(focused_index);
  devices_ = std::move(snapshot.sources);
  device_query_phase_ = DeviceQueryPhase::Succeeded;
  std::erase_if(items_, [](const PaletteItem& item) { return item.kind == PaletteKind::Device; });
  AppendDeviceItems(selected_device_, devices_, HasDeviceSnapshot(), &items_);
  RefreshFilter();
  return ResolveFocusAfter(target);
}

void PaletteSession::Clear() {
  CancelDeviceQuery();
  device_query_phase_ = DeviceQueryPhase::Idle;
  query_.clear();
  items_.clear();
  filtered_indices_.clear();
  devices_.clear();
}

std::optional<PaletteSession::FocusTarget> PaletteSession::FocusTargetAt(int visible_index) const {
  if (visible_index < 0) {
    return std::nullopt;
  }
  const auto* item = VisibleItem(static_cast<std::size_t>(visible_index));
  if (item == nullptr) {
    return std::nullopt;
  }
  return FocusTarget{.kind = item->kind, .id = item->id};
}

std::vector<PaletteSession::VisibleRow> PaletteSession::CaptureVisibleRows() const {
  std::vector<VisibleRow> rows;
  rows.reserve(filtered_indices_.size());
  for (const std::size_t idx : filtered_indices_) {
    const auto& item = items_[idx];
    rows.push_back(VisibleRow{
        .kind = item.kind,
        .id = item.id,
        .text = item.text,
        .comment = item.comment,
        .active = item.active,
    });
  }
  return rows;
}

int PaletteSession::ResolveFocusAfter(const std::optional<FocusTarget>& target) const noexcept {
  if (filtered_indices_.empty()) {
    return -1;
  }
  if (target.has_value()) {
    if (const int matched = FindVisibleIndex(target->kind, target->id); matched >= 0) {
      return matched;
    }
  }
  return ActiveVisibleIndex();
}

void PaletteSession::RefreshFilter() {
  const ParsedQuery parsed = ParseQuery(query_);
  filtered_indices_.clear();
  for (std::size_t i = 0; i < items_.size(); ++i) {
    if (IsVisible(items_[i], parsed, query_)) {
      filtered_indices_.push_back(i);
    }
  }
}

const PaletteItem* PaletteSession::VisibleItem(std::size_t visible_index) const noexcept {
  if (visible_index >= filtered_indices_.size()) {
    return nullptr;
  }
  return &items_[filtered_indices_[visible_index]];
}

int PaletteSession::ActiveVisibleIndex() const noexcept {
  for (std::size_t i = 0; i < filtered_indices_.size(); ++i) {
    if (items_[filtered_indices_[i]].active) {
      return static_cast<int>(i);
    }
  }
  return filtered_indices_.empty() ? -1 : 0;
}

int PaletteSession::FindVisibleIndex(PaletteKind kind, std::string_view id) const noexcept {
  for (std::size_t i = 0; i < filtered_indices_.size(); ++i) {
    const auto& item = items_[filtered_indices_[i]];
    if (item.kind == kind && item.id == id) {
      return static_cast<int>(i);
    }
  }
  return -1;
}

std::string PaletteSession::MenuTitle() const {
  const ParsedQuery parsed = ParseQuery(query_);
  if (parsed.command != nullptr) {
    std::string title = _(parsed.command->title_msgid);
    if (!parsed.terms.empty()) {
      return title + ": " + parsed.terms;
    }
    return title;
  }
  if (!parsed.slash_mode && !parsed.terms.empty()) {
    return fmt::sprintf(_("Search: %s"), parsed.terms.c_str());
  }
  return _("Command Palette");
}

PaletteActionOutcome PaletteSession::ExecuteVisible(std::size_t visible_index,
                                                    const PaletteBackendOps& ops) const {
  const PaletteItem* item = VisibleItem(visible_index);
  if (item == nullptr) {
    return PaletteDone{.message = {}, .updated_scene = {}};
  }
  switch (item->kind) {
  case PaletteKind::CommandEntry:
    return PaletteContinueQuery{.next_query = "/" + item->command_token + " "};
  case PaletteKind::Asr:
    return ExecuteAsr(*item, ops);
  case PaletteKind::Scene: {
    auto config = LoadCoreConfig();
    config.scenes.activeScene = item->id;
    if (!SaveCoreConfig(config)) {
      return PaletteError{.message = _("Failed to save scene config.")};
    }
    return PaletteDone{
        .message =
            fmt::sprintf(_("Scene switched to '%s'."), PaletteItemDisplayTitle(*item).c_str()),
        .updated_scene = item->id,
    };
  }
  case PaletteKind::CommandModel: {
    auto config = LoadCoreConfig();
    std::string err;
    if (!vinput::llm::SetActiveCommandModel(&config, item->provider_id, item->model_id, &err)) {
      return PaletteError{.message = err.empty() ? _("Failed to set command model.") : err};
    }
    return PaletteDone{
        .message = fmt::sprintf(_("Command model set to '%s / %s'."), item->provider_id.c_str(),
                                item->model_id.c_str()),
        .updated_scene = {},
    };
  }
  case PaletteKind::Process:
    return ExecuteProcess(*item, ops);
  case PaletteKind::Device:
    return ExecuteDevice(*item);
  }
  return PaletteDone{.message = {}, .updated_scene = {}};
}

std::string PaletteItemDisplayTitle(const PaletteItem& item) {
  if (!item.title.empty()) {
    return item.title;
  }
  if (!item.text.empty()) {
    return item.text;
  }
  return item.id;
}

void AppendCodepointUtf8(std::uint32_t cp, std::string* out) {
  if (out == nullptr || cp < 0x20U || cp == 0x7FU || cp > 0x10FFFFU) {
    return;
  }
  if (cp <= 0x7FU) {
    out->push_back(static_cast<char>(cp));
  } else if (cp <= 0x7FFU) {
    out->push_back(static_cast<char>(0xC0U | (cp >> 6U)));
    out->push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
  } else if (cp <= 0xFFFFU) {
    out->push_back(static_cast<char>(0xE0U | (cp >> 12U)));
    out->push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
    out->push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
  } else {
    out->push_back(static_cast<char>(0xF0U | (cp >> 18U)));
    out->push_back(static_cast<char>(0x80U | ((cp >> 12U) & 0x3FU)));
    out->push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
    out->push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
  }
}

} // namespace vinput::frontend

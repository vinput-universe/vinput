#include <atomic>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <future>
#include <iostream>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <variant>
#include <vector>

#include "common/audio/pulse_device.h"
#include "common/config/core_config.h"
#include "common/config/core_config_types.h"
#include "common/dbus/dbus_interface.h"
#include "common/frontend/hotkey.h"
#include "common/frontend/palette_core.h"
#include "common/frontend/palette_session.h"
#include "common/frontend/preedit_format.h"
#include "common/frontend/tap_hold.h"
#include "common/scene/postprocess_scene.h"
#include "common/utils/path_utils.h"

#include "scoped_snapshot_probe.h"
#include "scoped_xdg_config.h"

namespace {

namespace HotkeyModifier = vinput::frontend::HotkeyModifier;
using std::chrono::milliseconds;
using vinput::frontend::AppendCodepointUtf8;
using vinput::frontend::ComposeLivePreedit;
using vinput::frontend::DevicePollResult;
using vinput::frontend::DeviceQueryStatus;
using vinput::frontend::EvaluateTapHoldTiming;
using vinput::frontend::FormatHotkey;
using vinput::frontend::IsModifierKeysym;
using vinput::frontend::LimitPreviewText;
using vinput::frontend::NormalizeHotkeySpec;
using vinput::frontend::PaletteBackendOps;
using vinput::frontend::PaletteContinueQuery;
using vinput::frontend::PaletteDone;
using vinput::frontend::PaletteKind;
using vinput::frontend::PaletteSession;
using vinput::frontend::ParseHotkey;
using vinput::frontend::ParseTriggerMode;
using vinput::frontend::PopLastUtf8Char;
using vinput::frontend::ResolveLocalAsrProviderId;
using vinput::frontend::StatusPreeditText;
using vinput::frontend::TapHoldAction;
using vinput::frontend::TriggerMode;
using vinput::frontend::TriggerModeToString;
using vinput::frontend::TruncateUtf8TailBytes;
using vinput::frontend::WrapPreviewLines;

void Expect(bool cond, const char* msg) {
  if (!cond) {
    std::cerr << "FAIL: " << msg << "\n";
    std::exit(1);
  }
}

void TestTapHold() {
  Expect(EvaluateTapHoldTiming(TriggerMode::Hold, milliseconds(50)) == TapHoldAction::HoldStop,
         "Hold mode always stops on release");
  Expect(EvaluateTapHoldTiming(TriggerMode::Tap, milliseconds(500)) == TapHoldAction::TapToggle,
         "Tap mode always toggles on release");
  Expect(EvaluateTapHoldTiming(TriggerMode::Both, milliseconds(100)) == TapHoldAction::BothTapLock,
         "Both mode locks on short tap");
  Expect(EvaluateTapHoldTiming(TriggerMode::Both, milliseconds(200)) == TapHoldAction::HoldStop,
         "Both mode stops at threshold");
  Expect(ParseTriggerMode("tap") == TriggerMode::Tap, "ParseTriggerMode tap");
  Expect(ParseTriggerMode("HOLD") == TriggerMode::Hold, "ParseTriggerMode HOLD");
  Expect(ParseTriggerMode("unknown") == TriggerMode::Both, "ParseTriggerMode fallback");
  Expect(TriggerModeToString(TriggerMode::Tap) == "tap", "TriggerModeToString tap");
  Expect(TriggerModeToString(TriggerMode::Hold) == "hold", "TriggerModeToString hold");
  Expect(TriggerModeToString(TriggerMode::Both) == "both", "TriggerModeToString both");
}

void TestHotkeyParsing() {
  const auto alt_r = ParseHotkey("Alt_R");
  Expect(alt_r.has_value() && alt_r->modifiers == HotkeyModifier::kNone &&
             IsModifierKeysym(alt_r->keysym),
         "Alt_R parses as standalone modifier");
  if (alt_r.has_value()) {
    Expect(FormatHotkey(alt_r->keysym, HotkeyModifier::kAlt) == "Alt_R",
           "Standalone modifier formatting omits its own modifier bit");
    Expect(FormatHotkey(alt_r->keysym, HotkeyModifier::kControl) == "Control+Alt_R",
           "Modifier formatting preserves other modifier prefixes");
  }

  const auto combo = ParseHotkey("Ctrl+space");
  Expect(combo.has_value() && combo->modifiers == HotkeyModifier::kControl &&
             !IsModifierKeysym(combo->keysym),
         "Ctrl+space parses with Control modifier");
  Expect(NormalizeHotkeySpec("Ctrl+space") == std::optional<std::string>("Control+space"),
         "Ctrl+space normalizes to Control+space");
  Expect(!ParseHotkey("Ctrl+Space").has_value(), "Capitalized Space is rejected by XKB");
  Expect(!ParseHotkey("BadMod+a").has_value(), "Unknown modifier is rejected");
  Expect(!ParseHotkey("").has_value(), "Empty hotkey spec is rejected");

  Expect(NormalizeHotkeySpec("Page_Up") == std::optional<std::string>("Page_Up"),
         "Prior alias formats back as Page_Up");
  Expect(NormalizeHotkeySpec("KP_Page_Down") == std::optional<std::string>("KP_Page_Down"),
         "KP_Next alias formats back as KP_Page_Down");

  const auto menu = ParseHotkey("Menu");
  Expect(menu.has_value() && menu->keysym == 0xff67 && !IsModifierKeysym(menu->keysym),
         "Menu key parses as non-modifier keysym 0xff67");
  const auto xf86_menu = ParseHotkey("XF86MenuKB");
  Expect(xf86_menu.has_value() && xf86_menu->keysym == 0x1008ff65,
         "XF86MenuKB parses via xkbcommon");
}

void TestPaletteUtils() {
  CoreConfig cfg;
  Expect(ResolveLocalAsrProviderId(cfg) == "sherpa-onnx",
         "Empty providers falls back to sherpa-onnx");

  LocalAsrProvider custom;
  custom.id = "my-local-asr";
  cfg.asr.providers.emplace_back(custom);
  Expect(ResolveLocalAsrProviderId(cfg) == "my-local-asr",
         "Custom local ASR provider ID must be preserved");

  LocalAsrProvider second;
  second.id = "sherpa-onnx";
  cfg.asr.providers.emplace_back(second);
  cfg.asr.activeProvider = "sherpa-onnx";
  Expect(ResolveLocalAsrProviderId(cfg) == "sherpa-onnx",
         "Active local ASR provider ID takes precedence over first local provider");

  std::string text = "ab中";
  PopLastUtf8Char(&text);
  Expect(text == "ab", "PopLastUtf8Char removes full multi-byte UTF-8 char");
  PopLastUtf8Char(&text);
  Expect(text == "a", "PopLastUtf8Char removes ASCII char");
}

void TestPreeditFormatting() {
  Expect(std::string(StatusPreeditText(vinput::dbus::Status::Idle, false)).empty(),
         "Idle preedit text is empty");
  Expect(!std::string(StatusPreeditText(vinput::dbus::Status::Recording, false)).empty(),
         "Recording preedit text is non-empty");
  Expect(ComposeLivePreedit("", "fallback", 10) == "fallback",
         "Empty transcript uses fallback text");

  const std::string cjk = "这是一段非常长的中文实时识别预览文本用于验证按视觉列宽折叠";
  const std::string folded = LimitPreviewText(cjk, 20);
  Expect(folded.find("...") != std::string::npos, "Long CJK text is folded with ellipsis");
  Expect(folded.size() < cjk.size(), "Folded text is shorter than original");

  // WrapPreviewLines keeps every line without a hard line-count cap.
  Expect(WrapPreviewLines("", 20).empty(), "Empty text wraps to empty lines");
  const auto unwrapped = WrapPreviewLines(cjk, 0);
  Expect(unwrapped.size() == 1 && unwrapped.front() == cjk, "Zero width disables wrapping");

  const auto explicit_lf = WrapPreviewLines("hello\nworld", 60);
  Expect(explicit_lf.size() == 2 && explicit_lf[0] == "hello" && explicit_lf[1] == "world",
         "Explicit newline forces line break even within width");
  const auto blank_lf = WrapPreviewLines("a\n\nb", 60);
  Expect(blank_lf.size() == 3 && blank_lf[0] == "a" && blank_lf[1].empty() && blank_lf[2] == "b",
         "Consecutive newlines preserve empty line");
  const auto zero_lf = WrapPreviewLines("x\ny", 0);
  Expect(zero_lf.size() == 2 && zero_lf[0] == "x" && zero_lf[1] == "y",
         "Zero width still splits explicit newlines");

  const std::string hard_sample = "你好，1234567890abcde";
  const auto hard_wrapped = WrapPreviewLines(hard_sample, 10);
  Expect(hard_wrapped.size() == 3 && hard_wrapped[0] == "你好，1234" &&
             hard_wrapped[1] == "567890abcd" && hard_wrapped[2] == "e",
         "Hard wrap fills full visual width without stopping early at punctuation");

  const std::string mixed = "你好世界，这是一个很长的测试！And some ASCII words to wrap around.";
  const auto wrapped = WrapPreviewLines(mixed, 20);
  Expect(wrapped.size() >= 3, "Long mixed text wraps across multiple lines");
  std::string joined;
  for (const auto& line : wrapped) {
    joined.append(line);
  }
  Expect(joined == mixed, "Wrapped lines preserve every character in order");

  // TruncateUtf8TailBytes stays within byte cap and never splits a UTF-8 codepoint.
  Expect(TruncateUtf8TailBytes("short", 10) == "short", "Short text stays unchanged");
  Expect(TruncateUtf8TailBytes("你好世界", 2) == "..", "Tiny cap truncates ellipsis safely");
  std::string huge;
  while (huge.size() < 200) {
    huge.append("你好world ");
  }
  const std::string capped = TruncateUtf8TailBytes(huge, 50);
  Expect(capped.size() <= 50, "Truncated output respects byte limit");
  Expect(capped.starts_with("..."), "Truncated output starts with ellipsis");
  Expect((static_cast<unsigned char>(capped[3]) & 0xC0U) != 0x80U,
         "Truncated tail starts on a UTF-8 codepoint boundary");
}

void TestPaletteSession() {
  const vinput::test::ScopedXdgSandbox xdg_guard("vinput_test_frontend_session");
  PaletteSession session;
  session.Reload(nullptr);
  Expect(session.VisibleCount() == 5, "Default empty query lists 5 top-level palette commands");

  CoreConfig cfg;
  vinput::scene::Definition s1;
  s1.id = "raw";
  s1.label = "Raw";
  vinput::scene::Definition s2;
  s2.id = "translate";
  s2.label = "Translate";
  cfg.scenes.definitions = {s1, s2};
  cfg.scenes.activeScene = "translate";

  ClientSpec trig;
  trig.id = "trigger.demo";
  cfg.triggers.push_back(trig);
  const std::vector<vinput::dbus::ClientStatus> statuses = {
      {.id = "trigger.demo", .running = true, .pid = 4242},
  };

  session.ReloadFromConfig(cfg, &statuses);
  Expect(session.VisibleCount() == 5, "ReloadFromConfig starts with 5 commands");
  const auto outcome = session.ExecuteVisible(0, PaletteBackendOps{});
  Expect(std::holds_alternative<PaletteContinueQuery>(outcome),
         "Executing command entry returns PaletteContinueQuery");

  session.SetQuery("/scene ");
  Expect(session.VisibleCount() == 2, "/scene query lists configured scenes");
  Expect(session.ActiveVisibleIndex() == 1, "Active scene index is highlighted");
  Expect(session.FindVisibleIndex(PaletteKind::Scene, "translate") == 1,
         "FindVisibleIndex locates scene by identity");
  Expect(!session.MenuTitle().empty(), "MenuTitle returns non-empty title");

  session.SetQuery("/proc ");
  Expect(session.VisibleCount() == 1, "/proc query lists configured client");
  const auto* proc_item = session.VisibleItem(0);
  Expect(proc_item != nullptr && proc_item->active, "Cached running status marks process active");

  std::string utf8;
  AppendCodepointUtf8(U'A', &utf8);
  AppendCodepointUtf8(0x4E2DU, &utf8);
  Expect(utf8 == "A\xE4\xB8\xAD", "AppendCodepointUtf8 encodes ASCII and CJK");

  session.Clear();
  Expect(session.VisibleCount() == 0 && session.Query().empty(), "Clear resets query and items");
}

std::vector<vinput::pulse::DeviceInfo> SampleDevices() {
  return {
      {.name = "alsa_input.builtin", .description = "Built-in Microphone"},
      {.name = "alsa_input.usb", .description = "USB Microphone"},
      {.name = "alsa_output.speakers.monitor",
       .description = "Monitor of Speakers",
       .is_sink_monitor = true},
  };
}

CoreConfig DefaultConfigForDeviceTest() {
  CoreConfig config;
  std::string error;
  Expect(LoadBundledDefaultCoreConfig(&config, &error), "Bundled default config must load");
  return config;
}

void TestPaletteDeviceListing() {
  const vinput::test::ScopedXdgSandbox xdg_guard("vinput_test_frontend_listing");
  PaletteSession session;
  CoreConfig cfg = DefaultConfigForDeviceTest();
  cfg.global.captureDevice = "alsa_input.usb";
  session.ReloadFromConfig(cfg, nullptr);
  Expect(!session.HasDeviceSnapshot(), "Opening palette does not query audio devices");
  Expect(!session.IsDeviceQuery(), "Opening palette does not request device enumeration");
  Expect(session.VisibleCount() == 5, "Top-level palette includes /device");

  const int command_index = session.FindVisibleIndex(PaletteKind::CommandEntry, "device");
  Expect(command_index >= 0, "/device command is listed at top level");
  Expect(session.VisibleItem(command_index)->text == "/device (/d)",
         "/device exposes its short alias");
  const auto outcome = session.ExecuteVisible(command_index, PaletteBackendOps{});
  Expect(std::holds_alternative<PaletteContinueQuery>(outcome),
         "/device command entry enters device submenu");
  Expect(std::get<PaletteContinueQuery>(outcome).next_query == "/device ",
         "/device command entry continues with its submenu query");

  session.SetQuery("/device ");
  Expect(session.IsDeviceQuery(), "Entering /device requests a device snapshot");
  Expect(!session.HasDeviceSnapshot(), "Entering /device never blocks on introspection");
  Expect(session.VisibleCount() == 2, "Default and configured device are usable before snapshot");
  const int usb_focus = session.UpdateDevices({.default_source_name = {},
                                               .default_sink_name = {},
                                               .sources = SampleDevices(),
                                               .connected = false,
                                               .sources_complete = true},
                                              1);
  Expect(usb_focus == 2 && session.VisibleItem(usb_focus)->id == "alsa_input.usb",
         "Snapshot update preserves device focus by ID, not the old index");
  Expect(session.HasDeviceSnapshot(), "Completed device snapshot is retained");
  Expect(session.VisibleCount() == 3, "Device list includes default and physical inputs only");
  Expect(session.FindVisibleIndex(PaletteKind::Device, "default") == 0,
         "System default is always first");
  Expect(session.FindVisibleIndex(PaletteKind::Device, "alsa_input.builtin") == 1,
         "Built-in microphone is listed");
  Expect(session.FindVisibleIndex(PaletteKind::Device, "alsa_input.usb") == 2,
         "USB microphone is listed");
  Expect(session.VisibleItem(2)->text == "USB Microphone", "Device uses its friendly name");
  Expect(session.FindVisibleIndex(PaletteKind::Device, "alsa_output.speakers.monitor") == -1,
         "Sink monitor sources are hidden");
  Expect(session.ActiveVisibleIndex() == 2, "Configured microphone is marked active");
  Expect(session.UpdateDevices({.default_source_name = {},
                                .default_sink_name = {},
                                .sources = SampleDevices(),
                                .connected = false,
                                .sources_complete = true},
                               0) == 0,
         "Updating devices preserves an explicitly focused system-default item");

  session.SetQuery("/d usb");
  Expect(session.IsDeviceQuery() && session.VisibleCount() == 1,
         "/d alias supports filtering devices");
  session.ReloadFromConfig(cfg, nullptr);
  Expect(session.HasDeviceSnapshot() && session.VisibleCount() == 1,
         "Late client status reload preserves snapshot and current device query");
  Expect(session.VisibleItem(0)->id == "alsa_input.usb" && session.VisibleItem(0)->active,
         "Reload keeps current selection and filtered device identity");

  CoreConfig offline = cfg;
  offline.global.captureDevice = "alsa_input.offline";
  session.SetQuery("/device ");
  session.ReloadFromConfig(offline, nullptr);
  Expect(session.VisibleCount() == 4, "Configured offline device is preserved in the list");
  const int offline_index = session.FindVisibleIndex(PaletteKind::Device, "alsa_input.offline");
  Expect(offline_index > 0, "Configured offline device has its own item");
  const auto* offline_item = session.VisibleItem(offline_index);
  Expect(offline_item->active, "Offline configured device stays active instead of default");
  Expect(offline_item->comment.find("offline") != std::string::npos ||
             offline_item->comment.find("离线") != std::string::npos,
         "Offline configured device is labeled offline");
  Expect(session.ActiveVisibleIndex() == offline_index,
         "Offline configured device is highlighted as current selection");

  PaletteSession empty_session;
  CoreConfig default_cfg = cfg;
  default_cfg.global.captureDevice.clear();
  empty_session.ReloadFromConfig(default_cfg, nullptr);
  empty_session.SetQuery("/device ");
  empty_session.UpdateDevices({.default_source_name = {},
                               .default_sink_name = {},
                               .sources = {},
                               .connected = false,
                               .sources_complete = true});
  Expect(empty_session.VisibleCount() == 1 && empty_session.HasDeviceSnapshot(),
         "A successful empty source list still lists system default");
  Expect(empty_session.VisibleItem(0)->id == "default" && empty_session.VisibleItem(0)->active,
         "System default is active for an empty capture device");
  PaletteSession failed_session;
  failed_session.ReloadFromConfig(cfg, nullptr);
  failed_session.SetQuery("/device ");
  failed_session.UpdateDevices({.default_source_name = {},
                                .default_sink_name = {},
                                .sources = SampleDevices(),
                                .connected = false,
                                .sources_complete = false});
  Expect(!failed_session.HasDeviceSnapshot() && failed_session.VisibleCount() == 2,
         "Partial or failed source lists preserve default and configured device");
  Expect(failed_session.VisibleItem(1)->comment.find("offline") == std::string::npos &&
             failed_session.VisibleItem(1)->comment.find("离线") == std::string::npos,
         "Unavailable service cannot establish that the selected device is offline");
  failed_session.UpdateDevices({.default_source_name = {},
                                .default_sink_name = {},
                                .sources = {},
                                .connected = false,
                                .sources_complete = true});
  Expect(failed_session.HasDeviceSnapshot() && failed_session.VisibleCount() == 2,
         "Successful empty source list establishes absence of configured device");
  Expect(failed_session.VisibleItem(1)->comment.find("offline") != std::string::npos ||
             failed_session.VisibleItem(1)->comment.find("离线") != std::string::npos,
         "Successful empty list marks the configured device offline");
  session.Clear();
  Expect(!session.HasDeviceSnapshot() && !session.IsDeviceQuery(),
         "Closing palette discards device snapshot and query");
}

void TestPaletteDeviceTargetNormalization() {
  const vinput::test::ScopedXdgSandbox xdg_guard("vinput_test_frontend_norm");
  PaletteSession session;
  CoreConfig cfg = DefaultConfigForDeviceTest();
  cfg.global.captureDevice = "  alsa_input.usb  ";
  session.ReloadFromConfig(cfg, nullptr);
  session.SetQuery("/device ");
  session.UpdateDevices({.default_source_name = {},
                         .default_sink_name = {},
                         .sources = SampleDevices(),
                         .connected = false,
                         .sources_complete = true});
  Expect(session.VisibleCount() == 3 && session.ActiveVisibleIndex() == 2,
         "Padded configured microphone matches the actual recording target");
  Expect(session.VisibleItem(2)->id == "alsa_input.usb" && session.VisibleItem(2)->active,
         "Audio server device identifiers remain unchanged");
  for (const auto* target : {"  @DEFAULT_SOURCE@  ", " default ", "   "}) {
    cfg.global.captureDevice = target;
    session.ReloadFromConfig(cfg, nullptr);
    Expect(session.VisibleCount() == 3 && session.ActiveVisibleIndex() == 0,
           "Padded default aliases mark system default active without an offline duplicate");
    Expect(session.VisibleItem(0)->id == "default" && session.VisibleItem(0)->active,
           "Menu default marker agrees with recording target resolution");
  }
}

void TestPaletteDeviceSelection() {
  const vinput::test::ScopedXdgSandbox xdg_guard("vinput_test_frontend_select");
  CoreConfig cfg = DefaultConfigForDeviceTest();
  cfg.global.captureDevice = "alsa_input.usb";
  Expect(SaveCoreConfig(cfg), "Device test config must save");

  PaletteSession session;
  session.ReloadFromConfig(cfg, nullptr);
  session.SetQuery("/device ");
  session.UpdateDevices({.default_source_name = {},
                         .default_sink_name = {},
                         .sources = SampleDevices(),
                         .connected = false,
                         .sources_complete = true});
  const int builtin_index = session.FindVisibleIndex(PaletteKind::Device, "alsa_input.builtin");
  Expect(builtin_index >= 0, "Built-in microphone must be selectable");
  cfg.preview.maxWidth = 73;
  Expect(SaveCoreConfig(cfg), "Save an unrelated edit after the palette opened");
  const auto builtin_outcome =
      session.ExecuteVisible(static_cast<std::size_t>(builtin_index), PaletteBackendOps{});
  Expect(std::holds_alternative<PaletteDone>(builtin_outcome),
         "Selecting a device returns a completed palette action");
  Expect(LoadCoreConfig().global.captureDevice == "alsa_input.builtin",
         "Selecting a device persists capture_device");
  Expect(LoadCoreConfig().preview.maxWidth == 73, "Device selection preserves later config edits");

  session.SetQuery("/device ");
  const int default_index = session.FindVisibleIndex(PaletteKind::Device, "default");
  Expect(default_index >= 0, "System default must be selectable");
  const auto default_outcome =
      session.ExecuteVisible(static_cast<std::size_t>(default_index), PaletteBackendOps{});
  Expect(std::holds_alternative<PaletteDone>(default_outcome),
         "Selecting system default returns a completed palette action");
  Expect(LoadCoreConfig().global.captureDevice == "default",
         "Selecting system default persists the default capture target");
  {
    std::ofstream file(vinput::path::CoreConfigPath());
    file << "{ invalid json";
  }
  const auto failed = session.ExecuteVisible(default_index, PaletteBackendOps{});
  Expect(std::holds_alternative<vinput::frontend::PaletteError>(failed),
         "Unwritable or corrupt config returns an error instead of success");
  std::ifstream file(vinput::path::CoreConfigPath());
  std::string text;
  std::getline(file, text);
  Expect(text == "{ invalid json", "Device selection never overwrites corrupt config");
}

DevicePollResult WaitForDevicePoll(PaletteSession& session, int focused_index = -1) {
  for (int i = 0; i < 400; ++i) {
    const auto res = session.PollDeviceQuery(focused_index);
    if (res.status != DeviceQueryStatus::Pending) {
      return res;
    }
    std::this_thread::sleep_for(milliseconds(5));
  }
  Expect(false, "Timed out waiting for controllable device probe");
  return {};
}

using vinput::test::ScopedSnapshotProbe;

void TestPaletteDeviceQueryLifecycle() {
  const vinput::test::ScopedXdgSandbox xdg_guard("vinput_test_frontend_lifecycle");
  CoreConfig cfg = DefaultConfigForDeviceTest();
  cfg.global.captureDevice = "alsa_input.usb";

  std::atomic<int> probe_calls{0};
  std::atomic<bool> probe_succeeds{false};

  PaletteSession session;
  {
    const ScopedSnapshotProbe probe([&](const std::stop_token&) {
      ++probe_calls;
      if (!probe_succeeds.load()) {
        return vinput::pulse::AudioServerSnapshot{
            .default_source_name = {},
            .default_sink_name = {},
            .sources = SampleDevices(),
            .connected = false,
            .sources_complete = false,
        };
      }
      return vinput::pulse::AudioServerSnapshot{
          .default_source_name = {},
          .default_sink_name = {},
          .sources = SampleDevices(),
          .connected = true,
          .sources_complete = true,
      };
    });

    session.ReloadFromConfig(cfg, nullptr);
    session.SetQuery("/device ");
    Expect(session.StartDeviceQueryIfNeeded(), "Entering /device starts async probe");
    const auto failed = WaitForDevicePoll(session, 1);
    Expect(failed.status == DeviceQueryStatus::CompletedNoRedraw,
           "Failed probe stops polling without forcing a redraw");
    Expect(!session.HasDeviceSnapshot() && session.VisibleCount() == 2,
           "Failed probe retains default and configured items without offline mark");
    Expect(probe_calls.load() == 1, "Initial probe ran once");

    session.SetQuery("/d usb");
    Expect(!session.StartDeviceQueryIfNeeded(), "Filter edits do not retry failed probe");
    session.ReloadFromConfig(cfg, nullptr);
    Expect(!session.StartDeviceQueryIfNeeded(), "Status reload does not retry failed probe");
    Expect(probe_calls.load() == 1, "Failed probe never loops on redraw or reload");

    session.SetQuery("/scene ");
    probe_succeeds.store(true);
    session.SetQuery("/device ");
    Expect(session.StartDeviceQueryIfNeeded(), "Re-entering /device retries after failure");
    const auto refreshed = WaitForDevicePoll(session, 1);
    Expect(refreshed.status == DeviceQueryStatus::CompletedRefresh && refreshed.focus_index == 2,
           "Successful retry restores focused device identity across reordered items");
    Expect(session.HasDeviceSnapshot() && session.VisibleCount() == 3,
           "Completed retry retains full device snapshot");
    Expect(probe_calls.load() == 2, "Retry ran once upon re-entry");
    session.Clear();
  }
  Expect(!session.HasDeviceSnapshot() && !session.IsDeviceQuery(),
         "Clear resets query and cached snapshot");

  std::promise<void> release_probe;
  const std::shared_future<void> gate = release_probe.get_future().share();
  {
    const ScopedSnapshotProbe probe([gate](const std::stop_token& stop) {
      while (!stop.stop_requested() &&
             gate.wait_for(milliseconds(5)) != std::future_status::ready) {
      }
      return vinput::pulse::AudioServerSnapshot{
          .default_source_name = {},
          .default_sink_name = {},
          .sources = SampleDevices(),
          .connected = !stop.stop_requested(),
          .sources_complete = !stop.stop_requested(),
      };
    });
    session.ReloadFromConfig(cfg, nullptr);
    session.SetQuery("/d");
    Expect(session.StartDeviceQueryIfNeeded(), "Typing /d starts async probe");
    session.SetQuery("/scene ");
    release_probe.set_value();
    const auto bg_done = WaitForDevicePoll(session, 0);
    Expect(bg_done.status == DeviceQueryStatus::CompletedNoRedraw,
           "In-flight probe finishing in another submenu caches without redrawing it");
    session.SetQuery("/device ");
    Expect(!session.StartDeviceQueryIfNeeded(),
           "Returning to /device uses cached snapshot without re-querying");
    Expect(session.HasDeviceSnapshot() && session.VisibleCount() == 3,
           "Cached snapshot from submenu switch is immediately visible");
    session.Clear();
  }

  std::promise<void> never_released;
  const std::shared_future<void> cancel_gate = never_released.get_future().share();
  std::atomic<bool> saw_stop{false};
  {
    const ScopedSnapshotProbe probe([cancel_gate, &saw_stop](const std::stop_token& stop) {
      while (!stop.stop_requested() &&
             cancel_gate.wait_for(milliseconds(5)) != std::future_status::ready) {
      }
      saw_stop.store(stop.stop_requested());
      return vinput::pulse::AudioServerSnapshot{};
    });
    session.ReloadFromConfig(cfg, nullptr);
    session.SetQuery("/device ");
    Expect(session.StartDeviceQueryIfNeeded(), "Probe starts before cancellation");
    session.CancelDeviceQuery();
    Expect(saw_stop.load(), "CancelDeviceQuery requests stop and joins worker");
    Expect(session.StartDeviceQueryIfNeeded(), "Canceled query can be restarted cleanly");
    session.CancelDeviceQuery();
  }
}

void TestPaletteFocusStrategy() {
  const vinput::test::ScopedXdgSandbox xdg_guard("vinput_test_frontend_focus");
  CoreConfig cfg = DefaultConfigForDeviceTest();
  cfg.global.captureDevice = "alsa_input.usb";
  cfg.triggers = {
      ClientSpec{.id = "trigger.a", .command = {}, .args = {}, .env = {}, .autoStart = false},
      ClientSpec{.id = "trigger.b", .command = {}, .args = {}, .env = {}, .autoStart = false}};
  Expect(SaveCoreConfig(cfg), "Save config for focus test");

  PaletteSession session;
  session.ReloadFromConfig(cfg, nullptr);
  session.SetQuery("/proc ");
  const std::vector<vinput::dbus::ClientStatus> first_statuses = {
      {.id = "trigger.a", .running = true, .pid = 100},
      {.id = "trigger.b", .running = false, .pid = -1},
  };
  Expect(session.ReloadPreservingFocus(&first_statuses, 1) == 1,
         "ReloadPreservingFocus keeps focused process by identity");

  cfg.triggers = {
      ClientSpec{.id = "trigger.b", .command = {}, .args = {}, .env = {}, .autoStart = false},
      ClientSpec{.id = "trigger.a", .command = {}, .args = {}, .env = {}, .autoStart = false}};
  Expect(SaveCoreConfig(cfg), "Save reordered triggers");
  Expect(session.ReloadPreservingFocus(&first_statuses, 1) == 0,
         "ReloadPreservingFocus tracks moved item across reload");

  cfg.triggers = {
      ClientSpec{.id = "trigger.a", .command = {}, .args = {}, .env = {}, .autoStart = false}};
  Expect(SaveCoreConfig(cfg), "Save config without previously focused trigger");
  Expect(session.ReloadPreservingFocus(&first_statuses, 0) == 0,
         "Missing focused item falls back to active item");

  session.SetQuery("/proc nonexistent");
  Expect(session.ActiveVisibleIndex() == -1, "Empty visible list yields focus index -1");
  Expect(session.ReloadPreservingFocus(&first_statuses, 0) == -1,
         "ReloadPreservingFocus returns -1 when visible list is empty");

  cfg.global.captureDevice = "alsa_input.usb";
  session.ReloadFromConfig(cfg, nullptr);
  session.SetQuery("/device ");
  const int fallback_active = session.UpdateDevices({.default_source_name = {},
                                                     .default_sink_name = {},
                                                     .sources = SampleDevices(),
                                                     .connected = false,
                                                     .sources_complete = true},
                                                    99);
  Expect(fallback_active == 2,
         "Out-of-range focus falls back to active device on snapshot refresh");
}

void TestOrdinarySearchLateDeviceRefresh() {
  const vinput::test::ScopedXdgSandbox xdg_guard("vinput_test_frontend_ordinary");
  CoreConfig cfg = DefaultConfigForDeviceTest();
  cfg.global.captureDevice = "alsa_input.usb";
  cfg.scenes.definitions.push_back(
      vinput::scene::Definition{.id = "alsa_input_scene",
                                .label = "Alsa Input Scene",
                                .prompt = {},
                                .provider_id = {},
                                .model = {},
                                .llm_max_candidates = vinput::scene::kDefaultLlmMaxCandidates,
                                .timeout_ms = vinput::scene::kDefaultTimeoutMs,
                                .context_lines = vinput::scene::kDefaultContextLines,
                                .raw_cand = true,
                                .raw_prev = true,
                                .builtin = false});
  Expect(SaveCoreConfig(cfg), "Save config for ordinary search test");

  std::promise<void> release_probe;
  const std::shared_future<void> gate = release_probe.get_future().share();
  PaletteSession session;
  {
    const ScopedSnapshotProbe probe([gate](const std::stop_token& stop) {
      while (!stop.stop_requested() &&
             gate.wait_for(milliseconds(5)) != std::future_status::ready) {
      }
      return vinput::pulse::AudioServerSnapshot{
          .default_source_name = {},
          .default_sink_name = {},
          .sources = SampleDevices(),
          .connected = true,
          .sources_complete = true,
      };
    });

    session.ReloadFromConfig(cfg, nullptr);
    session.SetQuery("/d");
    Expect(session.StartDeviceQueryIfNeeded(), "Entering /d starts probe");

    session.SetQuery("alsa_input");
    Expect(session.VisibleCount() == 2,
           "Ordinary search before snapshot lists scene and configured device");
    Expect(session.VisibleItem(0)->kind == PaletteKind::Scene &&
               session.VisibleItem(1)->id == "alsa_input.usb",
           "Ordinary search initially places USB mic at index 1");

    release_probe.set_value();
    const auto poll = WaitForDevicePoll(session, 1);
    Expect(poll.status == DeviceQueryStatus::CompletedRefresh && poll.focus_index == 2,
           "Late device snapshot during matching ordinary search requests redraw with preserved "
           "(kind, id) focus");
    Expect(session.VisibleCount() == 3 && session.VisibleItem(1)->id == "alsa_input.builtin" &&
               session.VisibleItem(2)->id == "alsa_input.usb",
           "Refreshed ordinary search inserts built-in mic before USB mic");
    Expect(std::holds_alternative<PaletteDone>(session.ExecuteVisible(1, PaletteBackendOps{})),
           "Digit selection after redraw chooses the item shown at index 1");
    Expect(LoadCoreConfig().global.captureDevice == "alsa_input.builtin",
           "Ordinary search selection persists the displayed built-in device");
    session.Clear();
  }

  std::promise<void> zero_match_release;
  const std::shared_future<void> zero_gate = zero_match_release.get_future().share();
  {
    const ScopedSnapshotProbe probe([zero_gate](const std::stop_token& stop) {
      while (!stop.stop_requested() &&
             zero_gate.wait_for(milliseconds(5)) != std::future_status::ready) {
      }
      return vinput::pulse::AudioServerSnapshot{
          .default_source_name = {},
          .default_sink_name = {},
          .sources = SampleDevices(),
          .connected = true,
          .sources_complete = true,
      };
    });
    session.ReloadFromConfig(cfg, nullptr);
    session.SetQuery("/d");
    Expect(session.StartDeviceQueryIfNeeded(), "Entering /d starts second probe");
    session.SetQuery("built");
    Expect(session.VisibleCount() == 0, "Ordinary search for built-in has 0 items before snapshot");
    zero_match_release.set_value();
    const auto zero_poll = WaitForDevicePoll(session, -1);
    Expect(zero_poll.status == DeviceQueryStatus::CompletedRefresh && zero_poll.focus_index == 0,
           "Late device snapshot expanding empty ordinary search requests redraw at index 0");
    Expect(session.VisibleCount() == 1 && session.VisibleItem(0)->id == "alsa_input.builtin",
           "Ordinary search exposes newly discovered built-in mic");
    Expect(std::holds_alternative<PaletteDone>(session.ExecuteVisible(0, PaletteBackendOps{})),
           "Selecting newly discovered device from ordinary search succeeds");
    session.Clear();
  }
}

} // namespace

namespace vinput::pulse {

AudioServerSnapshot QueryAudioServerSnapshot(int /*timeout_ms*/, const std::stop_token& stop) {
  return vinput::test::RunSnapshotProbe(stop);
}

} // namespace vinput::pulse

int main() {
  TestTapHold();
  TestHotkeyParsing();
  TestPaletteUtils();
  TestPreeditFormatting();
  TestPaletteSession();
  TestPaletteDeviceListing();
  TestPaletteDeviceTargetNormalization();
  TestPaletteDeviceSelection();
  TestPaletteDeviceQueryLifecycle();
  TestPaletteFocusStrategy();
  TestOrdinarySearchLateDeviceRefresh();
  std::cout << "test_frontend_core passed\n";
  return 0;
}

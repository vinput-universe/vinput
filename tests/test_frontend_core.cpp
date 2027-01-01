#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <optional>
#include <stdlib.h>
#include <string>
#include <system_error>
#include <unistd.h>
#include <variant>
#include <vector>

#include "common/config/core_config.h"
#include "common/config/core_config_types.h"
#include "common/dbus/dbus_interface.h"
#include "common/frontend/hotkey.h"
#include "common/frontend/palette_core.h"
#include "common/frontend/palette_session.h"
#include "common/frontend/preedit_format.h"
#include "common/frontend/tap_hold.h"
#include "common/scene/postprocess_scene.h"

namespace {

namespace HotkeyModifier = vinput::frontend::HotkeyModifier;
using std::chrono::milliseconds;
using vinput::frontend::AppendCodepointUtf8;
using vinput::frontend::ComposeLivePreedit;
using vinput::frontend::EvaluateTapHoldTiming;
using vinput::frontend::FormatHotkey;
using vinput::frontend::IsModifierKeysym;
using vinput::frontend::LimitPreviewText;
using vinput::frontend::NormalizeHotkeySpec;
using vinput::frontend::PaletteBackendOps;
using vinput::frontend::PaletteContinueQuery;
using vinput::frontend::PaletteDevice;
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

class ScopedTempXdgEnv {
public:
  ScopedTempXdgEnv() {
    dir_ = std::filesystem::temp_directory_path() /
           ("vinput-test-frontend-" + std::to_string(static_cast<long>(getpid())));
    std::error_code ec;
    std::filesystem::remove_all(dir_, ec);
    std::filesystem::create_directories(dir_ / "config", ec);
    std::filesystem::create_directories(dir_ / "cache", ec);
    SaveAndSet("XDG_CONFIG_HOME", (dir_ / "config").string(), &old_config_);
    SaveAndSet("XDG_CACHE_HOME", (dir_ / "cache").string(), &old_cache_);
  }

  ~ScopedTempXdgEnv() {
    Restore("XDG_CONFIG_HOME", old_config_);
    Restore("XDG_CACHE_HOME", old_cache_);
    std::error_code ec;
    std::filesystem::remove_all(dir_, ec);
  }

  ScopedTempXdgEnv(const ScopedTempXdgEnv&) = delete;
  ScopedTempXdgEnv& operator=(const ScopedTempXdgEnv&) = delete;
  ScopedTempXdgEnv(ScopedTempXdgEnv&&) = delete;
  ScopedTempXdgEnv& operator=(ScopedTempXdgEnv&&) = delete;

private:
  static void SaveAndSet(const char* name, const std::string& value,
                         std::optional<std::string>* backup) {
    if (const char* prev = std::getenv(name); prev != nullptr) {
      *backup = std::string(prev);
    }
    setenv(name, value.c_str(), 1);
  }

  static void Restore(const char* name, const std::optional<std::string>& backup) {
    if (backup.has_value()) {
      setenv(name, backup->c_str(), 1);
    } else {
      unsetenv(name);
    }
  }

  std::filesystem::path dir_;
  std::optional<std::string> old_config_;
  std::optional<std::string> old_cache_;
};

void TestPaletteSession() {
  const ScopedTempXdgEnv xdg_guard;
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

std::vector<PaletteDevice> SampleDevices() {
  return {
      {.id = "alsa_input.builtin", .label = "Built-in Microphone"},
      {.id = "alsa_input.usb", .label = "USB Microphone"},
      {.id = "alsa_output.speakers.monitor",
       .label = "Monitor of Speakers",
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
  const ScopedTempXdgEnv xdg_guard;
  int enumerate_calls = 0;
  PaletteSession session([&enumerate_calls] {
    ++enumerate_calls;
    return SampleDevices();
  });
  CoreConfig cfg = DefaultConfigForDeviceTest();
  cfg.global.captureDevice = "alsa_input.usb";
  session.ReloadFromConfig(cfg, nullptr);
  Expect(enumerate_calls == 0, "Device enumeration is deferred until /device is entered");
  Expect(session.VisibleCount() == 5, "Top-level palette includes /device");

  bool found_device_command = false;
  for (std::size_t i = 0; i < session.VisibleCount(); ++i) {
    const auto* item = session.VisibleItem(i);
    if (item == nullptr || item->kind != PaletteKind::CommandEntry || item->id != "device") {
      continue;
    }
    found_device_command = true;
    Expect(item->text == "/device (/d)", "/device exposes its short alias");
    const auto outcome = session.ExecuteVisible(i, PaletteBackendOps{});
    Expect(std::holds_alternative<PaletteContinueQuery>(outcome),
           "/device command entry enters device submenu");
    Expect(std::get<PaletteContinueQuery>(outcome).next_query == "/device ",
           "/device command entry continues with its submenu query");
  }
  Expect(found_device_command, "/device command is listed at top level");
  Expect(enumerate_calls == 0, "Expanding /device command entry does not enumerate by itself");

  session.SetQuery("/device ");
  Expect(enumerate_calls == 1, "Entering /device enumerates audio sources once");
  Expect(session.VisibleCount() == 3, "Device list includes default and physical inputs only");
  Expect(session.FindVisibleIndex(PaletteKind::Device, "default") == 0,
         "System default is always first");
  Expect(session.FindVisibleIndex(PaletteKind::Device, "alsa_input.builtin") == 1,
         "Built-in microphone is listed");
  Expect(session.FindVisibleIndex(PaletteKind::Device, "alsa_input.usb") == 2,
         "USB microphone is listed");
  Expect(session.FindVisibleIndex(PaletteKind::Device, "alsa_output.speakers.monitor") == -1,
         "Sink monitor sources are hidden");
  Expect(session.ActiveVisibleIndex() == 2, "Configured microphone is marked active");

  session.SetQuery("/d ");
  Expect(enumerate_calls == 1, "Device enumeration is cached for the current palette session");
  Expect(session.VisibleCount() == 3, "/d alias lists the same devices");

  CoreConfig offline = cfg;
  offline.global.captureDevice = "alsa_input.offline";
  session.ReloadFromConfig(offline, nullptr);
  Expect(enumerate_calls == 1, "Reloading palette config does not enumerate devices");
  session.SetQuery("/device ");
  Expect(enumerate_calls == 2, "Reopening /device refreshes devices");
  Expect(session.VisibleCount() == 4, "Configured offline device is preserved in the list");
  const int offline_index = session.FindVisibleIndex(PaletteKind::Device, "alsa_input.offline");
  Expect(offline_index > 0, "Configured offline device has its own item");
  const auto* offline_item = session.VisibleItem(static_cast<std::size_t>(offline_index));
  Expect(offline_item != nullptr && offline_item->active &&
             offline_item->id == "alsa_input.offline",
         "Offline configured device stays active instead of falling back to default");
  Expect(offline_item != nullptr && (offline_item->comment.find("offline") != std::string::npos ||
                                     offline_item->comment.find("离线") != std::string::npos),
         "Offline configured device is labeled offline");
  Expect(session.ActiveVisibleIndex() == offline_index,
         "Offline configured device is highlighted as current selection");

  PaletteSession empty_session([] { return std::vector<PaletteDevice>{}; });
  CoreConfig default_cfg = offline;
  default_cfg.global.captureDevice.clear();
  empty_session.ReloadFromConfig(default_cfg, nullptr);
  empty_session.SetQuery("/device ");
  Expect(empty_session.VisibleCount() == 1, "Unavailable audio service still lists system default");
  const auto* default_item = empty_session.VisibleItem(0);
  Expect(default_item != nullptr && default_item->id == "default" && default_item->active,
         "System default is active when configured capture device is default");
}

void TestPaletteDeviceSelection() {
  const ScopedTempXdgEnv xdg_guard;
  CoreConfig cfg = DefaultConfigForDeviceTest();
  cfg.global.captureDevice = "alsa_input.usb";
  Expect(SaveCoreConfig(cfg), "Device test config must save");

  PaletteSession session([] { return SampleDevices(); });
  session.ReloadFromConfig(cfg, nullptr);
  session.SetQuery("/device ");
  const int builtin_index = session.FindVisibleIndex(PaletteKind::Device, "alsa_input.builtin");
  Expect(builtin_index >= 0, "Built-in microphone must be selectable");
  const auto builtin_outcome =
      session.ExecuteVisible(static_cast<std::size_t>(builtin_index), PaletteBackendOps{});
  Expect(std::holds_alternative<PaletteDone>(builtin_outcome),
         "Selecting a device returns a completed palette action");
  Expect(LoadCoreConfig().global.captureDevice == "alsa_input.builtin",
         "Selecting a device persists capture_device");

  session.SetQuery("/device ");
  const int default_index = session.FindVisibleIndex(PaletteKind::Device, "default");
  Expect(default_index >= 0, "System default must be selectable");
  const auto default_outcome =
      session.ExecuteVisible(static_cast<std::size_t>(default_index), PaletteBackendOps{});
  Expect(std::holds_alternative<PaletteDone>(default_outcome),
         "Selecting system default returns a completed palette action");
  Expect(LoadCoreConfig().global.captureDevice == "default",
         "Selecting system default persists the default capture target");
}

} // namespace

int main() {
  TestTapHold();
  TestHotkeyParsing();
  TestPaletteUtils();
  TestPreeditFormatting();
  TestPaletteSession();
  TestPaletteDeviceListing();
  TestPaletteDeviceSelection();
  std::cout << "test_frontend_core passed\n";
  return 0;
}

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <fcitx-config/rawconfig.h>
#include <fcitx-utils/capabilityflags.h>
#include <fcitx-utils/event.h>
#include <fcitx-utils/i18n.h>
#include <fcitx-utils/key.h>
#include <fcitx-utils/keysym.h>
#include <fcitx-utils/keysymgen.h>
#include <fcitx/candidatelist.h>
#include <fcitx/event.h>
#include <fcitx/globalconfig.h>
#include <fcitx/inputcontext.h>
#include <fcitx/inputcontextmanager.h>
#include <fcitx/inputpanel.h>
#include <fcitx/instance.h>
#include <fcitx/text.h>
#include <filesystem>
#include <fstream>
#include <future>
#include <glaze/json/json_t.hpp>
#include <glaze/json/read.hpp>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "common/asr/recognition_result.h"
#include "common/audio/pulse_device.h"
#include "common/config/core_config.h"
#include "common/config/core_config_types.h"
#include "common/frontend/palette_session.h"
#include "common/frontend/tap_hold.h"
#include "common/json/json_access.h"
#include "common/utils/path_utils.h"

#include "core/vinput.h"
#include "scoped_snapshot_probe.h"
#include "scoped_xdg_config.h"

namespace {

constexpr auto kDeviceMenuClock = 1; // POSIX CLOCK_MONOTONIC
// sd-event treats accuracy=0 as a 250 ms coalescing window, not exact timing.
constexpr uint64_t kDeviceMenuTimerAccuracyUsec = 1;
constexpr auto kDeviceMenuSentinelDuration = std::chrono::milliseconds(80);
// The production probe polls every 50 ms with default sd-event accuracy. A worker
// call alone is not proof that the native callback has consumed the failure.
constexpr auto kNativeDeviceQueryWindow = std::chrono::milliseconds(50 + 250);

void expect(bool condition, const char* message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

class TestInputContext : public fcitx::InputContext {
public:
  explicit TestInputContext(fcitx::Instance& instance, const std::string& program = {})
      : fcitx::InputContext(instance.inputContextManager(), program) {
    created();
  }
  TestInputContext(const TestInputContext&) = delete;
  TestInputContext& operator=(const TestInputContext&) = delete;
  TestInputContext(TestInputContext&&) = delete;
  TestInputContext& operator=(TestInputContext&&) = delete;
  ~TestInputContext() override { destroy(); }
  [[nodiscard]] const char* frontend() const override { return "test"; }

  std::string last_committed;
  std::string last_preedit;

protected:
  void commitStringImpl(const std::string& str) override { last_committed = str; }
  void deleteSurroundingTextImpl(int, unsigned int) override {}
  void forwardKeyImpl(const fcitx::ForwardKeyEvent&) override {}
  void updatePreeditImpl() override { last_preedit = inputPanel().clientPreedit().toString(); }
};

void WriteHotkeysConfig(std::string_view trigger_mode, const std::vector<std::string>& trigger_keys,
                        const std::vector<std::string>& command_keys,
                        const std::vector<std::string>& menu_keys) {
  glz::json_t trigger_arr = glz::json_t::array_t{};
  for (const auto& k : trigger_keys) {
    trigger_arr.get_array().emplace_back(k);
  }
  glz::json_t command_arr = glz::json_t::array_t{};
  for (const auto& k : command_keys) {
    command_arr.get_array().emplace_back(k);
  }
  glz::json_t menu_arr = glz::json_t::array_t{};
  for (const auto& k : menu_keys) {
    menu_arr.get_array().emplace_back(k);
  }
  const glz::json_t root = {
      {"hotkeys",
       {
           {"trigger_mode", std::string(trigger_mode)},
           {"trigger_keys", std::move(trigger_arr)},
           {"command_keys", std::move(command_arr)},
           {"menu_keys", std::move(menu_arr)},
       }},
  };
  const auto path = vinput::path::CoreConfigPath();
  std::filesystem::create_directories(path.parent_path());
  std::ofstream out(path);
  out << vinput::json::ToText(root);
}

void TestEvaluateTapHoldTiming() {
  std::cout << "--- 0. Testing EvaluateTapHoldTiming Pure Helper (#577) ---\n";
  using Action = VinputEngine::TapHoldAction;
  using std::chrono::milliseconds;
  using vinput::frontend::TriggerMode;

  // Hold mode: always HoldStop regardless of duration
  expect(VinputEngine::EvaluateTapHoldTiming(TriggerMode::Hold, milliseconds(50)) ==
             Action::HoldStop,
         "Hold mode short duration must yield HoldStop");
  expect(VinputEngine::EvaluateTapHoldTiming(TriggerMode::Hold, milliseconds(500)) ==
             Action::HoldStop,
         "Hold mode long duration must yield HoldStop");

  // Tap mode: always TapToggle regardless of duration
  expect(VinputEngine::EvaluateTapHoldTiming(TriggerMode::Tap, milliseconds(50)) ==
             Action::TapToggle,
         "Tap mode short duration must yield TapToggle");
  expect(VinputEngine::EvaluateTapHoldTiming(TriggerMode::Tap, milliseconds(500)) ==
             Action::TapToggle,
         "Tap mode long duration must yield TapToggle");

  // Both mode: short duration (< 200ms) -> BothTapLock; duration >= 200ms -> HoldStop
  expect(VinputEngine::EvaluateTapHoldTiming(TriggerMode::Both, milliseconds(100)) ==
             Action::BothTapLock,
         "Both mode duration < 200ms must yield BothTapLock");
  expect(VinputEngine::EvaluateTapHoldTiming(TriggerMode::Both, milliseconds(200)) ==
             Action::HoldStop,
         "Both mode duration >= 200ms must yield HoldStop");
  expect(VinputEngine::EvaluateTapHoldTiming(TriggerMode::Both, milliseconds(350)) ==
             Action::HoldStop,
         "Both mode duration > 200ms must yield HoldStop");
}

void TestSingleModifierTap(TestInputContext& ic, VinputEngine& engine) {
  std::cout << "--- 1. Testing Single-Modifier Tap (Start & Stop) ---\n";
  // Press Alt_R -> arms pending timer, exclusively consumed
  fcitx::KeyEvent press_alt(&ic, fcitx::Key(FcitxKey_Alt_R), false);
  engine.handleKeyEvent(press_alt);
  expect(press_alt.filtered() && press_alt.accepted(),
         "Trigger press must be exclusively consumed");
  expect(engine.isPendingStart(), "Pressing trigger should arm pending start timer");

  // Release Alt_R quickly (< 300ms) -> Clean Tap triggers voice recording!
  fcitx::KeyEvent release_alt(&ic, fcitx::Key(FcitxKey_Alt_R), true);
  engine.handleKeyEvent(release_alt);
  expect(release_alt.filtered() && release_alt.accepted(),
         "Trigger release must be exclusively consumed");
  expect(!engine.isPendingStart(), "Pending start timer should be cleared on tap release");
}

void TestChordInterruption(TestInputContext& ic, VinputEngine& engine) {
  std::cout << "--- 2. Testing Alt_R + T Shortcut Combination (Chord Interruption) ---\n";
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  // Press Alt_R
  fcitx::KeyEvent chord_alt_p(&ic, fcitx::Key(FcitxKey_Alt_R), false);
  engine.handleKeyEvent(chord_alt_p);
  expect(chord_alt_p.filtered() && chord_alt_p.accepted(), "Alt_R press is consumed");
  expect(engine.isPendingStart(), "Pending start timer armed");

  // While Alt_R is held, user presses 'T' (e.g. Firefox Tools menu shortcut)
  fcitx::KeyEvent chord_t_p(&ic, fcitx::Key(FcitxKey_t, fcitx::KeyState::Alt), false);
  engine.handleKeyEvent(chord_t_p);
  expect(!chord_t_p.filtered() && !chord_t_p.accepted(),
         "T key must pass untouched to application");
  expect(!engine.isPendingStart(), "Intervening non-trigger key must cancel pending start timer");

  // User releases 'T'
  fcitx::KeyEvent chord_t_r(&ic, fcitx::Key(FcitxKey_t, fcitx::KeyState::Alt), true);
  engine.handleKeyEvent(chord_t_r);
  expect(!chord_t_r.filtered() && !chord_t_r.accepted(), "T release passes untouched");

  // User releases Alt_R -> Because it was interrupted, it must NEVER trigger voice recording!
  fcitx::KeyEvent chord_alt_r(&ic, fcitx::Key(FcitxKey_Alt_R), true);
  engine.handleKeyEvent(chord_alt_r);
  expect(chord_alt_r.filtered() && chord_alt_r.accepted(),
         "Interrupted Alt_R release is consumed without trigger");
  expect(!engine.isRecordingActive(), "Chord release must not start recording");
}

void TestChordInterruptionTapMode(TestInputContext& ic, VinputEngine& engine) {
  std::cout << "--- 2b. Testing Tap Mode Chord Interruption Regression (#577) ---\n";
  std::this_thread::sleep_for(std::chrono::milliseconds(100));

  WriteHotkeysConfig("tap", {"Alt_R", "F8"}, {"Control_R"}, {"Shift_R"});
  engine.reloadConfig();

  // 1. Positive control: Uninterrupted Alt_R release in Tap mode attempts to start recording
  ic.inputPanel().setPreedit(fcitx::Text());
  fcitx::KeyEvent tap_press(&ic, fcitx::Key(FcitxKey_Alt_R), false);
  engine.handleKeyEvent(tap_press);
  expect(tap_press.filtered() && tap_press.accepted(), "Tap Alt_R press is consumed");
  expect(engine.isPendingStart(), "Tap Alt_R press arms pending start");
  expect(ic.inputPanel().preedit().toString().empty(), "Tap mode press must not start recording");

  fcitx::KeyEvent tap_release(&ic, fcitx::Key(FcitxKey_Alt_R), true);
  engine.handleKeyEvent(tap_release);
  expect(tap_release.filtered() && tap_release.accepted(), "Tap Alt_R release is consumed");
  expect(!engine.isPendingStart(), "Tap Alt_R release clears pending start");
  expect(!ic.inputPanel().preedit().toString().empty(),
         "Uninterrupted Tap release must trigger start recording attempt");

  // 2. Interrupted release: Intervening key cancels hotkey; release must NOT attempt start
  ic.inputPanel().setPreedit(fcitx::Text());
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  fcitx::KeyEvent chord_press(&ic, fcitx::Key(FcitxKey_Alt_R), false);
  engine.handleKeyEvent(chord_press);
  expect(chord_press.filtered() && chord_press.accepted(), "Chord Alt_R press is consumed");
  expect(engine.isPendingStart(), "Chord Alt_R press arms pending start");

  fcitx::KeyEvent chord_key_p(&ic, fcitx::Key(FcitxKey_t, fcitx::KeyState::Alt), false);
  engine.handleKeyEvent(chord_key_p);
  expect(!chord_key_p.filtered() && !chord_key_p.accepted(), "T press passes untouched to app");
  expect(!engine.isPendingStart(), "Intervening key cancels pending start");

  fcitx::KeyEvent chord_key_r(&ic, fcitx::Key(FcitxKey_t, fcitx::KeyState::Alt), true);
  engine.handleKeyEvent(chord_key_r);
  expect(!chord_key_r.filtered() && !chord_key_r.accepted(), "T release passes untouched");

  fcitx::KeyEvent chord_release(&ic, fcitx::Key(FcitxKey_Alt_R), true);
  engine.handleKeyEvent(chord_release);
  expect(chord_release.filtered() && chord_release.accepted(),
         "Interrupted Alt_R release is consumed without trigger");
  expect(!engine.isRecordingActive(), "Interrupted Alt_R release must not start recording");
  expect(ic.inputPanel().preedit().toString().empty(),
         "Interrupted Alt_R release in Tap mode must NOT attempt to start recording");

  // Restore baseline config for subsequent tests
  WriteHotkeysConfig("both", {"Alt_R", "F8"}, {"Control_R"}, {"Shift_R"});
  engine.reloadConfig();
  ic.inputPanel().setPreedit(fcitx::Text());
}

void TestNonTriggerRegularKeys(TestInputContext& ic, VinputEngine& engine) {
  std::cout << "--- 3. Testing Non-Trigger Regular Keys (Alt_L + T) Pass-through ---\n";
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  // Left Alt (not in TriggerKey list) must pass through untouched
  fcitx::KeyEvent left_alt_p(&ic, fcitx::Key(FcitxKey_Alt_L), false);
  engine.handleKeyEvent(left_alt_p);
  expect(!left_alt_p.filtered() && !left_alt_p.accepted(), "Left Alt must pass through to app");

  fcitx::KeyEvent left_alt_r(&ic, fcitx::Key(FcitxKey_Alt_L), true);
  engine.handleKeyEvent(left_alt_r);
  expect(!left_alt_r.filtered() && !left_alt_r.accepted(),
         "Left Alt release must pass through to app");
}

void TestMultiTriggerIsolation(TestInputContext& ic, VinputEngine& engine) {
  std::cout << "--- 4. Testing Multi-Trigger Isolation ---\n";
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  // Press Trigger 1 (Alt_R)
  fcitx::KeyEvent multi_alt_p(&ic, fcitx::Key(FcitxKey_Alt_R), false);
  engine.handleKeyEvent(multi_alt_p);
  expect(engine.isPendingStart(), "Alt_R arms pending start timer");

  std::this_thread::sleep_for(std::chrono::milliseconds(100));

  // Pressing Trigger 2 (F8) cancels Trigger 1 without ambiguity
  fcitx::KeyEvent multi_f8_p(&ic, fcitx::Key(FcitxKey_F8), false);
  engine.handleKeyEvent(multi_f8_p);
  expect(multi_f8_p.filtered() && multi_f8_p.accepted(), "F8 press is consumed");

  // Releasing F8
  fcitx::KeyEvent multi_f8_r(&ic, fcitx::Key(FcitxKey_F8), true);
  engine.handleKeyEvent(multi_f8_r);
  expect(multi_f8_r.filtered() && multi_f8_r.accepted(), "F8 release is consumed");
  expect(!engine.isPendingStart(), "Pending start timer is cleared after F8 interaction");
}

std::string ExpectedPaletteText(std::string text, const std::string& comment) {
#ifdef VINPUT_FCITX5_CORE_HAVE_SET_COMMENT
  (void)comment;
#else
  text += "  " + comment;
#endif
  return text;
}

void TestPaletteComments(TestInputContext& ic) {
  const auto list = ic.inputPanel().candidateList();
  expect(list != nullptr && list->size() == 5, "Palette lists all five top-level commands");
  vinput::frontend::PaletteSession expected;
  expected.Reload(nullptr);
  for (int i = 0; i < list->size(); ++i) {
    const auto* item = expected.VisibleItem(static_cast<std::size_t>(i));
    expect(item != nullptr, "Expected palette item exists");
#ifdef VINPUT_FCITX5_CORE_HAVE_SET_COMMENT
    expect(list->candidate(i).comment().toString() == item->comment,
           "Modern Fcitx5 displays palette comments separately");
#endif
    expect(list->candidate(i).text().toString() == ExpectedPaletteText(item->text, item->comment),
           "Palette text includes comments when separate comments are unavailable");
  }
}

void TestMenuKeyTriggerAndCombination(TestInputContext& ic, VinputEngine& engine) {
  std::cout << "--- 5. Testing Menu Key (Shift_R) Release-Based Trigger & Combination ---\n";
  // 5a. Shift_R + A combination: Shift_R press is consumed, A interrupts and passes through,
  // Shift_R release is consumed without triggering palette
  fcitx::KeyEvent shift_p(&ic, fcitx::Key(FcitxKey_Shift_R), false);
  engine.handleKeyEvent(shift_p);
  expect(shift_p.filtered() && shift_p.accepted(), "Shift_R press is consumed");

  fcitx::KeyEvent key_a_p(&ic, fcitx::Key(FcitxKey_a), false);
  engine.handleKeyEvent(key_a_p);
  expect(!key_a_p.filtered() && !key_a_p.accepted(), "Key A passes through to client");

  fcitx::KeyEvent shift_r(&ic, fcitx::Key(FcitxKey_Shift_R), true);
  engine.handleKeyEvent(shift_r);
  expect(shift_r.filtered() && shift_r.accepted(),
         "Interrupted Shift_R release is consumed without triggering palette");

  // 5b. Solo Shift_R tap: press and release are both consumed, release toggles palette
  fcitx::KeyEvent solo_shift_p(&ic, fcitx::Key(FcitxKey_Shift_R), false);
  engine.handleKeyEvent(solo_shift_p);
  expect(solo_shift_p.filtered() && solo_shift_p.accepted(), "Solo Shift_R press is consumed");

  fcitx::KeyEvent solo_shift_r(&ic, fcitx::Key(FcitxKey_Shift_R), true);
  engine.handleKeyEvent(solo_shift_r);
  expect(solo_shift_r.filtered() && solo_shift_r.accepted(),
         "Solo Shift_R release is consumed and triggers palette");
  TestPaletteComments(ic);

  // 5c. Second solo Shift_R tap: press and release are consumed, toggles palette closed
  fcitx::KeyEvent close_shift_p(&ic, fcitx::Key(FcitxKey_Shift_R), false);
  engine.handleKeyEvent(close_shift_p);
  expect(close_shift_p.filtered() && close_shift_p.accepted(), "Close Shift_R press is consumed");

  fcitx::KeyEvent close_shift_r(&ic, fcitx::Key(FcitxKey_Shift_R), true);
  engine.handleKeyEvent(close_shift_r);
  expect(close_shift_r.filtered() && close_shift_r.accepted(),
         "Close Shift_R release is consumed and closes palette");
}

void TestPaletteMenuPaginationAndSelection(fcitx::Instance& instance, TestInputContext& ic,
                                           VinputEngine& engine) {
  std::cout << "--- 6. Testing Palette Menu Pagination & Selection (pageSize = 2, #401) ---\n";
  fcitx::RawConfig global_config;
  global_config.setValueByPath("Behavior/DefaultPageSize", "2");
  instance.globalConfig().load(global_config);
  expect(instance.globalConfig().defaultPageSize() == 2, "defaultPageSize must be configured to 2");

  // 6a. Open palette menu via Shift_R tap
  fcitx::KeyEvent open_p(&ic, fcitx::Key(FcitxKey_Shift_R), false);
  engine.handleKeyEvent(open_p);
  fcitx::KeyEvent open_r(&ic, fcitx::Key(FcitxKey_Shift_R), true);
  engine.handleKeyEvent(open_r);

  auto candidate_list = ic.inputPanel().candidateList();
  expect(candidate_list != nullptr, "Candidate list must be present after opening palette");
  auto* pageable = candidate_list->toPageable();
  expect(pageable != nullptr, "Candidate list must implement PageableCandidateList");
  expect(pageable->totalPages() == 3, "5 command entries with pageSize 2 must form 3 pages");
  expect(pageable->currentPage() == 0, "Initial page must be page 0");
  expect(candidate_list->size() == 2, "First page must contain 2 candidates");
  expect(candidate_list->candidate(0).text().toString() ==
             ExpectedPaletteText("/model (/m)", _("Switch command model")),
         "First candidate must be /model (/m)");
  expect(candidate_list->candidate(1).text().toString() ==
             ExpectedPaletteText("/asr (/a)", _("Switch ASR provider or model")),
         "Second candidate must be /asr (/a)");

  // 6b. Page down to page 1
  fcitx::KeyEvent pgdn(&ic, fcitx::Key(FcitxKey_Page_Down), false);
  engine.handleKeyEvent(pgdn);
  expect(pgdn.filtered() && pgdn.accepted(), "Page_Down must be filtered and accepted");
  expect(pageable->currentPage() == 1, "Pageable current page must now be 1");
  expect(candidate_list->size() == 2, "Second page must contain remaining 2 candidates");
  expect(candidate_list->candidate(0).text().toString() ==
             ExpectedPaletteText("/scene (/s)", _("Switch dictation scene")),
         "Page 1 first candidate must be /scene (/s)");
  expect(candidate_list->candidate(1).text().toString() ==
             ExpectedPaletteText("/proc (/p)", _("Manage client processes")),
         "Page 1 second candidate must be /proc (/p)");

  fcitx::KeyEvent pgdn_device(&ic, fcitx::Key(FcitxKey_Page_Down), false);
  engine.handleKeyEvent(pgdn_device);
  expect(pgdn_device.filtered() && pgdn_device.accepted(), "Third-page navigation is consumed");
  expect(pageable->currentPage() == 2 && candidate_list->size() == 1,
         "Third page contains the remaining device command");
  expect(candidate_list->candidate(0).text().toString() ==
             ExpectedPaletteText("/device (/d)", _("Switch recording device")),
         "Third-page candidate is /device with its description");
  fcitx::KeyEvent pgup_scene(&ic, fcitx::Key(FcitxKey_Page_Up), false);
  engine.handleKeyEvent(pgup_scene);
  expect(pgup_scene.filtered() && pgup_scene.accepted() && pageable->currentPage() == 1,
         "Return to the scene/process page before testing selection");

  // 6c. Select first candidate on page 1 with digit key '1' (digitSelection() == 0)
  fcitx::KeyEvent digit_1_p(&ic, fcitx::Key(FcitxKey_1), false);
  engine.handleKeyEvent(digit_1_p);
  expect(digit_1_p.filtered() && digit_1_p.accepted(),
         "Digit 1 on page 1 must select candidate 0 on page 1 (/scene)");

  fcitx::KeyEvent digit_1_r(&ic, fcitx::Key(FcitxKey_1), true);
  engine.handleKeyEvent(digit_1_r);
  expect(digit_1_r.filtered() && digit_1_r.accepted(), "Digit 1 release must be consumed");

  // Verify /scene was actually selected: menu remains open and title updates to reflect Scene
  candidate_list = ic.inputPanel().candidateList();
  expect(candidate_list != nullptr, "Menu must stay open after command entry selection");
  expect(ic.inputPanel().auxUp().toString().find(_("Scene")) != std::string::npos,
         "Menu title must reflect Scene after selecting /scene with digit 1");

  // Close menu with Escape keys
  fcitx::KeyEvent esc_p1(&ic, fcitx::Key(FcitxKey_Escape), false);
  engine.handleKeyEvent(esc_p1);
  fcitx::KeyEvent esc_r1(&ic, fcitx::Key(FcitxKey_Escape), true);
  engine.handleKeyEvent(esc_r1);
  fcitx::KeyEvent esc_p2(&ic, fcitx::Key(FcitxKey_Escape), false);
  engine.handleKeyEvent(esc_p2);
  fcitx::KeyEvent esc_r2(&ic, fcitx::Key(FcitxKey_Escape), true);
  engine.handleKeyEvent(esc_r2);
  expect(ic.inputPanel().candidateList() == nullptr || ic.inputPanel().candidateList()->empty(),
         "Escape must dismiss the palette menu");

  // 6d. Test Enter key selection with Down key navigation (selects /asr on page 0)
  fcitx::KeyEvent open2_p(&ic, fcitx::Key(FcitxKey_Shift_R), false);
  engine.handleKeyEvent(open2_p);
  fcitx::KeyEvent open2_r(&ic, fcitx::Key(FcitxKey_Shift_R), true);
  engine.handleKeyEvent(open2_r);

  fcitx::KeyEvent down_k(&ic, fcitx::Key(FcitxKey_Down), false);
  engine.handleKeyEvent(down_k);
  expect(down_k.filtered() && down_k.accepted(), "Down key must move cursor");

  fcitx::KeyEvent enter_k(&ic, fcitx::Key(FcitxKey_Return), false);
  engine.handleKeyEvent(enter_k);
  expect(enter_k.filtered() && enter_k.accepted(), "Enter key must select the candidate at cursor");

  // Verify /asr was actually selected by checking title reflects ASR
  candidate_list = ic.inputPanel().candidateList();
  expect(candidate_list != nullptr, "Menu must stay open after command entry selection");
  expect(ic.inputPanel().auxUp().toString().find(_("ASR")) != std::string::npos,
         "Menu title must reflect ASR after selecting /asr with Enter");

  // Close menu again
  fcitx::KeyEvent esc2_p1(&ic, fcitx::Key(FcitxKey_Escape), false);
  engine.handleKeyEvent(esc2_p1);
  fcitx::KeyEvent esc2_r1(&ic, fcitx::Key(FcitxKey_Escape), true);
  engine.handleKeyEvent(esc2_r1);
  fcitx::KeyEvent esc2_p2(&ic, fcitx::Key(FcitxKey_Escape), false);
  engine.handleKeyEvent(esc2_p2);
  fcitx::KeyEvent esc2_r2(&ic, fcitx::Key(FcitxKey_Escape), true);
  engine.handleKeyEvent(esc2_r2);

  // 6e. Test out-of-range digit selection on page 1 (2 candidates on page 1)
  // Pressing digit '3' (digitSelection() == 2) must not access out of bounds
  fcitx::KeyEvent open3_p(&ic, fcitx::Key(FcitxKey_Shift_R), false);
  engine.handleKeyEvent(open3_p);
  fcitx::KeyEvent open3_r(&ic, fcitx::Key(FcitxKey_Shift_R), true);
  engine.handleKeyEvent(open3_r);

  fcitx::KeyEvent pgdn3(&ic, fcitx::Key(FcitxKey_Page_Down), false);
  engine.handleKeyEvent(pgdn3);

  fcitx::KeyEvent digit_3_p(&ic, fcitx::Key(FcitxKey_3), false);
  engine.handleKeyEvent(digit_3_p);
  // An out-of-range digit candidate selection dismisses the menu safely
  expect(ic.inputPanel().candidateList() == nullptr || ic.inputPanel().candidateList()->empty(),
         "Out-of-range digit key on page 1 must dismiss menu without out-of-bounds access");

  // 6f. Test selecting /proc (/p) with digit key '2' on page 1 (selects candidate 1: /proc (/p))
  fcitx::KeyEvent open4_p(&ic, fcitx::Key(FcitxKey_Shift_R), false);
  engine.handleKeyEvent(open4_p);
  fcitx::KeyEvent open4_r(&ic, fcitx::Key(FcitxKey_Shift_R), true);
  engine.handleKeyEvent(open4_r);

  fcitx::KeyEvent pgdn4(&ic, fcitx::Key(FcitxKey_Page_Down), false);
  engine.handleKeyEvent(pgdn4);

  fcitx::KeyEvent digit_2_p(&ic, fcitx::Key(FcitxKey_2), false);
  engine.handleKeyEvent(digit_2_p);
  expect(digit_2_p.filtered() && digit_2_p.accepted(),
         "Digit 2 on page 1 must select candidate 1 on page 1 (/proc)");

  fcitx::KeyEvent digit_2_r(&ic, fcitx::Key(FcitxKey_2), true);
  engine.handleKeyEvent(digit_2_r);
  expect(digit_2_r.filtered() && digit_2_r.accepted(), "Digit 2 release must be consumed");

  // Verify /proc was actually selected: menu remains open and title updates to reflect Process
  candidate_list = ic.inputPanel().candidateList();
  expect(candidate_list != nullptr, "Menu must stay open after command entry selection");
  expect(ic.inputPanel().auxUp().toString().find(_("Process")) != std::string::npos,
         "Menu title must reflect Process after selecting /proc with digit 2");

  // Close menu again
  fcitx::KeyEvent esc4_p1(&ic, fcitx::Key(FcitxKey_Escape), false);
  engine.handleKeyEvent(esc4_p1);
  fcitx::KeyEvent esc4_r1(&ic, fcitx::Key(FcitxKey_Escape), true);
  engine.handleKeyEvent(esc4_r1);
  fcitx::KeyEvent esc4_p2(&ic, fcitx::Key(FcitxKey_Escape), false);
  engine.handleKeyEvent(esc4_p2);
  fcitx::KeyEvent esc4_r2(&ic, fcitx::Key(FcitxKey_Escape), true);
  engine.handleKeyEvent(esc4_r2);
}

void TestLifetimeTokenUafGuard(fcitx::Instance& instance) {
  std::cout << "--- 7. Testing VinputEngine lifetime_token_ UAF Guard ---\n";
  std::weak_ptr<bool> token;
  {
    const VinputEngine scoped_engine(&instance);
    token = scoped_engine.lifetimeToken();
    expect(!token.expired(), "lifetimeToken must be valid while engine is alive");
    auto shared = token.lock();
    expect(shared != nullptr && *shared, "lifetimeToken payload must be true");
  }
  expect(token.expired(), "lifetimeToken must expire immediately upon engine destruction");
}

void TestPaletteItemNotificationTitleAndProcMenu(TestInputContext& ic, VinputEngine& engine) {
  std::cout << "--- 8. Testing PaletteItemNotificationTitle & /proc Title Resolution (#727) ---\n";
  vinput::frontend::PaletteItem client_item;
  client_item.id = "trigger.vinput.web_remote";
  client_item.title = "Web Remote";
  client_item.text = "[Trigger] Web Remote";
  expect(vinput::frontend::PaletteItemDisplayTitle(client_item) == "Web Remote",
         "PaletteItemDisplayTitle must prefer title over id and prefixed text");

  vinput::frontend::PaletteItem text_fallback;
  text_fallback.id = "scene.custom";
  text_fallback.text = "Custom Scene";
  expect(vinput::frontend::PaletteItemDisplayTitle(text_fallback) == "Custom Scene",
         "PaletteItemDisplayTitle must fall back to text when title is empty");

  vinput::frontend::PaletteItem id_fallback;
  id_fallback.id = "raw.id";
  expect(vinput::frontend::PaletteItemDisplayTitle(id_fallback) == "raw.id",
         "PaletteItemDisplayTitle must fall back to id when title and text are empty");

  const vinput::test::ScopedXdgSandbox xdg("vinput_test_addon_i18n");
  vinput::test::ScopedXdgConfigDir::WriteLocalI18n(
      R"({"trigger.vinput.web_remote.title":"Web Remote"})");
  {
    std::ofstream cfg_out(vinput::path::VinputConfigDir() / "config.json");
    cfg_out
        << R"({"version":">=2.4.0","triggers":[{"id":"trigger.vinput.web_remote","command":"true","auto_start":false}]})";
  }

  fcitx::KeyEvent open_p(&ic, fcitx::Key(FcitxKey_Shift_R), false);
  engine.handleKeyEvent(open_p);
  fcitx::KeyEvent open_r(&ic, fcitx::Key(FcitxKey_Shift_R), true);
  engine.handleKeyEvent(open_r);

  fcitx::KeyEvent pgdn(&ic, fcitx::Key(FcitxKey_Page_Down), false);
  engine.handleKeyEvent(pgdn);
  fcitx::KeyEvent digit_2_p(&ic, fcitx::Key(FcitxKey_2), false);
  engine.handleKeyEvent(digit_2_p);
  fcitx::KeyEvent digit_2_r(&ic, fcitx::Key(FcitxKey_2), true);
  engine.handleKeyEvent(digit_2_r);

  auto candidate_list = ic.inputPanel().candidateList();
  expect(candidate_list != nullptr && candidate_list->size() == 1,
         "/proc menu must list the configured trigger");
  const std::string candidate_text = candidate_list->candidate(0).text().toString();
  expect(candidate_text.find("Web Remote") != std::string::npos,
         "/proc candidate text must display localized title");
  expect(candidate_text.find("trigger.vinput.web_remote") == std::string::npos,
         "/proc candidate text must not display raw id when title exists");

  fcitx::KeyEvent esc_p1(&ic, fcitx::Key(FcitxKey_Escape), false);
  engine.handleKeyEvent(esc_p1);
  fcitx::KeyEvent esc_r1(&ic, fcitx::Key(FcitxKey_Escape), true);
  engine.handleKeyEvent(esc_r1);
  fcitx::KeyEvent esc_p2(&ic, fcitx::Key(FcitxKey_Escape), false);
  engine.handleKeyEvent(esc_p2);
  fcitx::KeyEvent esc_r2(&ic, fcitx::Key(FcitxKey_Escape), true);
  engine.handleKeyEvent(esc_r2);
}

void TestPanelOnlyPreview(fcitx::Instance& instance, VinputEngine& engine) {
  TestInputContext field(instance);
  engine.onInputContextFocusIn(&field);
  field.setEnablePreedit(true);
  field.setCapabilityFlags(fcitx::CapabilityFlag::Preedit);
  engine.enterRecordingStateForTest(&field);
  engine.handleRecognitionPartial("hello");
  expect(field.inputPanel().clientPreedit().empty() &&
             field.inputPanel().preedit().toString() == "hello",
         "Live preview must stay in the panel");
  engine.finishFrontendSessionForTest(&field);
  engine.onInputContextFocusOut(&field);
}

void TestInjectedPartialAndFocusTracking(fcitx::Instance& instance, TestInputContext& ic,
                                         VinputEngine& engine) {
  std::cout << "--- 10. Testing Injected Partial Preedit and Focus Tracking (#737) ---\n";

  // 1. Injected partial displays preedit when idle (no session)
  engine.onInputContextFocusIn(&ic);
  engine.handleRecognitionPartial("hello remote");
  expect(ic.inputPanel().preedit().toString() == "hello remote",
         "Injected partial must display live preedit without active session");

  // 2. Empty partial clears injected preedit
  engine.handleRecognitionPartial("");
  expect(ic.inputPanel().preedit().toString().empty(), "Empty partial must clear live preedit");

  // 3. Focus out clears injected preedit
  engine.handleRecognitionPartial("partial before blur");
  expect(ic.inputPanel().preedit().toString() == "partial before blur",
         "Preedit should be visible before blur");
  engine.onInputContextFocusOut(&ic);
  expect(ic.inputPanel().preedit().toString().empty(),
         "FocusOut must clear injected preedit when idle");

  // 4. FocusIn switches active input context without key event
  TestInputContext ic2(instance);
  engine.onInputContextFocusIn(&ic2);
  engine.handleRecognitionPartial("targeted to ic2");
  expect(ic2.inputPanel().preedit().toString() == "targeted to ic2",
         "Partial must route to newly focused input context (ic2)");
  engine.handleRecognitionPartial("");
  expect(ic2.inputPanel().preedit().toString().empty(), "ic2 preedit cleared");

  // Switch back to ic
  engine.onInputContextFocusIn(&ic);

  // 5. Concurrent final injection does not destroy active recording session
  engine.enterRecordingStateForTest(&ic);
  expect(engine.isRecordingActive(), "Recording state should be active");

  // Simulate an injected final recognition result while recording is active
  const std::string final_payload = vinput::result::Serialize(vinput::result::Payload{
      .commitText = "concurrent commit", .candidates = {}, .raw_tokens = {}});
  engine.handleRecognitionResultPayload(final_payload);

  expect(ic.last_committed == "concurrent commit",
         "Injected final payload must commit text directly");
  expect(engine.isRecordingActive(),
         "Active recording session must NOT be destroyed by concurrent injected result");

  // Cleanup active session
  engine.finishFrontendSessionForTest(&ic);
  expect(!engine.isRecordingActive(), "Session finished after cleanup");

  // 6. Regression: A blur -> delayed partial while no focus -> B focus -> final routes to B
  TestInputContext icA(instance);
  TestInputContext icB(instance);
  engine.onInputContextFocusIn(&icA);
  engine.handleRecognitionPartial("partial A");
  expect(icA.inputPanel().preedit().toString() == "partial A", "icA displays partial");

  // A blurs -> no focused context currently
  engine.onInputContextFocusOut(&icA);
  expect(icA.inputPanel().preedit().toString().empty(), "icA preedit cleared on blur");

  // Delayed partial arrives while no context is focused: must be dropped without retargeting A
  engine.handleRecognitionPartial("stale partial for A");
  expect(icA.inputPanel().preedit().toString().empty(), "Stale partial must not retarget icA");
  expect(icB.inputPanel().preedit().toString().empty(), "icB preedit must remain empty");

  // B gains focus
  engine.onInputContextFocusIn(&icB);

  // Final arrives from mobile
  const std::string final_for_b = vinput::result::Serialize(
      vinput::result::Payload{.commitText = "committed to B", .candidates = {}, .raw_tokens = {}});
  engine.handleRecognitionResultPayload(final_for_b);
  expect(icB.last_committed == "committed to B", "Final must commit to focused icB");
  expect(icA.last_committed.empty(), "Blurred icA must not receive commit");

  // 7. Showing multi-candidate menu -> delayed empty partial arrives -> candidates still selectable
  const std::string multi_cand_payload = vinput::result::Serialize(vinput::result::Payload{
      .commitText = "choice 1",
      .candidates =
          {
              vinput::result::Candidate{.text = "choice 1", .source = vinput::result::kSourceRaw},
              vinput::result::Candidate{.text = "choice 2", .source = vinput::result::kSourceLlm},
          },
      .raw_tokens = {},
  });
  engine.handleRecognitionResultPayload(multi_cand_payload);
  expect(icB.inputPanel().candidateList() != nullptr,
         "Candidate menu must be visible when multiple candidates exist");

  // Injected empty partial arrives: status_ic_ is not icB, so must not dismiss result menu
  engine.handleRecognitionPartial("");
  expect(icB.inputPanel().candidateList() != nullptr,
         "Candidate menu must remain open after empty partial");

  // Select candidate 2 with digit key 2
  fcitx::KeyEvent digit_2_p(&icB, fcitx::Key(FcitxKey_2), false);
  engine.handleKeyEvent(digit_2_p);
  fcitx::KeyEvent digit_2_r(&icB, fcitx::Key(FcitxKey_2), true);
  engine.handleKeyEvent(digit_2_r);
  expect(icB.last_committed == "choice 2", "Selected candidate 2 must be committed successfully");
  expect(icB.inputPanel().candidateList() == nullptr, "Candidate menu must close after selection");

  engine.onInputContextFocusOut(&icB);
}

std::vector<glz::json_t> ReadContextJsonLines(const std::filesystem::path& path) {
  std::ifstream ifs(path);
  expect(ifs.is_open(), "context.jsonl must exist after engine teardown");
  std::vector<glz::json_t> rows;
  for (std::string line; std::getline(ifs, line);) {
    if (line.empty()) {
      continue;
    }
    glz::json_t parsed;
    expect(!bool(glz::read_json(parsed, line)), "each context.jsonl line must be valid JSON");
    rows.push_back(std::move(parsed));
  }
  return rows;
}

void ExpectContextEntry(const glz::json_t& entry, std::string_view expected_source,
                        std::string_view expected_text, std::string_view expected_app) {
  expect(vinput::json::String(entry, "source") == expected_source,
         "context entry source must match");
  expect(vinput::json::String(entry, "text") == expected_text, "context entry text must match");
  expect(vinput::json::String(entry, "app") == expected_app, "context entry app must match");
}

void TestContextJournalAppField(fcitx::Instance& instance) {
  std::cout << "--- 11. Testing Context Journal App Field (#776) ---\n";
  const vinput::test::ScopedXdgSandbox xdg_ctx("vinput_test_ctx");
  {
    std::ofstream cfg_out(vinput::path::VinputConfigDir() / "config.json");
    cfg_out << R"({"version":">=3.0.0","scenes":{"active_scene":"__raw__","definitions":[)"
               R"({"id":"__raw__","label":"Raw","count":0,"context_lines":10}]}})";
  }

  {
    VinputEngine scoped_engine(&instance);
    TestInputContext ic_term(instance, "ftty");
    TestInputContext ic_browser(instance, "chromium");
    TestInputContext ic_empty(instance);

    // 1. User typing in terminal buffers without terminal punctuation, then
    // switching to browser flushes buffered terminal text with "ftty".
    scoped_engine.onInputContextFocusIn(&ic_term);
    ic_term.commitString("cargo");

    scoped_engine.onInputContextFocusIn(&ic_browser);
    ic_browser.commitString("hello.");

    // 2. Direct single-candidate LLM commit records "llm" with "chromium".
    const std::string direct_llm = vinput::result::Serialize(vinput::result::Payload{
        .commitText = "Formatted text.",
        .candidates = {vinput::result::Candidate{.text = "Formatted text.",
                                                 .source = vinput::result::kSourceLlm}},
        .raw_tokens = {},
    });
    scoped_engine.handleRecognitionResultPayload(direct_llm);

    // 3. Multi-candidate result records "asr" immediately and "llm" upon menu selection.
    const std::string multi_cand = vinput::result::Serialize(vinput::result::Payload{
        .commitText = "polished speech",
        .candidates =
            {
                vinput::result::Candidate{.text = "raw speech",
                                          .source = vinput::result::kSourceRaw},
                vinput::result::Candidate{.text = "polished speech",
                                          .source = vinput::result::kSourceLlm},
            },
        .raw_tokens = {},
    });
    scoped_engine.handleRecognitionResultPayload(multi_cand);
    scoped_engine.selectResultCandidate(1, &ic_browser);

    // 4. Empty program() records "app": "unknown".
    scoped_engine.onInputContextFocusIn(&ic_empty);
    ic_empty.commitString("plain text.");
    scoped_engine.onInputContextFocusOut(&ic_empty);
  }

  const auto rows = ReadContextJsonLines(vinput::path::ContextCachePath());
  expect(rows.size() == 6, "context.jsonl must contain all 6 recorded entries");
  ExpectContextEntry(rows[0], "user", "cargo", "ftty");
  ExpectContextEntry(rows[1], "user", "hello.", "chromium");
  ExpectContextEntry(rows[2], "llm", "Formatted text.", "chromium");
  ExpectContextEntry(rows[3], "asr", "raw speech", "chromium");
  ExpectContextEntry(rows[4], "llm", "polished speech", "chromium");
  ExpectContextEntry(rows[5], "user", "plain text.", "unknown");
}

void SendKeyTap(VinputEngine& engine, TestInputContext& ic, const fcitx::Key& key) {
  fcitx::KeyEvent press(&ic, key, false);
  engine.handleKeyEvent(press);
  fcitx::KeyEvent release(&ic, key, true);
  engine.handleKeyEvent(release);
}

void OpenDeviceSubmenu(VinputEngine& engine, TestInputContext& ic) {
  SendKeyTap(engine, ic, fcitx::Key(FcitxKey_Shift_R));
  fcitx::KeyEvent pgdn1(&ic, fcitx::Key(FcitxKey_Page_Down), false);
  engine.handleKeyEvent(pgdn1);
  fcitx::KeyEvent pgdn2(&ic, fcitx::Key(FcitxKey_Page_Down), false);
  engine.handleKeyEvent(pgdn2);
  SendKeyTap(engine, ic, fcitx::Key(FcitxKey_1));
}

void SelectDeviceSubmenuFromTop(VinputEngine& engine, TestInputContext& ic) {
  fcitx::KeyEvent pgdn1(&ic, fcitx::Key(FcitxKey_Page_Down), false);
  engine.handleKeyEvent(pgdn1);
  fcitx::KeyEvent pgdn2(&ic, fcitx::Key(FcitxKey_Page_Down), false);
  engine.handleKeyEvent(pgdn2);
  SendKeyTap(engine, ic, fcitx::Key(FcitxKey_1));
}

void SaveDeviceLoopConfig(VinputEngine& engine, const std::string& capture_device) {
  CoreConfig cfg;
  std::string err;
  expect(LoadBundledDefaultCoreConfig(&cfg, &err), "Bundled default config must load");
  cfg.hotkeys.triggerMode = "both";
  cfg.hotkeys.triggerKeys = {"Alt_R", "F8"};
  cfg.hotkeys.commandKeys = {"Control_R"};
  cfg.hotkeys.menuKeys = {"Shift_R"};
  cfg.global.captureDevice = capture_device;
  expect(SaveCoreConfig(cfg), "Device loop test config must save");
  engine.reloadConfig();
}

std::vector<vinput::pulse::DeviceInfo> LoopSampleDevices() {
  return {
      {.name = "alsa_input.builtin", .description = "Built-in Microphone"},
      {.name = "alsa_input.usb", .description = "USB Microphone"},
      {.name = "alsa_output.speakers.monitor",
       .description = "Monitor of Speakers",
       .is_sink_monitor = true},
  };
}

using vinput::test::ScopedSnapshotProbe;

struct AsyncDeviceLoopContext {
  AsyncDeviceLoopContext(fcitx::Instance& fcitx_instance, TestInputContext& input_context,
                         std::unique_ptr<VinputEngine> owned_engine)
      : instance(fcitx_instance), ic(input_context), engine(std::move(owned_engine)) {}

  AsyncDeviceLoopContext(const AsyncDeviceLoopContext&) = delete;
  AsyncDeviceLoopContext& operator=(const AsyncDeviceLoopContext&) = delete;
  AsyncDeviceLoopContext(AsyncDeviceLoopContext&&) = delete;
  AsyncDeviceLoopContext& operator=(AsyncDeviceLoopContext&&) = delete;

  ~AsyncDeviceLoopContext() { Shutdown(); }

  fcitx::Instance& instance;
  TestInputContext& ic;
  std::unique_ptr<VinputEngine> engine;

  enum class Phase : std::uint8_t {
    WaitCompletion,
    WaitFailureFinish,
    WaitFailureSentinel,
    WaitFilterSentinel,
    WaitRetryCompletion,
    WaitOrdinaryRefresh,
    WaitPreemptSentinel,
    WaitDestroySentinel,
    Done,
  };

  Phase phase = Phase::WaitCompletion;
  std::chrono::steady_clock::time_point sentinel_deadline;
  std::atomic<int> calls{0};
  std::atomic<bool> succeed{true};
  std::atomic<bool> saw_stop{false};
  std::promise<void> completion_gate;
  std::promise<void> ordinary_gate;
  std::promise<void> preempt_gate;
  std::promise<void> destroy_gate;
  std::unique_ptr<ScopedSnapshotProbe> active_probe;
  std::unique_ptr<TestInputContext> doomed_ic;
  std::string failure_message;
  bool cleanup_failed = false;

  void BeginSentinel(std::chrono::milliseconds duration = kDeviceMenuSentinelDuration) {
    sentinel_deadline = std::chrono::steady_clock::now() + duration;
  }

  [[nodiscard]] bool SentinelElapsed() const {
    return std::chrono::steady_clock::now() >= sentinel_deadline;
  }

  [[nodiscard]] const char* PhaseName() const {
    switch (phase) {
    case Phase::WaitCompletion:
      return "completion";
    case Phase::WaitFailureFinish:
      return "failure-finish";
    case Phase::WaitFailureSentinel:
      return "failure-sentinel";
    case Phase::WaitFilterSentinel:
      return "filter-sentinel";
    case Phase::WaitRetryCompletion:
      return "retry-completion";
    case Phase::WaitOrdinaryRefresh:
      return "ordinary-refresh";
    case Phase::WaitPreemptSentinel:
      return "preempt-sentinel";
    case Phase::WaitDestroySentinel:
      return "destroy-sentinel";
    case Phase::Done:
      return "done";
    }
    return "unknown";
  }

  [[nodiscard]] std::string DescribeState() const {
    const auto list = ic.inputPanel().candidateList();
    const auto* pageable = list != nullptr ? list->toPageable() : nullptr;
    return std::string("phase=") + PhaseName() + " calls=" + std::to_string(calls.load()) +
           " page=" + std::to_string(pageable != nullptr ? pageable->currentPage() : -1) +
           " pages=" + std::to_string(pageable != nullptr ? pageable->totalPages() : -1) +
           " cursor=" + std::to_string(list != nullptr ? list->cursorIndex() : -1) +
           " size=" + std::to_string(list != nullptr ? list->size() : -1) +
           " title=" + ic.inputPanel().auxUp().toString();
  }

  void CloseActiveMenus() {
    SendKeyTap(*engine, ic, fcitx::Key(FcitxKey_Escape));
    SendKeyTap(*engine, ic, fcitx::Key(FcitxKey_Escape));
  }

  template <typename Probe> void ReplaceProbe(Probe&& probe) {
    // If closing throws, do not replace the guard. The context's teardown will
    // destroy the engine and join the worker before releasing callback captures.
    CloseActiveMenus();
    active_probe.reset();
    active_probe = std::make_unique<ScopedSnapshotProbe>(std::forward<Probe>(probe));
  }

  void ReportCleanupFailure(const char* action, const char* detail) noexcept {
    cleanup_failed = true;
    std::fprintf(stderr, "Device menu cleanup failed during %s: %s\n", action, detail);
  }

  void Shutdown() noexcept {
    if (!engine) {
      return;
    }
    try {
      CloseActiveMenus();
    } catch (const std::exception& error) {
      ReportCleanupFailure("close", error.what());
    } catch (...) {
      ReportCleanupFailure("close", "unknown exception");
    }
    try {
      engine->onInputContextFocusOut(&ic);
    } catch (const std::exception& error) {
      ReportCleanupFailure("focus out", error.what());
    } catch (...) {
      ReportCleanupFailure("focus out", "unknown exception");
    }
    // Production engine teardown cancels the native source and joins DeviceQuery
    // even if closing or presentation failed. All ctx captures are alive here.
    engine.reset();
    active_probe.reset();
    doomed_ic = nullptr;
  }

  void StartCompletionPhase() {
    SaveDeviceLoopConfig(*engine, "alsa_input.usb");
    const std::shared_future<void> gate = completion_gate.get_future().share();
    ReplaceProbe([gate](const std::stop_token& stop) {
      while (!stop.stop_requested() &&
             gate.wait_for(std::chrono::milliseconds(5)) != std::future_status::ready) {
      }
      return vinput::pulse::AudioServerSnapshot{
          .default_source_name = {},
          .default_sink_name = {},
          .sources = LoopSampleDevices(),
          .connected = true,
          .sources_complete = true,
      };
    });
    OpenDeviceSubmenu(*engine, ic);
    auto list = ic.inputPanel().candidateList();
    expect(list != nullptr && list->size() == 2 && list->cursorIndex() == 1,
           "Initial device submenu highlights configured USB mic at index 1");
    completion_gate.set_value();
    phase = Phase::WaitCompletion;
  }

  void StartFailurePhase() {
    SaveDeviceLoopConfig(*engine, "alsa_input.usb");
    calls.store(0);
    succeed.store(false);
    ReplaceProbe([this](const std::stop_token&) {
      ++calls;
      return vinput::pulse::AudioServerSnapshot{
          .default_source_name = {},
          .default_sink_name = {},
          .sources = LoopSampleDevices(),
          .connected = succeed.load(),
          .sources_complete = succeed.load(),
      };
    });
    OpenDeviceSubmenu(*engine, ic);
    phase = Phase::WaitFailureFinish;
  }

  void StartOrdinarySearchPhase() {
    SaveDeviceLoopConfig(*engine, "alsa_input.usb");
    const std::shared_future<void> gate = ordinary_gate.get_future().share();
    ReplaceProbe([gate](const std::stop_token& stop) {
      while (!stop.stop_requested() &&
             gate.wait_for(std::chrono::milliseconds(5)) != std::future_status::ready) {
      }
      return vinput::pulse::AudioServerSnapshot{
          .default_source_name = {},
          .default_sink_name = {},
          .sources = LoopSampleDevices(),
          .connected = true,
          .sources_complete = true,
      };
    });
    OpenDeviceSubmenu(*engine, ic);
    SendKeyTap(*engine, ic, fcitx::Key(FcitxKey_Escape));
    for (const auto sym : {FcitxKey_a, FcitxKey_l, FcitxKey_s, FcitxKey_a}) {
      SendKeyTap(*engine, ic, fcitx::Key(sym));
    }
    auto list = ic.inputPanel().candidateList();
    expect(list != nullptr && list->size() == 1 && list->cursorIndex() == 0,
           "Ordinary search initially lists configured USB mic at index 0");
    ordinary_gate.set_value();
    phase = Phase::WaitOrdinaryRefresh;
  }

  void StartPreemptionPhase() {
    const std::shared_future<void> gate = preempt_gate.get_future().share();
    ReplaceProbe([gate](const std::stop_token& stop) {
      while (!stop.stop_requested() &&
             gate.wait_for(std::chrono::milliseconds(5)) != std::future_status::ready) {
      }
      return vinput::pulse::AudioServerSnapshot{
          .default_source_name = {},
          .default_sink_name = {},
          .sources = LoopSampleDevices(),
          .connected = true,
          .sources_complete = true,
      };
    });
    OpenDeviceSubmenu(*engine, ic);
    const std::string multi = vinput::result::Serialize(vinput::result::Payload{
        .commitText = "raw choice",
        .candidates =
            {
                {.text = "raw choice", .source = vinput::result::kSourceRaw},
                {.text = "llm choice", .source = vinput::result::kSourceLlm},
            },
        .raw_tokens = {},
    });
    engine->handleRecognitionResultPayload(multi);
    auto list = ic.inputPanel().candidateList();
    expect(list != nullptr && list->size() == 2, "Result menu preempts device submenu");
    expect(list->candidate(0).text().toString() == ExpectedPaletteText("raw choice", _("Original")),
           "Preempting result menu renders first recognition candidate");
    expect(list->candidate(1).text().toString() == "llm choice",
           "Preempting result menu renders LLM candidate without ASR comment");
    preempt_gate.set_value();
    BeginSentinel(kNativeDeviceQueryWindow);
    phase = Phase::WaitPreemptSentinel;
  }

  void StartIcDestructionPhase() {
    doomed_ic = std::make_unique<TestInputContext>(instance);
    engine->onInputContextFocusIn(doomed_ic.get());
    const std::shared_future<void> gate = destroy_gate.get_future().share();
    saw_stop.store(false);
    ReplaceProbe([this, gate](const std::stop_token& stop) {
      while (!stop.stop_requested() &&
             gate.wait_for(std::chrono::milliseconds(5)) != std::future_status::ready) {
      }
      saw_stop.store(stop.stop_requested());
      return vinput::pulse::AudioServerSnapshot{};
    });
    OpenDeviceSubmenu(*engine, *doomed_ic);
    doomed_ic = nullptr;
    BeginSentinel();
    phase = Phase::WaitDestroySentinel;
  }

  void HandleWaitCompletion() {
    auto list = ic.inputPanel().candidateList();
    auto* pageable = list != nullptr ? list->toPageable() : nullptr;
    if (pageable == nullptr || pageable->totalPages() < 2) {
      return;
    }
    expect(pageable->currentPage() == 1, "USB microphone moves to page 1 with pageSize 2");
    expect(list->cursorIndex() == 0 && list->size() == 1,
           "Page 1 focuses page-local index 0 for USB microphone");
    expect(list->candidate(0).text().toString() ==
               ExpectedPaletteText("USB Microphone", _("Device *")),
           "Focused candidate preserves USB microphone identity");
    fcitx::KeyEvent pgup(&ic, fcitx::Key(FcitxKey_Page_Up), false);
    engine->handleKeyEvent(pgup);
    expect(pageable->currentPage() == 0, "Page_Up returns to page 0");
    SendKeyTap(*engine, ic, fcitx::Key(FcitxKey_2));
    expect(LoadCoreConfig().global.captureDevice == "alsa_input.builtin",
           "Selecting device from async list persists capture_device");
    StartFailurePhase();
  }

  void HandleWaitFailureSentinel() {
    if (!SentinelElapsed()) {
      return;
    }
    expect(calls.load() == 1, "Failed probe does not loop past 50 ms");
    expect(ic.inputPanel().candidateList() != nullptr &&
               ic.inputPanel().candidateList()->size() == 2,
           "Failed probe preserves default and configured items");
    SendKeyTap(*engine, ic, fcitx::Key(FcitxKey_u));
    SendKeyTap(*engine, ic, fcitx::Key(FcitxKey_s));
    SendKeyTap(*engine, ic, fcitx::Key(FcitxKey_b));
    BeginSentinel();
    phase = Phase::WaitFilterSentinel;
  }

  void HandleWaitFilterSentinel() {
    if (!SentinelElapsed()) {
      return;
    }
    expect(calls.load() == 1, "Filter edits do not retry failed probe");
    SendKeyTap(*engine, ic, fcitx::Key(FcitxKey_Escape));
    succeed.store(true);
    SelectDeviceSubmenuFromTop(*engine, ic);
    phase = Phase::WaitRetryCompletion;
  }

  void HandleWaitRetryCompletion() {
    auto list = ic.inputPanel().candidateList();
    auto* pageable = list != nullptr ? list->toPageable() : nullptr;
    if (calls.load() < 2 || pageable == nullptr || pageable->totalPages() < 2) {
      return;
    }
    expect(calls.load() == 2, "Re-entering /device retries once");
    expect(pageable->currentPage() == 1 && list->cursorIndex() == 0,
           "Retry restores cross-page focus on page 1 index 0");
    SendKeyTap(*engine, ic, fcitx::Key(FcitxKey_Escape));
    SendKeyTap(*engine, ic, fcitx::Key(FcitxKey_Escape));
    StartOrdinarySearchPhase();
  }

  void HandleWaitOrdinaryRefresh() {
    auto list = ic.inputPanel().candidateList();
    if (list == nullptr || list->size() < 2) {
      return;
    }
    expect(list->size() == 2 && list->cursorIndex() == 1,
           "Ordinary search redraws with newly discovered devices and preserves USB focus");
    expect(list->candidate(0).text().toString() ==
               ExpectedPaletteText("Built-in Microphone", _("Device")),
           "Ordinary search index 0 reflects built-in microphone");
    expect(list->candidate(1).text().toString() ==
               ExpectedPaletteText("USB Microphone", _("Device *")),
           "Ordinary search index 1 keeps configured USB microphone");
    SendKeyTap(*engine, ic, fcitx::Key(FcitxKey_1));
    expect(LoadCoreConfig().global.captureDevice == "alsa_input.builtin",
           "Digit 1 in refreshed ordinary search persists displayed built-in microphone");
    StartPreemptionPhase();
  }

  void HandleWaitPreemptSentinel() {
    if (!SentinelElapsed()) {
      return;
    }
    auto list = ic.inputPanel().candidateList();
    expect(list != nullptr && list->size() == 2,
           "Late probe events past 50 ms do not overwrite result menu");
    expect(list->candidate(0).text().toString() == ExpectedPaletteText("raw choice", _("Original")),
           "Result menu raw candidate stays intact after preemption");
    expect(list->candidate(1).text().toString() == "llm choice",
           "Result menu LLM candidate stays intact without ASR comment");
    SendKeyTap(*engine, ic, fcitx::Key(FcitxKey_Escape));
    StartIcDestructionPhase();
  }

  bool Step() {
    switch (phase) {
    case Phase::WaitCompletion:
      HandleWaitCompletion();
      return true;
    case Phase::WaitFailureFinish:
      if (calls.load() >= 1) {
        BeginSentinel(kNativeDeviceQueryWindow);
        phase = Phase::WaitFailureSentinel;
      }
      return true;
    case Phase::WaitFailureSentinel:
      HandleWaitFailureSentinel();
      return true;
    case Phase::WaitFilterSentinel:
      HandleWaitFilterSentinel();
      return true;
    case Phase::WaitRetryCompletion:
      HandleWaitRetryCompletion();
      return true;
    case Phase::WaitOrdinaryRefresh:
      HandleWaitOrdinaryRefresh();
      return true;
    case Phase::WaitPreemptSentinel:
      HandleWaitPreemptSentinel();
      return true;
    case Phase::WaitDestroySentinel:
      if (!SentinelElapsed()) {
        return true;
      }
      expect(saw_stop.load(), "Destroying input context cancels pending probe cleanly");
      phase = Phase::Done;
      instance.eventLoop().exit();
      return false;
    case Phase::Done:
      return false;
    }
    return false;
  }
};

void TestDeviceMenuEventLoopAndLifecycle(fcitx::Instance& instance, TestInputContext& ic,
                                         std::unique_ptr<VinputEngine> engine) {
  std::cout << "--- 12. Testing Device Menu Async Event Loop & Lifecycle (#949) ---\n";
  expect(instance.globalConfig().defaultPageSize() == 2,
         "Device menu async loop test requires defaultPageSize 2");
  AsyncDeviceLoopContext ctx(instance, ic, std::move(engine));
  ctx.engine->onInputContextFocusIn(&ic);
  ctx.StartCompletionPhase();

  auto& loop = instance.eventLoop();
  auto deadline = loop.addTimeEvent(
      kDeviceMenuClock, fcitx::now(kDeviceMenuClock) + 4'000'000ULL, kDeviceMenuTimerAccuracyUsec,
      [&](fcitx::EventSourceTime*, uint64_t) {
        ctx.failure_message =
            "Timed out waiting for Fcitx5 device menu event loop test: " + ctx.DescribeState();
        loop.exit();
        return false;
      });
  deadline->setOneShot();

  auto stepper =
      loop.addTimeEvent(kDeviceMenuClock, fcitx::now(kDeviceMenuClock) + 20'000ULL,
                        kDeviceMenuTimerAccuracyUsec, [&](fcitx::EventSourceTime* event, uint64_t) {
                          try {
                            if (!ctx.Step()) {
                              return false;
                            }
                          } catch (const std::exception& e) {
                            ctx.failure_message = e.what();
                            loop.exit();
                            return false;
                          } catch (...) {
                            ctx.failure_message = "Unknown device menu test exception";
                            loop.exit();
                            return false;
                          }
                          event->setNextInterval(20'000ULL);
                          event->setOneShot();
                          return true;
                        });
  stepper->setOneShot();

  loop.exec();
  ctx.Shutdown();
  if (!ctx.failure_message.empty()) {
    throw std::runtime_error(ctx.failure_message);
  }
  expect(!ctx.cleanup_failed, "Device menu teardown must close or report errors");
  expect(ctx.phase == AsyncDeviceLoopContext::Phase::Done,
         "Fcitx5 device menu event loop test finished all phases");
}

void runAllTests() {
  const vinput::test::ScopedXdgSandbox sandbox("vinput_cfg_test");

  char arg0[] = "vinput-modifier-test";
  char arg1[] = "--disable=all";
  char* argv[] = {arg0, arg1, nullptr};

  fcitx::Instance instance(2, argv);
  TestInputContext ic(instance);
  auto engine = std::make_unique<VinputEngine>(&instance);

  WriteHotkeysConfig("both", {"Alt_R", "F8"}, {"Control_R"}, {"Shift_R"});
  engine->reloadConfig();

  TestEvaluateTapHoldTiming();
  TestSingleModifierTap(ic, *engine);
  TestChordInterruption(ic, *engine);
  TestChordInterruptionTapMode(ic, *engine);
  TestNonTriggerRegularKeys(ic, *engine);
  TestMultiTriggerIsolation(ic, *engine);
  TestMenuKeyTriggerAndCombination(ic, *engine);
  TestPaletteMenuPaginationAndSelection(instance, ic, *engine);
  TestLifetimeTokenUafGuard(instance);
  TestPaletteItemNotificationTitleAndProcMenu(ic, *engine);
  TestInjectedPartialAndFocusTracking(instance, ic, *engine);
  TestContextJournalAppField(instance);
  TestPanelOnlyPreview(instance, *engine);
  TestDeviceMenuEventLoopAndLifecycle(instance, ic, std::move(engine));

  std::cout << "\n✅ ALL TRIGGER TESTS PASSED CLEANLY!\n";
}

} // namespace

int main() {
  try {
    runAllTests();
  } catch (const std::exception& e) {
    std::cerr << "TEST FAILED: " << e.what() << '\n';
    return 1;
  }
  return 0;
}

namespace vinput::pulse {

AudioServerSnapshot QueryAudioServerSnapshot(int /*timeout_ms*/, const std::stop_token& stop) {
  return vinput::test::RunSnapshotProbe(stop);
}

} // namespace vinput::pulse

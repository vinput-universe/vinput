#include <atomic>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <future>
#include <glib.h>
#include <ibus.h>
#include <iostream>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <utility>
#include <vector>

#include "common/asr/recognition_result.h"
#include "common/audio/pulse_device.h"
#include "common/config/core_config.h"
#include "common/config/core_config_types.h"

#include "ibus/core/engine_state.h"
#include "ibus/menu/menu_view.h"
#include "scoped_xdg_config.h"

namespace {

void Expect(bool condition, const char* message) {
  if (!condition) {
    std::cerr << message << '\n';
    std::abort();
  }
}

std::mutex g_snapshot_probe_mutex;
std::function<vinput::pulse::AudioServerSnapshot(const std::stop_token&)> g_snapshot_probe;

class ScopedSnapshotProbe {
public:
  explicit ScopedSnapshotProbe(
      std::function<vinput::pulse::AudioServerSnapshot(const std::stop_token&)> probe) {
    const std::scoped_lock lock(g_snapshot_probe_mutex);
    g_snapshot_probe = std::move(probe);
  }

  ~ScopedSnapshotProbe() {
    const std::scoped_lock lock(g_snapshot_probe_mutex);
    g_snapshot_probe = {};
  }

  ScopedSnapshotProbe(const ScopedSnapshotProbe&) = delete;
  ScopedSnapshotProbe& operator=(const ScopedSnapshotProbe&) = delete;
  ScopedSnapshotProbe(ScopedSnapshotProbe&&) = delete;
  ScopedSnapshotProbe& operator=(ScopedSnapshotProbe&&) = delete;
};

std::vector<vinput::pulse::DeviceInfo> SampleDevices() {
  return {
      {.name = "alsa_input.builtin", .description = "Built-in Microphone"},
      {.name = "alsa_input.usb", .description = "USB Microphone"},
      {.name = "alsa_output.speakers.monitor",
       .description = "Monitor of Speakers",
       .is_sink_monitor = true},
  };
}

void SaveSelectedDevice(const std::string& capture_device) {
  CoreConfig cfg;
  std::string err;
  Expect(LoadBundledDefaultCoreConfig(&cfg, &err), "Bundled default config loads");
  cfg.global.captureDevice = capture_device;
  Expect(SaveCoreConfig(cfg), "Device config saves");
}

struct MainLoopDeleter {
  void operator()(GMainLoop* loop) const noexcept {
    if (loop != nullptr) {
      g_main_loop_unref(loop);
    }
  }
};

using ScopedMainLoop = std::unique_ptr<GMainLoop, MainLoopDeleter>;

struct ScopedGSource {
  ScopedGSource() = default;
  ~ScopedGSource() {
    if (id != 0) {
      g_source_remove(id);
    }
  }
  ScopedGSource(const ScopedGSource&) = delete;
  ScopedGSource& operator=(const ScopedGSource&) = delete;
  ScopedGSource(ScopedGSource&&) = delete;
  ScopedGSource& operator=(ScopedGSource&&) = delete;

  guint id = 0;
};

struct LoopPumpState {
  GMainLoop* loop = nullptr;
  std::function<bool()> done;
  bool satisfied = false;
  ScopedGSource poll_source;
  ScopedGSource deadline_source;
};

gboolean OnLoopPoll(gpointer arg) {
  auto* ctx = static_cast<LoopPumpState*>(arg);
  if (ctx->done()) {
    ctx->satisfied = true;
    ctx->poll_source.id = 0;
    g_main_loop_quit(ctx->loop);
    return G_SOURCE_REMOVE;
  }
  return G_SOURCE_CONTINUE;
}

gboolean OnLoopDeadline(gpointer arg) {
  auto* ctx = static_cast<LoopPumpState*>(arg);
  ctx->deadline_source.id = 0;
  g_main_loop_quit(ctx->loop);
  return G_SOURCE_REMOVE;
}

bool PumpMainLoop(int timeout_ms, std::function<bool()> done) {
  if (done && done()) {
    return true;
  }
  const ScopedMainLoop loop(g_main_loop_new(nullptr, FALSE));
  LoopPumpState ctx{.loop = loop.get(), .done = std::move(done)};
  if (ctx.done) {
    ctx.poll_source.id = g_timeout_add(10, OnLoopPoll, &ctx);
  }
  ctx.deadline_source.id = g_timeout_add(static_cast<guint>(timeout_ms), OnLoopDeadline, &ctx);
  g_main_loop_run(loop.get());
  return ctx.satisfied;
}

void WaitMainLoopSentinel(int wait_ms) {
  (void)PumpMainLoop(wait_ms, {});
}

void TestResultMenuCancelsDeviceQuery(IBusEngine* engine) {
  std::promise<void> release;
  std::shared_future<void> gate = release.get_future().share();
  const ScopedSnapshotProbe probe([gate](const std::stop_token& stop) {
    while (!stop.stop_requested() &&
           gate.wait_for(std::chrono::milliseconds(5)) != std::future_status::ready) {
    }
    return vinput::pulse::AudioServerSnapshot{
        .sources = SampleDevices(),
        .connected = true,
        .sources_complete = true,
    };
  });

  vinput::ibus::EngineState state;
  vinput::ibus::OpenPaletteMenu(engine, &state);
  state.palette.SetQuery("/device");
  vinput::ibus::HandleMenuKeyEvent(engine, &state, IBUS_KEY_space, 0, FALSE);
  Expect(state.menu_mode == vinput::ibus::MenuMode::Palette, "Device palette is open");
  Expect(state.device_query_source != 0, "Device probe has a pending native timeout");

  vinput::result::Payload result;
  result.candidates = {
      {.text = "first", .source = vinput::result::kSourceRaw},
      {.text = "second", .source = vinput::result::kSourceRaw},
  };
  vinput::ibus::OpenResultMenu(engine, &state, result);
  Expect(state.menu_mode == vinput::ibus::MenuMode::Result, "Recognition result menu is open");
  Expect(state.device_query_source == 0, "Opening results cancels the device timeout");
  Expect(!state.palette.IsDeviceQuery() && !state.palette.HasDeviceSnapshot(),
         "Opening results discards the pending device probe");

  release.set_value();
  WaitMainLoopSentinel(80);
  Expect(state.menu_mode == vinput::ibus::MenuMode::Result,
         "Late events past 50 ms cannot reopen the palette");
  Expect(state.device_query_source == 0, "Native timeout remains removed");
  Expect(ibus_lookup_table_get_number_of_candidates(state.lookup_table.get()) == 2,
         "Recognition result candidates are not replaced by devices");
  Expect(ibus_lookup_table_get_cursor_pos(state.lookup_table.get()) == 0,
         "Result menu cursor starts at candidate 0");
  Expect(state.result_candidates.size() == 2 && state.result_candidates[0].text == "first" &&
             state.result_candidates[1].text == "second",
         "Result menu preserves candidate contents");
  vinput::ibus::HandleMenuKeyEvent(engine, &state, IBUS_KEY_Down, 0, FALSE);
  Expect(ibus_lookup_table_get_cursor_pos(state.lookup_table.get()) == 1,
         "Result menu navigation stays responsive");
  vinput::ibus::CloseMenu(engine, &state);
}

void TestAsyncCompletionAndFocus(IBusEngine* engine) {
  SaveSelectedDevice("alsa_input.usb");
  const ScopedSnapshotProbe probe([](const std::stop_token&) {
    return vinput::pulse::AudioServerSnapshot{
        .sources = SampleDevices(),
        .connected = true,
        .sources_complete = true,
    };
  });

  vinput::ibus::EngineState state;
  vinput::ibus::OpenPaletteMenu(engine, &state);
  state.palette.SetQuery("/device");
  vinput::ibus::HandleMenuKeyEvent(engine, &state, IBUS_KEY_space, 0, FALSE);
  Expect(ibus_lookup_table_get_number_of_candidates(state.lookup_table.get()) == 2,
         "Initial device menu lists default and configured device");
  Expect(ibus_lookup_table_get_cursor_pos(state.lookup_table.get()) == 1,
         "Initial cursor highlights configured device");

  Expect(PumpMainLoop(
             1500,
             [&]() { return state.palette.HasDeviceSnapshot() && state.device_query_source == 0; }),
         "GLib main loop delivers async device snapshot before deadline");
  Expect(ibus_lookup_table_get_number_of_candidates(state.lookup_table.get()) == 3,
         "Refreshed lookup table contains all physical capture devices");
  Expect(ibus_lookup_table_get_cursor_pos(state.lookup_table.get()) == 2,
         "Cursor follows configured device identity to index 2");
  Expect(state.palette.VisibleItem(2)->id == "alsa_input.usb",
         "Item at cursor 2 matches configured device");

  vinput::ibus::HandleMenuKeyEvent(engine, &state, IBUS_KEY_2, 0, FALSE);
  Expect(state.menu_mode == vinput::ibus::MenuMode::None, "Selecting device closes palette");
  Expect(LoadCoreConfig().global.captureDevice == "alsa_input.builtin",
         "Selecting device persists capture device");
}

void TestFailureRetryOnReentry(IBusEngine* engine) {
  SaveSelectedDevice("alsa_input.usb");
  std::atomic<int> calls{0};
  std::atomic<bool> succeed{false};
  const ScopedSnapshotProbe probe([&](const std::stop_token&) {
    ++calls;
    return vinput::pulse::AudioServerSnapshot{
        .sources = SampleDevices(),
        .connected = succeed.load(),
        .sources_complete = succeed.load(),
    };
  });

  vinput::ibus::EngineState state;
  vinput::ibus::OpenPaletteMenu(engine, &state);
  state.palette.SetQuery("/device");
  vinput::ibus::HandleMenuKeyEvent(engine, &state, IBUS_KEY_space, 0, FALSE);
  Expect(PumpMainLoop(1500, [&]() { return calls.load() == 1 && state.device_query_source == 0; }),
         "Failed probe stops GLib timer before deadline");
  WaitMainLoopSentinel(80);
  Expect(calls.load() == 1 && !state.palette.HasDeviceSnapshot(),
         "Failed probe does not loop past 50 ms");
  Expect(ibus_lookup_table_get_number_of_candidates(state.lookup_table.get()) == 2,
         "Failed probe keeps default and configured device");

  vinput::ibus::HandleMenuKeyEvent(engine, &state, IBUS_KEY_u, 0, FALSE);
  WaitMainLoopSentinel(80);
  Expect(calls.load() == 1 && state.device_query_source == 0,
         "Filtering inside /device does not retry failed probe");

  vinput::ibus::HandleMenuKeyEvent(engine, &state, IBUS_KEY_Escape, 0, FALSE);
  succeed.store(true);
  state.palette.SetQuery("/device");
  vinput::ibus::HandleMenuKeyEvent(engine, &state, IBUS_KEY_space, 0, FALSE);
  Expect(state.device_query_source != 0, "Re-entering /device starts retry timer");
  Expect(PumpMainLoop(
             1500,
             [&]() { return state.palette.HasDeviceSnapshot() && state.device_query_source == 0; }),
         "Retry completes within deadline");
  Expect(calls.load() == 2, "Retry runs once on re-entry");
  Expect(ibus_lookup_table_get_number_of_candidates(state.lookup_table.get()) == 3,
         "Retry populates device list");
  Expect(ibus_lookup_table_get_cursor_pos(state.lookup_table.get()) == 2,
         "Retry restores configured device cursor");
  vinput::ibus::CloseMenu(engine, &state);
}

void TestOrdinarySearchLateDeviceRefresh(IBusEngine* engine) {
  SaveSelectedDevice("alsa_input.usb");
  std::promise<void> release;
  std::shared_future<void> gate = release.get_future().share();
  const ScopedSnapshotProbe probe([gate](const std::stop_token& stop) {
    while (!stop.stop_requested() &&
           gate.wait_for(std::chrono::milliseconds(5)) != std::future_status::ready) {
    }
    return vinput::pulse::AudioServerSnapshot{
        .sources = SampleDevices(),
        .connected = true,
        .sources_complete = true,
    };
  });

  vinput::ibus::EngineState state;
  vinput::ibus::OpenPaletteMenu(engine, &state);
  state.palette.SetQuery("/device");
  vinput::ibus::HandleMenuKeyEvent(engine, &state, IBUS_KEY_space, 0, FALSE);
  vinput::ibus::HandleMenuKeyEvent(engine, &state, IBUS_KEY_Escape, 0, FALSE);
  for (const guint key : {IBUS_KEY_a, IBUS_KEY_l, IBUS_KEY_s, IBUS_KEY_a}) {
    vinput::ibus::HandleMenuKeyEvent(engine, &state, key, 0, FALSE);
  }
  Expect(ibus_lookup_table_get_number_of_candidates(state.lookup_table.get()) == 1,
         "Ordinary search lists only configured device before snapshot");
  Expect(ibus_lookup_table_get_cursor_pos(state.lookup_table.get()) == 0,
         "Initial ordinary search cursor starts on index 0");

  release.set_value();
  Expect(PumpMainLoop(
             1500,
             [&]() { return state.palette.HasDeviceSnapshot() && state.device_query_source == 0; }),
         "GLib main loop completes in-flight probe during ordinary search");
  Expect(ibus_lookup_table_get_number_of_candidates(state.lookup_table.get()) == 2,
         "Ordinary search lookup table redraws with discovered devices");
  Expect(ibus_lookup_table_get_cursor_pos(state.lookup_table.get()) == 1,
         "Ordinary search preserves focus on configured USB device");

  vinput::ibus::HandleMenuKeyEvent(engine, &state, IBUS_KEY_1, 0, FALSE);
  Expect(state.menu_mode == vinput::ibus::MenuMode::None,
         "Digit selection in refreshed ordinary search closes palette");
  Expect(LoadCoreConfig().global.captureDevice == "alsa_input.builtin",
         "Digit 1 selects built-in mic shown at index 0 after redraw");
}

} // namespace

namespace vinput::pulse {

AudioServerSnapshot QueryAudioServerSnapshot(int /*timeout_ms*/, const std::stop_token& stop) {
  std::function<AudioServerSnapshot(const std::stop_token&)> probe;
  {
    const std::scoped_lock lock(g_snapshot_probe_mutex);
    probe = g_snapshot_probe;
  }
  if (probe) {
    return probe(stop);
  }
  return AudioServerSnapshot{};
}

} // namespace vinput::pulse

int main() {
  const vinput::test::ScopedXdgSandbox xdg("vinput_949_ibus");
  ibus_init();
  GTestDBus* bus = g_test_dbus_new(G_TEST_DBUS_NONE);
  g_test_dbus_up(bus);
  GError* error = nullptr;
  GDBusConnection* connection = g_dbus_connection_new_for_address_sync(
      g_test_dbus_get_bus_address(bus),
      static_cast<GDBusConnectionFlags>(G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
                                        G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION),
      nullptr, nullptr, &error);
  Expect(connection != nullptr && error == nullptr, "Isolated D-Bus connection is available");
  IBusEngine* engine =
      ibus_engine_new("vinput-test", "/org/freedesktop/IBus/Engine/Test", connection);
  Expect(engine != nullptr, "Test engine is created");
  g_object_ref_sink(engine);
  TestResultMenuCancelsDeviceQuery(engine);
  TestAsyncCompletionAndFocus(engine);
  TestFailureRetryOnReentry(engine);
  TestOrdinarySearchLateDeviceRefresh(engine);
  g_object_unref(engine);
  g_dbus_connection_close_sync(connection, nullptr, nullptr);
  g_object_unref(connection);
  g_test_dbus_down(bus);
  g_object_unref(bus);
  return 0;
}

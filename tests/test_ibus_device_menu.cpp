#include <cstdlib>
#include <glib.h>
#include <ibus.h>
#include <iostream>

#include "common/asr/recognition_result.h"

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

void TestResultMenuCancelsDeviceQuery(IBusEngine* engine) {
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
  for (int i = 0; i < 10; ++i) {
    g_main_context_iteration(nullptr, FALSE);
  }
  Expect(state.menu_mode == vinput::ibus::MenuMode::Result,
         "Late events cannot reopen the palette");
  Expect(ibus_lookup_table_get_number_of_candidates(state.lookup_table.get()) == 2,
         "Recognition result candidates are not replaced by devices");
  vinput::ibus::CloseMenu(engine, &state);
}

} // namespace

int main() {
  const vinput::test::ScopedXdgConfigDir config("vinput_945_ibus_config");
  const vinput::test::ScopedXdgConfigDir cache("vinput_945_ibus_cache", "XDG_CACHE_HOME");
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
  g_object_unref(engine);
  g_dbus_connection_close_sync(connection, nullptr, nullptr);
  g_object_unref(connection);
  g_test_dbus_down(bus);
  g_object_unref(bus);
  return 0;
}

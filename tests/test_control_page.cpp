#include <QApplication>
#include <QComboBox>
#include <QString>
#include <cstdlib>
#include <iostream>
#include <stop_token>
#include <string>

#include "common/audio/pulse_device.h"
#include "common/config/core_config.h"
#include "common/config/core_config_types.h"

#include "gui/pages/control/control_page.h"
#include "gui/utils/config_manager.h"

#include "scoped_snapshot_probe.h"
#include "scoped_xdg_config.h"

namespace {

void Assert(bool condition, const char* message) {
  if (!condition) {
    std::cerr << message << '\n';
    std::abort();
  }
}

void WriteCaptureDeviceConfig(const std::string& capture_device) {
  CoreConfig cfg;
  std::string err;
  Assert(LoadBundledDefaultCoreConfig(&cfg, &err), "Bundled default config loads");
  cfg.global.captureDevice = capture_device;
  Assert(vinput::gui::ConfigManager::Get().Save(cfg), "ConfigManager saves capture device");
}

// Trigger the same audioChanged connection used when another setting is saved.
void ToggleNormalization() {
  auto& manager = vinput::gui::ConfigManager::Get();
  CoreConfig next = manager.Load();
  next.asr.normalizeAudio = !next.asr.normalizeAudio;
  Assert(manager.Save(next), "ConfigManager saves normalization change");
}

void SaveCurrentControlPageDevice(const vinput::gui::ControlPage& page) {
  CoreConfig next = vinput::gui::ConfigManager::Get().Load();
  const QString device = page.currentDevice();
  if (!device.isEmpty() && device != QStringLiteral("default")) {
    next.global.captureDevice = device.toStdString();
  } else {
    next.global.captureDevice.clear();
  }
  Assert(vinput::gui::ConfigManager::Get().Save(next), "ConfigManager persists selected device");
}

void RunControlPageDevicePreservationTests() {
  const vinput::test::ScopedXdgSandbox xdg("vinput_test_control_page");

  vinput::pulse::AudioServerSnapshot snapshot{
      .default_source_name = {},
      .default_sink_name = {},
      .sources = {},
      .connected = false,
      .sources_complete = false,
  };
  const vinput::test::ScopedSnapshotProbe probe(
      [&snapshot](const std::stop_token&) { return snapshot; });

  const vinput::gui::ControlPage page;
  auto* combo = page.findChild<QComboBox*>();
  Assert(combo != nullptr, "ControlPage contains device combo box");

  // Incomplete enumeration keeps the configured non-default device selected.
  WriteCaptureDeviceConfig("alsa_input.usb");
  Assert(page.currentDevice() == QStringLiteral("alsa_input.usb"),
         "Incomplete audio snapshot preserves configured capture device");
  Assert(combo->count() == 2, "Incomplete snapshot shows default and preserved device");
  Assert(combo->currentData().toString() == QStringLiteral("alsa_input.usb"),
         "Preserved item stores real device name in item data");
  Assert(combo->itemText(combo->currentIndex()) == QStringLiteral("alsa_input.usb"),
         "Incomplete snapshot does not label missing device as offline");
  SaveCurrentControlPageDevice(page);
  Assert(vinput::gui::ConfigManager::Get().Load().global.captureDevice == "alsa_input.usb",
         "Saving after incomplete snapshot preserves captureDevice");

  // 2. Complete enumeration missing the configured device preserves real name as data.
  snapshot = vinput::pulse::AudioServerSnapshot{
      .default_source_name = "alsa_input.builtin",
      .default_sink_name = {},
      .sources =
          {
              {
                  .id = 1,
                  .name = "alsa_input.builtin",
                  .description = "Built-in Microphone",
                  .is_sink_monitor = false,
              },
          },
      .connected = true,
      .sources_complete = true,
  };
  ToggleNormalization();
  Assert(page.currentDevice() == QStringLiteral("alsa_input.usb"),
         "Complete snapshot preserves missing configured device as currentDevice");
  Assert(combo->count() == 3, "Complete snapshot appends missing configured device");
  Assert(combo->currentData().toString() == QStringLiteral("alsa_input.usb"),
         "Offline device entry stores real device name in item data");
  Assert(combo->itemText(combo->currentIndex()) == QStringLiteral("alsa_input.usb (offline)"),
         "Offline device label distinguishes complete snapshot absence");
  SaveCurrentControlPageDevice(page);
  Assert(vinput::gui::ConfigManager::Get().Load().global.captureDevice == "alsa_input.usb",
         "Saving after offline snapshot preserves captureDevice");

  // 3. Complete enumeration containing the device selects it without duplicating entries.
  snapshot.sources.push_back({
      .id = 2,
      .name = "alsa_input.usb",
      .description = "USB Microphone",
      .is_sink_monitor = false,
  });
  ToggleNormalization();
  Assert(page.currentDevice() == QStringLiteral("alsa_input.usb"),
         "Present configured device remains selected");
  Assert(combo->count() == 3, "Present device is not duplicated");
  Assert(combo->itemText(combo->currentIndex()) == QStringLiteral("USB Microphone"),
         "Present device displays PulseAudio description");

  // 4. Default device selection stays on default and clears captureDevice on save.
  WriteCaptureDeviceConfig("default");
  Assert(page.currentDevice() == QStringLiteral("default"),
         "Default captureDevice selects default entry");
  Assert(combo->currentIndex() == 0, "Default entry stays at index 0");
  SaveCurrentControlPageDevice(page);
  Assert(vinput::gui::ConfigManager::Get().Load().global.captureDevice.empty(),
         "Saving default entry clears captureDevice");
}

} // namespace

namespace vinput::pulse {

AudioServerSnapshot QueryAudioServerSnapshot(int /*timeout_ms*/, const std::stop_token& stop) {
  return vinput::test::RunSnapshotProbe(stop);
}

} // namespace vinput::pulse

int main(int argc, char** argv) {
  const QApplication app(argc, argv);
  RunControlPageDevicePreservationTests();
  return 0;
}

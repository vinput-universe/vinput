#include <QApplication>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QString>
#include <QTextEdit>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>

#include "common/config/core_config_types.h"
#include "common/utils/file_utils.h"
#include "common/utils/path_utils.h"

#include "gui/pages/hotwords/hotword_page.h"
#include "gui/utils/config_manager.h"

#include "scoped_xdg_config.h"

namespace {

void Expect(bool condition, const char* message) {
  if (!condition) {
    std::fprintf(stderr, "Assertion failed: %s\n", message);
    std::abort();
  }
}

void TestEditingDoesNotInspectModel() {
  const vinput::test::ScopedXdgConfigDir config_dir("vinput_hotword_page_config");
  const vinput::test::ScopedXdgConfigDir data_dir("vinput_hotword_page_data", "XDG_DATA_HOME");
  const auto model_dir = vinput::path::DefaultModelBaseDir() / "sherpa" / "fixture";
  std::filesystem::create_directories(model_dir);
  const auto metadata = model_dir / "vinput-model.json";
  std::filesystem::create_symlink(metadata.filename(), metadata);
  const auto hotword_file = model_dir / "shared.txt";
  const std::string original = "known\nunknown\n";
  Expect(vinput::file::AtomicWriteTextFile(hotword_file, original).has_value(),
         "Create shared hotwords independently of broken model metadata");
  CommandAsrProvider cloud;
  cloud.id = "cloud";
  cloud.command = "not-executed";
  LocalAsrProvider local;
  local.id = "local";
  local.model = "model.sherpa.fixture";
  local.hotwordsFile = hotword_file.string();
  CoreConfig config;
  config.asr.providers = {cloud, local};
  config.asr.activeProvider = local.id;
  auto& settings = vinput::gui::ConfigManager::Get();
  Expect(settings.Save(config), "Save local-active settings");

  vinput::gui::HotwordPage page;
  page.reload();
  QApplication::processEvents();
  auto* editor = page.findChild<QTextEdit*>(QStringLiteral("hotwordContent"));
  auto* path = page.findChild<QLineEdit*>(QStringLiteral("hotwordFile"));
  Expect(editor != nullptr && path != nullptr, "Use the real editor widgets");
  Expect(page.findChild<QLabel*>(QStringLiteral("hotwordValidation")) == nullptr,
         "No automatic model compatibility status");
  Expect(page.findChild<QPushButton*>(QStringLiteral("removeUnsupportedHotwords")) == nullptr,
         "No model-dependent removal action");
  Expect(page.hotwordsContent() == QString::fromStdString(original), "Load existing words");
  Expect(!page.hasLoadError(), "Broken model metadata does not prevent editing");
  editor->setPlainText(QStringLiteral("unknown\n"));
  config.global.duckOutputWhileRecording = !config.global.duckOutputWhileRecording;
  Expect(settings.Save(config), "Save an unrelated setting");
  config.asr.activeProvider = cloud.id;
  Expect(settings.Save(config), "Switch to cloud ASR");
  config.asr.activeProvider = local.id;
  Expect(settings.Save(config), "Switch back to local ASR");
  QApplication::processEvents();
  Expect(page.hotwordsContent() == QStringLiteral("unknown\n"), "Keep the draft unchanged");
  Expect(page.hotwordsFilePath() == QString::fromStdString(local.hotwordsFile), "Keep file path");
  const auto persisted = vinput::file::ReadTextFile(hotword_file);
  Expect(persisted.has_value() && *persisted == original, "Editing does not write shared files");
}

} // namespace

int main(int argc, char** argv) {
  const QApplication app(argc, argv);
  TestEditingDoesNotInspectModel();
  return 0;
}

#include <QApplication>
#include <QEventLoop>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QString>
#include <QTextEdit>
#include <QTimer>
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

void WaitForValidation() {
  QEventLoop loop;
  QTimer::singleShot(450, &loop, &QEventLoop::quit);
  loop.exec();
}

void TestLocalOnlyValidation() {
  const vinput::test::ScopedXdgConfigDir config_dir("vinput_hotword_page_config");
  const vinput::test::ScopedXdgConfigDir data_dir("vinput_hotword_page_data", "XDG_DATA_HOME");
  const auto model_dir = vinput::path::DefaultModelBaseDir() / "sherpa" / "fixture";
  std::filesystem::create_directories(model_dir);
  for (const char* name : {"tokens.txt", "encoder.onnx"}) {
    Expect(vinput::file::AtomicWriteTextFile(model_dir / name, "fixture").has_value(),
           "Create presence-only model assets");
  }
  Expect(vinput::file::AtomicWriteTextFile(model_dir / "bpe.vocab",
                                           "<unk>\t0\n\xe2\x96\x81known\t-1\n")
             .has_value(),
         "Create a vocabulary with one usable word");
  Expect(vinput::file::AtomicWriteTextFile(model_dir / "vinput-model.json",
                                           R"({"family":"transducer","supports_hotwords":true,
                 "model":{"tokens":"tokens.txt","bpe_vocab":"bpe.vocab",
                          "modeling_unit":"bpe","transducer":{"encoder":"encoder.onnx"}}})")
             .has_value(),
         "Create model metadata");
  const auto hotword_file = model_dir / "shared.txt";
  const std::string original = "known\nunknown\n";
  Expect(vinput::file::AtomicWriteTextFile(hotword_file, original).has_value(),
         "Create shared hotwords");
  CommandAsrProvider cloud;
  cloud.id = "cloud";
  cloud.command = "not-executed";
  LocalAsrProvider local;
  local.id = "local";
  local.model = "model.sherpa.fixture";
  local.hotwordsFile = hotword_file.string();
  CoreConfig config;
  config.asr.providers = {cloud, local};
  config.asr.activeProvider = cloud.id;
  auto& settings = vinput::gui::ConfigManager::Get();
  Expect(settings.Save(config), "Save cloud-active settings");

  vinput::gui::HotwordPage page;
  page.reload();
  auto* label = page.findChild<QLabel*>(QStringLiteral("hotwordValidation"));
  auto* remove = page.findChild<QPushButton*>(QStringLiteral("removeUnsupportedHotwords"));
  auto* editor = page.findChild<QTextEdit*>(QStringLiteral("hotwordContent"));
  auto* path = page.findChild<QLineEdit*>(QStringLiteral("hotwordFile"));
  Expect(label != nullptr && remove != nullptr && editor != nullptr && path != nullptr,
         "Use the real page widgets");
  WaitForValidation();
  Expect(label->isHidden() && remove->isHidden(), "No local-hotword hint for cloud ASR");
  editor->setPlainText(QStringLiteral("unknown\n"));
  WaitForValidation();
  Expect(label->isHidden(), "Editing shared hotwords while cloud is active stays quiet");
  config.global.duckOutputWhileRecording = !config.global.duckOutputWhileRecording;
  Expect(settings.Save(config), "Save an unrelated setting");
  Expect(label->isHidden(), "Unrelated cloud-mode save does not show a hotword warning");

  config.asr.activeProvider = local.id;
  Expect(settings.Save(config), "Switch to local ASR");
  Expect(!label->isHidden() && !remove->isHidden(), "Local model change rechecks the draft");
  Expect(label->text().contains(QStringLiteral("unknown")), "Identify the unsupported word");
  editor->setPlainText(QStringLiteral("known\nunknown\n"));
  Expect(label->isHidden() && remove->isHidden(), "Editing invalidates stale removal results");
  WaitForValidation();
  Expect(!remove->isHidden(), "Fresh local validation permits explicit removal");
  path->setText(QStringLiteral("not-the-active-file"));
  Expect(remove->isHidden(), "Changing the path immediately invalidates removal");
  WaitForValidation();
  Expect(label->isHidden(), "A file unrelated to the active provider has no automatic hint");
  path->setText(QString::fromStdString(local.hotwordsFile));
  WaitForValidation();
  Expect(!label->isHidden(), "Restoring the active file rechecks it");
  const auto metadata = model_dir / "vinput-model.json";
  std::filesystem::remove(metadata);
  std::filesystem::create_symlink(metadata.filename(), metadata);
  editor->setPlainText(QStringLiteral("unknown\n"));
  WaitForValidation();
  Expect(!label->isHidden() && remove->isHidden(), "Model-load failure is a non-removable hint");
  Expect(label->text().contains(QStringLiteral("failed to inspect model path")),
         "A filesystem failure becomes a diagnostic instead of escaping the callback");
  config.asr.activeProvider = cloud.id;
  Expect(settings.Save(config), "Switch back to cloud ASR");
  Expect(label->isHidden() && remove->isHidden(), "Cloud model change clears local hints");
  const auto persisted = vinput::file::ReadTextFile(hotword_file);
  Expect(persisted.has_value() && *persisted == original, "Validation never changes shared files");
}

} // namespace

int main(int argc, char** argv) {
  const QApplication app(argc, argv);
  TestLocalOnlyValidation();
  return 0;
}

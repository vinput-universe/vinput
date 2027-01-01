#include "pages/hotwords/hotword_page.h"

#include <QFile>
#include <QFileDevice>
#include <QFileDialog>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QIODevice>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QString>
#include <QStringList>
#include <QTextEdit>
#include <QTextStream>
#include <QTimer>
#include <QVBoxLayout>
#include <QWidget>
#include <QtGlobal>
#include <algorithm>
#include <string>
#include <variant>

#include "common/asr/hotword_utils.h"
#include "common/asr/model_manager.h"
#include "common/config/core_config_types.h"
#include "common/config/core_config_view.h"

#include "gui/utils/config_manager.h"

namespace vinput::gui {

namespace {

QString FirstLocalHotwordsPath(const CoreConfig& config) {
  for (const auto& prov : config.asr.providers) {
    if (const auto* local = std::get_if<LocalAsrProvider>(&prov)) {
      return QString::fromStdString(local->hotwordsFile);
    }
  }
  return {};
}

} // namespace

HotwordPage::HotwordPage(QWidget* parent)
    : QWidget(parent), editFile_(new QLineEdit()), textContent_(new QTextEdit()),
      btnBrowse_(new QPushButton(tr("Browse..."))), validationLabel_(new QLabel()),
      btnRemoveInvalid_(new QPushButton(tr("Remove unsupported hotwords"))),
      validationTimer_(new QTimer(this)) {
  auto* layout = new QVBoxLayout(this);
  editFile_->setObjectName(QStringLiteral("hotwordFile"));
  textContent_->setObjectName(QStringLiteral("hotwordContent"));
  validationLabel_->setObjectName(QStringLiteral("hotwordValidation"));
  validationLabel_->setTextFormat(Qt::PlainText);
  btnRemoveInvalid_->setObjectName(QStringLiteral("removeUnsupportedHotwords"));

  auto* fileLayout = new QHBoxLayout();
  editFile_->setPlaceholderText(tr("Path to hotwords file..."));
  fileLayout->addWidget(editFile_);
  fileLayout->addWidget(btnBrowse_);
  layout->addLayout(fileLayout);

  auto* lblWords =
      new QLabel(tr("Hotwords (one per line, optional transducer score: \"word:2.0\"):"));
  layout->addWidget(lblWords);

  layout->addWidget(textContent_);
  validationLabel_->setWordWrap(true);
  validationLabel_->hide();
  layout->addWidget(validationLabel_);
  btnRemoveInvalid_->hide();
  layout->addWidget(btnRemoveInvalid_);

  validationTimer_->setSingleShot(true);
  validationTimer_->setInterval(300);
  connect(validationTimer_, &QTimer::timeout, this, &HotwordPage::validateNow);
  connect(textContent_, &QTextEdit::textChanged, this, &HotwordPage::scheduleValidation);
  connect(btnBrowse_, &QPushButton::clicked, this, &HotwordPage::onBrowseClicked);
  connect(editFile_, &QLineEdit::editingFinished, this,
          [this]() { loadContent(editFile_->text().trimmed()); });
  connect(editFile_, &QLineEdit::textChanged, this, &HotwordPage::scheduleValidation);
  connect(&ConfigManager::Get(), &ConfigManager::hotwordsChanged, this,
          &HotwordPage::onConfigHotwordsChanged);
  connect(&ConfigManager::Get(), &ConfigManager::asrChanged, this,
          &HotwordPage::onConfigAsrChanged);
  connect(btnRemoveInvalid_, &QPushButton::clicked, this, &HotwordPage::onRemoveInvalidClicked);

  QTimer::singleShot(0, this, &HotwordPage::reload);
}

void HotwordPage::loadContent(const QString& path) {
  if (path.isEmpty()) {
    load_failed_ = false;
    textContent_->clear();
    return;
  }
  const QFileInfo info(path);
  if (!info.exists()) {
    // Allow specifying a new path that will be created on Save.
    load_failed_ = false;
    return;
  }
  QFile f(path);
  if (info.isFile() && f.open(QIODevice::ReadOnly | QIODevice::Text)) {
    QTextStream stream(&f);
    const QString text = stream.readAll();
    if (f.error() == QFileDevice::NoError && stream.status() == QTextStream::Ok) {
      textContent_->setPlainText(text);
      load_failed_ = false;
      return;
    }
  }
  load_failed_ = true;
  QMessageBox::warning(this, tr("Error"), tr("Failed to read hotwords file: %1").arg(path));
}

void HotwordPage::onConfigHotwordsChanged() {
  const QString path = FirstLocalHotwordsPath(ConfigManager::Get().Load());
  if (path != last_config_path_) {
    reload();
  }
}

void HotwordPage::onConfigAsrChanged() {
  validateNow();
}

void HotwordPage::scheduleValidation() {
  invalid_lines_.clear();
  btnRemoveInvalid_->hide();
  validationLabel_->clear();
  validationLabel_->hide();
  validationTimer_->start();
}

void HotwordPage::reload() {
  const QString path = FirstLocalHotwordsPath(ConfigManager::Get().Load());
  last_config_path_ = path;
  editFile_->setText(path);
  loadContent(path);
  validateNow();
}

void HotwordPage::validateNow() {
  validationTimer_->stop();
  invalid_lines_.clear();
  btnRemoveInvalid_->hide();
  validationLabel_->hide();
  validationLabel_->clear();
  const QString content = hotwordsContent();
  if (editFile_->text().trimmed().isEmpty() || content.trimmed().isEmpty()) {
    return;
  }

  const CoreConfig config = ConfigManager::Get().Load();
  const auto* active = CoreConfigView(config).ActiveLocalAsrProvider();
  if (active == nullptr) {
    return;
  }
  const auto& local = std::get<LocalAsrProvider>(*active);
  if (local.hotwordsFile.empty() ||
      local.hotwordsFile != editFile_->text().trimmed().toStdString() || local.model.empty()) {
    return;
  }
  const std::string& model_id = local.model;
  const ModelManager manager(CoreConfigView::ModelBaseDir().string());
  const auto info = manager.Load(model_id);
  if (!info) {
    validationLabel_->setText(tr("Cannot validate because the selected model failed to load: %1")
                                  .arg(QString::fromStdString(info.error())));
    validationLabel_->show();
    return;
  }
  const auto result = vinput::asr::ValidateHotwordContent(*info, content.toStdString());
  if (!result) {
    validationLabel_->setText(
        tr("Hotwords file is invalid: %1").arg(QString::fromStdString(result.error())));
    validationLabel_->show();
    return;
  }

  QStringList details;
  for (const auto& issue : result->issues) {
    if (issue.line > 0) {
      invalid_lines_.push_back(issue.line);
      details << tr("Line %1: '%2' - %3")
                     .arg(static_cast<qulonglong>(issue.line))
                     .arg(QString::fromStdString(issue.text))
                     .arg(QString::fromStdString(issue.reason));
    } else {
      details << QString::fromStdString(issue.reason);
    }
  }
  if (details.isEmpty()) {
    validationLabel_->setText(tr("No unsupported hotwords found for the current model (%1).")
                                  .arg(QString::fromStdString(model_id)));
  } else {
    validationLabel_->setText(
        tr("Current model: %1\n%2").arg(QString::fromStdString(model_id), details.join("\n")));
  }
  validationLabel_->show();
  btnRemoveInvalid_->setVisible(!invalid_lines_.empty());
}

void HotwordPage::onRemoveInvalidClicked() {
  validateNow();
  if (invalid_lines_.empty()) {
    return;
  }
  const QString content = textContent_->toPlainText();
  const QString path = editFile_->text();
  const auto invalid_snapshot = invalid_lines_;
  const auto model_id = CoreConfigView(ConfigManager::Get().Load()).PreferredLocalModel();
  QStringList invalid;
  for (const std::size_t line : invalid_snapshot) {
    invalid << QString::number(static_cast<qulonglong>(line));
  }
  const QString message =
      tr("Remove these unsupported hotword lines from the editor? This changes shared hotword "
         "content; "
         "saving will affect every local ASR provider/model using this file.\n\nLine(s): %1")
          .arg(invalid.join(", "));
  if (QMessageBox::question(this, tr("Remove unsupported hotwords"), message,
                            QMessageBox::Yes | QMessageBox::No,
                            QMessageBox::No) != QMessageBox::Yes) {
    return;
  }

  validateNow();
  if (content != textContent_->toPlainText() || path != editFile_->text() ||
      invalid_snapshot != invalid_lines_ ||
      model_id != CoreConfigView(ConfigManager::Get().Load()).PreferredLocalModel()) {
    return;
  }

  QStringList lines = content.split('\n');
  auto lines_to_remove = invalid_snapshot;
  std::sort(lines_to_remove.begin(), lines_to_remove.end());
  for (auto it = lines_to_remove.rbegin(); it != lines_to_remove.rend(); ++it) {
    if (*it > 0 && *it <= static_cast<std::size_t>(lines.size())) {
      lines.removeAt(static_cast<qsizetype>(*it - 1));
    }
  }
  textContent_->setPlainText(lines.join("\n"));
  validateNow();
}

QString HotwordPage::hotwordsFilePath() const {
  return editFile_->text().trimmed();
}

QString HotwordPage::hotwordsContent() const {
  return textContent_->toPlainText();
}

bool HotwordPage::hasLoadError() const {
  return load_failed_;
}

void HotwordPage::onBrowseClicked() {
  const QString fileName = QFileDialog::getOpenFileName(this, tr("Select Hotwords File"), "",
                                                        tr("Text Files (*.txt);;All Files (*)"));
  if (fileName.isEmpty()) {
    return;
  }
  editFile_->setText(fileName);
  loadContent(fileName);
}

} // namespace vinput::gui

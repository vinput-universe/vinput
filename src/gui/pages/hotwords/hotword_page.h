#pragma once

#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QString>
#include <QTextEdit>
#include <QTimer>
#include <QWidget>
#include <cstddef>
#include <vector>

namespace vinput::gui {

class HotwordPage : public QWidget {
  Q_OBJECT

public:
  explicit HotwordPage(QWidget* parent = nullptr);

  void reload();

  // Accessors for MainWindow save.
  [[nodiscard]] QString hotwordsFilePath() const;
  [[nodiscard]] QString hotwordsContent() const;
  [[nodiscard]] bool hasLoadError() const;

private:
  void loadContent(const QString& path);
  void onConfigHotwordsChanged();
  void onConfigAsrChanged();
  void onBrowseClicked();
  void validateNow();
  void scheduleValidation();
  void onRemoveInvalidClicked();

  QLineEdit* editFile_;
  QTextEdit* textContent_;
  QPushButton* btnBrowse_;
  QLabel* validationLabel_;
  QPushButton* btnRemoveInvalid_;
  QTimer* validationTimer_;
  QString last_config_path_;
  std::vector<std::size_t> invalid_lines_;
  bool load_failed_{false};
};

} // namespace vinput::gui

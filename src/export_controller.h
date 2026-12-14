#pragma once

#include <QElapsedTimer>
#include <QObject>
#include <QTimer>
#include <QUrl>
#include <QtQml/qqmlregistration.h>

#include <cmath>
#include <memory>

#include "engine/exporter.h"

class TimelineModel;

// Runs exports for the interface and reports how they are going.
class ExportController : public QObject {
  Q_OBJECT
  QML_ELEMENT
  QML_UNCREATABLE("Created by the application")
  Q_PROPERTY(QString state READ state NOTIFY stateChanged)
  Q_PROPERTY(double progress READ progress NOTIFY progressChanged)
  Q_PROPERTY(QString detail READ detail NOTIFY progressChanged)
  Q_PROPERTY(QString error READ error NOTIFY stateChanged)
  // Bring the mix to -14 LUFS on export. Remembered between runs.
  Q_PROPERTY(bool normalizeLoudness READ normalize_loudness WRITE setNormalizeLoudness NOTIFY normalizeLoudnessChanged)

 public:
  explicit ExportController(TimelineModel& timeline, QObject* parent = nullptr);
  ~ExportController() override;

  QString state() const { return state_; }  // idle, running, done, failed or cancelled.
  double progress() const { return progress_; }
  QString detail() const { return detail_; }
  QString error() const { return error_; }
  double seconds_taken() const { return seconds_taken_; }
  QString output_path() const { return output_path_; }
  bool normalize_loudness() const { return normalize_loudness_; }
  void setNormalizeLoudness(bool on);
  // The finished export's loudness before and after, and the gain (NaN if not measured).
  double loudness_before() const { return exporter_ ? exporter_->loudness_before() : std::nan(""); }
  double loudness_gain() const { return exporter_ ? exporter_->gain_db() : std::nan(""); }
  double loudness_after() const { return exporter_ ? exporter_->loudness_after() : std::nan(""); }

  // output_height 0 keeps the project's size. codec and quality index the lists in Exporter.
  Q_INVOKABLE void start(const QUrl& url, int codec, int output_height, int quality);
  Q_INVOKABLE void cancel();
  Q_INVOKABLE void reset();
  Q_INVOKABLE void revealOutput();

 signals:
  void stateChanged();
  void progressChanged();
  void normalizeLoudnessChanged();

 private:
  void on_tick();
  void on_finished(const QString& failure);
  void set_state(const QString& state);

  TimelineModel& timeline_;
  std::unique_ptr<Exporter> exporter_;
  QTimer tick_;
  QElapsedTimer elapsed_;
  QString state_ = QStringLiteral("idle");
  double progress_ = 0;
  QString detail_;
  QString error_;
  QString output_path_;
  double seconds_taken_ = 0;
  double project_seconds_ = 0;
  bool cancel_requested_ = false;
  bool normalize_loudness_ = true;
};

#include "export_controller.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QMetaObject>
#include <QPointer>
#include <QProcess>
#include <QSettings>

#include <algorithm>
#include <cmath>

#include "timeline_model.h"

namespace {

constexpr int kProgressUpdateMs = 200;
const QString kNormalizeKey = QStringLiteral("export/normalizeLoudness");

// Encoders need even dimensions.
int even(double value) {
  return std::max(2, static_cast<int>(std::lround(value / 2.0)) * 2);
}

QString format_time(double seconds) {
  const int total = static_cast<int>(std::ceil(std::max(0.0, seconds)));
  if (total < 60) return QStringLiteral("%1 s").arg(total);
  return QStringLiteral("%1 min %2 s").arg(total / 60).arg(total % 60);
}

}  // namespace

ExportController::ExportController(TimelineModel& timeline, QObject* parent) : QObject(parent), timeline_(timeline) {
  tick_.setInterval(kProgressUpdateMs);
  connect(&tick_, &QTimer::timeout, this, &ExportController::on_tick);
  normalize_loudness_ = QSettings().value(kNormalizeKey, true).toBool();
}

void ExportController::setNormalizeLoudness(bool on) {
  if (on == normalize_loudness_) return;
  normalize_loudness_ = on;
  QSettings().setValue(kNormalizeKey, on);
  emit normalizeLoudnessChanged();
}

ExportController::~ExportController() = default;

void ExportController::set_state(const QString& state) {
  state_ = state;
  emit stateChanged();
}

void ExportController::start(const QUrl& url, int codec, int output_height, int quality) {
  if (state_ == QStringLiteral("running")) return;
  exporter_.reset();

  Exporter::Settings settings;
  output_path_ = url.toLocalFile();
  settings.path = QDir::toNativeSeparators(output_path_).toStdString();
  settings.matroska = QFileInfo(output_path_).suffix().compare(QStringLiteral("mkv"), Qt::CaseInsensitive) == 0;
  settings.codec = static_cast<Exporter::Codec>(std::clamp(codec, 0, 2));
  settings.quality = static_cast<Exporter::Quality>(std::clamp(quality, 0, 2));
  settings.project = timeline_.playable_project(true);
  settings.normalize_loudness = normalize_loudness_;

  const int canvas_width = timeline_.canvas_width();
  const int canvas_height = timeline_.canvas_height();
  // A size like 1080p names the shorter side, so vertical video comes out 1080x1920.
  const int shorter = output_height > 0 ? output_height : std::min(canvas_width, canvas_height);
  const double scale = static_cast<double>(shorter) / std::min(canvas_width, canvas_height);
  settings.width = even(canvas_width * scale);
  settings.height = even(canvas_height * scale);

  error_.clear();
  progress_ = 0;
  detail_ = QCoreApplication::translate("Vidz", "Starting…");
  cancel_requested_ = false;
  project_seconds_ = static_cast<double>(timeline_.length_frames()) / timeline_.fps();
  elapsed_.start();
  set_state(QStringLiteral("running"));
  emit progressChanged();

  QPointer<ExportController> self(this);
  exporter_ = std::make_unique<Exporter>(std::move(settings), [self](const std::string& failure) {
    QMetaObject::invokeMethod(qApp, [self, message = QString::fromStdString(failure)] {
      if (self) self->on_finished(message);
    }, Qt::QueuedConnection);
  });
  tick_.start();
}

void ExportController::cancel() {
  if (!exporter_) return;
  cancel_requested_ = true;
  exporter_->cancel();
  detail_ = QCoreApplication::translate("Vidz", "Cancelling…");
  emit progressChanged();
}

void ExportController::reset() {
  if (state_ == QStringLiteral("running")) return;
  exporter_.reset();
  error_.clear();
  progress_ = 0;
  detail_.clear();
  set_state(QStringLiteral("idle"));
  emit progressChanged();
}

void ExportController::on_tick() {
  if (!exporter_ || cancel_requested_) return;
  const int64_t total = exporter_->frames_total();
  const int64_t done = exporter_->frames_done();
  if (total > 0 && done <= 0 && normalize_loudness_ && std::isnan(exporter_->loudness_before())) {
    detail_ = QCoreApplication::translate("Vidz", "Measuring loudness…");
    emit progressChanged();
  }
  if (total <= 0 || done <= 0) return;
  progress_ = static_cast<double>(done) / static_cast<double>(total);
  const double seconds = static_cast<double>(elapsed_.elapsed()) / 1000.0;
  const double remaining = seconds / progress_ - seconds;
  const double speed = project_seconds_ * progress_ / seconds;
  detail_ = QCoreApplication::translate("Vidz", "%1× real time · about %2 left").arg(speed, 0, 'f', 1).arg(format_time(remaining));
  emit progressChanged();
}

void ExportController::on_finished(const QString& failure) {
  tick_.stop();
  seconds_taken_ = static_cast<double>(elapsed_.elapsed()) / 1000.0;
  if (!failure.isEmpty()) {
    error_ = failure;
    set_state(QStringLiteral("failed"));
    return;
  }
  if (cancel_requested_) {
    set_state(QStringLiteral("cancelled"));
    return;
  }
  progress_ = 1;
  const double megabytes = static_cast<double>(QFileInfo(output_path_).size()) / (1024.0 * 1024.0);
  detail_ = QCoreApplication::translate("Vidz", "%1 MB, finished in %2 (%3× real time).\n%4")
                .arg(megabytes, 0, 'f', 0)
                .arg(format_time(seconds_taken_))
                .arg(project_seconds_ / seconds_taken_, 0, 'f', 1)
                .arg(QDir::toNativeSeparators(output_path_));
  const double before = exporter_->loudness_before();
  if (std::isfinite(before)) {
    detail_ += QLatin1Char('\n') + QCoreApplication::translate("Vidz", "Loudness %1 → %2 LUFS.")
                                       .arg(before, 0, 'f', 1)
                                       .arg(exporter_->loudness_after(), 0, 'f', 1);
  }
  emit progressChanged();
  set_state(QStringLiteral("done"));
}

void ExportController::revealOutput() {
  QProcess::startDetached(QStringLiteral("explorer.exe"), {QStringLiteral("/select,") + QDir::toNativeSeparators(output_path_)});
}

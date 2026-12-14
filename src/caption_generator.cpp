#include "caption_generator.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcessEnvironment>

namespace {

// Personal use: the WhisperX environment is not bundled, so Vidz points at it.
constexpr const char* kDefaultEnvironment = "C:/whisperx_env";

QString environment_directory() {
  return whisperx_directory();
}

QString script_path() {
  return vidz_script(QStringLiteral("transcribe_words.py"));
}

}  // namespace

QString whisperx_directory() {
  const QString custom = qEnvironmentVariable("VIDZ_WHISPERX_DIR");
  return custom.isEmpty() ? QString::fromLatin1(kDefaultEnvironment) : custom;
}

QString vidz_script(const QString& file_name) {
  return QCoreApplication::applicationDirPath() + QStringLiteral("/scripts/") + file_name;
}

CaptionGenerator::CaptionGenerator(QObject* parent) : QObject(parent) {
  process_.setProcessChannelMode(QProcess::MergedChannels);
  connect(&process_, &QProcess::readyRead, this, &CaptionGenerator::on_output);
  connect(&process_, &QProcess::finished, this, &CaptionGenerator::on_exit);
  connect(&process_, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
    if (error == QProcess::FailedToStart) {
      fail(QCoreApplication::translate("Vidz", "WhisperX could not be started. Check the folder %1.").arg(QDir::toNativeSeparators(environment_directory())));
    }
  });
}

CaptionGenerator::~CaptionGenerator() {
  cancelled_ = true;
  if (process_.state() != QProcess::NotRunning) {
    process_.kill();
    process_.waitForFinished(3000);
  }
}

void CaptionGenerator::start(const QString& media_path, const QString& json_path) {
  if (state_ == State::Running) return;
  error_.clear();
  errors_.clear();
  pending_output_.clear();
  cancelled_ = false;
  const QString python = environment_directory() + QStringLiteral("/Scripts/python.exe");
  if (!QFile::exists(python)) {
    return fail(QCoreApplication::translate("Vidz", "WhisperX was not found at %1.").arg(QDir::toNativeSeparators(environment_directory())));
  }
  if (!QFile::exists(script_path())) {
    return fail(QCoreApplication::translate("Vidz", "The caption script is missing: %1").arg(QDir::toNativeSeparators(script_path())));
  }

  media_path_ = media_path;
  json_path_ = json_path;
  QDir().mkpath(QFileInfo(json_path_).absolutePath());
  QFile::remove(json_path_);

  QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
#ifdef VIDZ_FFMPEG_BIN_DIR
  // WhisperX reads audio through the ffmpeg command, which may not be on the path.
  environment.insert(QStringLiteral("PATH"), QStringLiteral(VIDZ_FFMPEG_BIN_DIR) + QLatin1Char(';') + environment.value(QStringLiteral("PATH")));
#endif
  environment.insert(QStringLiteral("PYTHONIOENCODING"), QStringLiteral("utf-8"));
  environment.insert(QStringLiteral("PYTHONUNBUFFERED"), QStringLiteral("1"));
  process_.setProcessEnvironment(environment);

  state_ = State::Running;
  progress_ = 0;
  status_ = QCoreApplication::translate("Vidz", "Starting WhisperX");
  emit changed();
  process_.start(python, {script_path(), QDir::toNativeSeparators(media_path), QDir::toNativeSeparators(json_path_),
                          QStringLiteral("0"), QStringLiteral("0"),
                          qEnvironmentVariable("VIDZ_WHISPER_MODEL", QStringLiteral("medium"))});
}

void CaptionGenerator::cancel() {
  if (state_ != State::Running) return;
  cancelled_ = true;
  process_.kill();
}

void CaptionGenerator::on_output() {
  pending_output_ += QString::fromUtf8(process_.readAll());
  qsizetype newline;
  while ((newline = pending_output_.indexOf(QLatin1Char('\n'))) >= 0) {
    const QString line = pending_output_.left(newline).trimmed();
    pending_output_.remove(0, newline + 1);
    if (line.startsWith(QStringLiteral("PROGRESS "))) {
      progress_ = line.mid(9).toDouble();
    } else if (line.startsWith(QStringLiteral("STATUS "))) {
      status_ = line.mid(7);
    } else if (!line.isEmpty()) {
      // Anything else is kept, since its tail explains a failure.
      errors_ += line + QLatin1Char('\n');
      if (errors_.size() > 2000) errors_ = errors_.right(2000);
    }
  }
  emit changed();
}

void CaptionGenerator::on_exit(int code, QProcess::ExitStatus status) {
  if (state_ != State::Running) return;
  on_output();
  if (cancelled_) {
    state_ = State::Idle;
    status_.clear();
    emit changed();
    return;
  }
  if (status != QProcess::NormalExit || code != 0 || !QFile::exists(json_path_)) {
    const QStringList tail = errors_.trimmed().split(QLatin1Char('\n'));
    return fail(QCoreApplication::translate("Vidz", "Captions failed: %1").arg(tail.isEmpty() ? QStringLiteral("WhisperX stopped") : tail.last()));
  }
  state_ = State::Idle;
  progress_ = 1;
  emit changed();
  emit finished(json_path_);
}

void CaptionGenerator::fail(const QString& message) {
  state_ = State::Failed;
  error_ = message;
  emit changed();
}

bool CaptionGenerator::read_words(const QString& json_path, std::vector<timeline::CaptionWord>& words) {
  QFile file(json_path);
  if (!file.open(QIODevice::ReadOnly)) return false;
  const QJsonDocument document = QJsonDocument::fromJson(file.readAll());
  if (!document.isObject()) return false;
  words.clear();
  for (const QJsonValue& value : document.object().value(QStringLiteral("words")).toArray()) {
    const QJsonObject object = value.toObject();
    words.push_back({object.value(QStringLiteral("word")).toString().trimmed().toStdString(),
                     object.value(QStringLiteral("start")).toDouble(), object.value(QStringLiteral("end")).toDouble()});
  }
  return true;
}

#include "sound_enhancer.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QProcess>
#include <QProcessEnvironment>
#include <QSaveFile>

#include <algorithm>
#include <cmath>
#include <stdexcept>

#include "caption_generator.h"

namespace sound {

namespace {

constexpr double kQuietestAtten = 6;   // dB, at a noise amount just above 0
constexpr double kStrongestAtten = 50;  // dB, just below 1 (1 itself is unlimited)

QString python_path() {
  return whisperx_directory() + QStringLiteral("/Scripts/python.exe");
}

QProcessEnvironment script_environment() {
  QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
#ifdef VIDZ_FFMPEG_BIN_DIR
  // The script reads sound through the ffmpeg and ffprobe commands, which may not be on the path.
  environment.insert(QStringLiteral("PATH"), QStringLiteral(VIDZ_FFMPEG_BIN_DIR) + QLatin1Char(';') + environment.value(QStringLiteral("PATH")));
#endif
  environment.insert(QStringLiteral("PYTHONIOENCODING"), QStringLiteral("utf-8"));
  environment.insert(QStringLiteral("PYTHONUNBUFFERED"), QStringLiteral("1"));
  return environment;
}

void check_script_ready() {
  if (!QFile::exists(python_path())) {
    throw std::runtime_error(QCoreApplication::translate("Vidz", "The WhisperX environment was not found at %1.")
                                 .arg(QDir::toNativeSeparators(whisperx_directory())).toStdString());
  }
  if (!QFile::exists(vidz_script(QStringLiteral("enhance_audio.py")))) {
    throw std::runtime_error(QCoreApplication::translate("Vidz", "The Enhance voice script is missing: %1")
                                 .arg(QDir::toNativeSeparators(vidz_script(QStringLiteral("enhance_audio.py")))).toStdString());
  }
}

int first_compressor(const QJsonArray& blocks) {
  for (qsizetype i = 0; i < blocks.size(); ++i) {
    if (blocks.at(i).toObject().value(QStringLiteral("type")).toString() == QStringLiteral("compressor")) return static_cast<int>(i);
  }
  return static_cast<int>(blocks.size());
}

int find_block(const QJsonArray& blocks, const QString& type) {
  for (qsizetype i = 0; i < blocks.size(); ++i) {
    if (blocks.at(i).toObject().value(QStringLiteral("type")).toString() == type) return static_cast<int>(i);
  }
  return -1;
}

}  // namespace

double noise_from_atten(double atten_db) {
  if (atten_db <= 0) return 1;
  return std::clamp((atten_db - kQuietestAtten) / (kStrongestAtten - kQuietestAtten), 0.01, 0.98);
}

double atten_from_noise(double noise) {
  if (noise >= 0.995) return 0;
  return kQuietestAtten + (kStrongestAtten - kQuietestAtten) * std::clamp(noise, 0.0, 1.0);
}

double preset_noise(const QJsonObject& preset) {
  const QJsonArray blocks = preset.value(QStringLiteral("blocks")).toArray();
  const int at = find_block(blocks, QStringLiteral("denoise"));
  if (at < 0) return 0;
  return noise_from_atten(blocks.at(at).toObject().value(QStringLiteral("atten_db")).toDouble(0));
}

QJsonObject adjusted_preset(const QJsonObject& base, double noise, double clarity_db, double warmth_db) {
  QJsonArray blocks = base.value(QStringLiteral("blocks")).toArray();
  if (noise >= 0) {
    const int at = find_block(blocks, QStringLiteral("denoise"));
    if (noise < 0.005) {
      if (at >= 0) blocks.removeAt(at);
    } else {
      QJsonObject denoise = at >= 0 ? blocks.at(at).toObject()
                                    : QJsonObject{{QStringLiteral("type"), QStringLiteral("denoise")}, {QStringLiteral("post_filter"), false}};
      denoise.insert(QStringLiteral("atten_db"), std::round(atten_from_noise(noise) * 10) / 10);
      if (at >= 0) blocks.replace(at, denoise);
      else blocks.insert(0, denoise);
    }
  }
  const auto rounded = [](double db) { return std::round(db * 10) / 10; };
  if (std::abs(warmth_db) >= 0.05) {
    blocks.insert(first_compressor(blocks), QJsonObject{{QStringLiteral("type"), QStringLiteral("lowshelf")}, {QStringLiteral("freq"), 150},
                                                        {QStringLiteral("gain_db"), rounded(warmth_db)}, {QStringLiteral("q"), 0.7}});
  }
  if (std::abs(clarity_db) >= 0.05) {
    blocks.insert(first_compressor(blocks), QJsonObject{{QStringLiteral("type"), QStringLiteral("peak")}, {QStringLiteral("freq"), 3500},
                                                        {QStringLiteral("gain_db"), rounded(clarity_db)}, {QStringLiteral("q"), 0.9}});
  }
  return QJsonObject{{QStringLiteral("name"), base.value(QStringLiteral("name"))},
                     {QStringLiteral("music_safe"), base.value(QStringLiteral("music_safe")).toBool()},
                     {QStringLiteral("blocks"), blocks}};
}

QString preset_hash(const QJsonObject& preset) {
  QJsonObject content = preset;
  content.remove(QStringLiteral("name"));
  content.remove(QStringLiteral("built_in"));
  // Object keys come out sorted, so the same content always gives the same text.
  const QByteArray text = QJsonDocument(content).toJson(QJsonDocument::Compact);
  return QString::fromLatin1(QCryptographicHash::hash(text, QCryptographicHash::Sha1).toHex().left(16));
}

QString levels_file(const QString& sound_file) {
  return sound_file + QStringLiteral(".json");
}

double original_gain(const QString& sound_file) {
  QFile file(levels_file(sound_file));
  if (!file.open(QIODevice::ReadOnly)) return 1;
  const QJsonObject levels = QJsonDocument::fromJson(file.readAll()).object();
  const QJsonValue before = levels.value(QStringLiteral("loudness_before"));
  const QJsonValue after = levels.value(QStringLiteral("loudness_after"));
  if (!before.isDouble() || !after.isDouble()) return 1;
  const double gain = std::pow(10.0, (after.toDouble() - before.toDouble()) / 20.0);
  return std::isfinite(gain) ? std::clamp(gain, 0.01, 100.0) : 1;
}

bool run(const std::string& media, const std::string& output, const QString& preset_file,
         const std::atomic<bool>& cancelled, const std::function<void(double)>& on_progress) {
  check_script_ready();
  const QString final_file = QString::fromStdString(output);
  // The script writes beside the final name; the result only takes that name once its
  // levels are saved, so a cached file always has them.
  const QString working = final_file + QStringLiteral(".tmp.wav");
  QFile::remove(working);

  QProcess process;
  process.setProcessChannelMode(QProcess::MergedChannels);
  process.setProcessEnvironment(script_environment());
  process.start(python_path(), {vidz_script(QStringLiteral("enhance_audio.py")), QString::fromStdString(media),
                                QDir::toNativeSeparators(working), QDir::toNativeSeparators(preset_file)});
  if (!process.waitForStarted(15000)) {
    throw std::runtime_error(QCoreApplication::translate("Vidz", "Enhance voice could not start Python.").toStdString());
  }

  QString pending;
  QString errors;
  QString result;
  const auto take_lines = [&] {
    pending += QString::fromUtf8(process.readAll());
    qsizetype newline;
    while ((newline = pending.indexOf(QLatin1Char('\n'))) >= 0) {
      const QString line = pending.left(newline).trimmed();
      pending.remove(0, newline + 1);
      if (line.startsWith(QStringLiteral("PROGRESS "))) on_progress(std::clamp(line.mid(9).toDouble(), 0.0, 1.0));
      else if (line.startsWith(QStringLiteral("RESULT "))) result = line.mid(7);
      else if (line.startsWith(QStringLiteral("STATUS "))) continue;
      else if (!line.isEmpty()) {
        // Anything else is kept, since its tail explains a failure.
        errors += line + QLatin1Char('\n');
        if (errors.size() > 4000) errors = errors.right(4000);
      }
    }
  };
  while (!process.waitForFinished(100)) {
    take_lines();
    if (cancelled) {
      process.kill();
      process.waitForFinished(5000);
      QFile::remove(working);
      return false;
    }
    if (process.state() == QProcess::NotRunning) break;
  }
  take_lines();
  pending += QLatin1Char('\n');
  take_lines();

  if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0 || result.isEmpty() || !QFile::exists(working)) {
    QFile::remove(working);
    const QStringList tail = errors.trimmed().split(QLatin1Char('\n'));
    throw std::runtime_error(QCoreApplication::translate("Vidz", "Enhance voice failed: %1")
                                 .arg(tail.isEmpty() || tail.last().isEmpty() ? QStringLiteral("the script stopped") : tail.last())
                                 .toStdString());
  }
  QSaveFile levels(levels_file(final_file));
  if (!levels.open(QIODevice::WriteOnly) || levels.write(result.toUtf8()) < 0 || !levels.commit()) {
    QFile::remove(working);
    throw std::runtime_error(QCoreApplication::translate("Vidz", "The cleaned sound's levels could not be saved.").toStdString());
  }
  QFile::remove(final_file);
  if (!QFile::rename(working, final_file)) {
    QFile::remove(working);
    throw std::runtime_error(QCoreApplication::translate("Vidz", "The cleaned sound could not be saved.").toStdString());
  }
  on_progress(1);
  return true;
}

QJsonArray list_presets(const QString& user_directory) {
  check_script_ready();
  QProcess process;
  process.setProcessEnvironment(script_environment());
  process.start(python_path(), {vidz_script(QStringLiteral("enhance_audio.py")), QStringLiteral("--list-presets"),
                                QStringLiteral("--presets-dir"), QDir::toNativeSeparators(user_directory)});
  if (!process.waitForFinished(60000) || process.exitCode() != 0) {
    process.kill();
    throw std::runtime_error(QCoreApplication::translate("Vidz", "The sound presets could not be read: %1")
                                 .arg(QString::fromUtf8(process.readAllStandardError()).trimmed().split(QLatin1Char('\n')).last())
                                 .toStdString());
  }
  const QJsonDocument document = QJsonDocument::fromJson(process.readAllStandardOutput());
  if (!document.isArray()) throw std::runtime_error(QCoreApplication::translate("Vidz", "The sound presets could not be read.").toStdString());
  return document.array();
}

QString save_preset(const QString& user_directory, const QString& name, const QJsonObject& preset) {
  QString file_name = name.trimmed();
  for (const QChar bad : QStringLiteral("\\/:*?\"<>|")) file_name.remove(bad);
  file_name = file_name.trimmed();
  if (file_name.isEmpty()) return QCoreApplication::translate("Vidz", "Give the preset a name.");
  QDir().mkpath(user_directory);
  QJsonObject content = preset;
  content.insert(QStringLiteral("name"), name.trimmed());
  content.remove(QStringLiteral("built_in"));
  QSaveFile file(user_directory + QLatin1Char('/') + file_name + QStringLiteral(".json"));
  if (!file.open(QIODevice::WriteOnly) || file.write(QJsonDocument(content).toJson()) < 0 || !file.commit()) {
    return QCoreApplication::translate("Vidz", "The preset could not be saved.");
  }
  return {};
}

}  // namespace sound

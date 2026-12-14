#pragma once

#include <QObject>
#include <QProcess>
#include <QString>

#include <vector>

#include "timeline/project.h"

// The WhisperX environment's folder (VIDZ_WHISPERX_DIR, or the default) and a script that
// ships beside vidz.exe in scripts/. Captions and Enhance voice both run with it.
QString whisperx_directory();
QString vidz_script(const QString& file_name);

// Runs WhisperX as an external process on a whole media file and reads back the words
// and their times. One run at a time, in the background, so the interface stays free.
class CaptionGenerator : public QObject {
  Q_OBJECT

 public:
  enum class State { Idle, Running, Failed };

  explicit CaptionGenerator(QObject* parent = nullptr);
  ~CaptionGenerator() override;

  // Starts transcribing the whole file into a words file at json_path. Does nothing if busy.
  void start(const QString& media_path, const QString& json_path);
  void cancel();

  State state() const { return state_; }
  double progress() const { return progress_; }
  const QString& status() const { return status_; }
  const QString& error() const { return error_; }
  // Where the current or last run writes its words, and the file it transcribes.
  const QString& json_path() const { return json_path_; }
  const QString& media_path() const { return media_path_; }

  // Reads a words file. Returns false if it cannot be read.
  static bool read_words(const QString& json_path, std::vector<timeline::CaptionWord>& words);

 signals:
  void changed();
  void finished(const QString& json_path);

 private:
  void on_output();
  void on_exit(int code, QProcess::ExitStatus status);
  void fail(const QString& message);

  QProcess process_;
  State state_ = State::Idle;
  double progress_ = 0;
  QString status_;
  QString error_;
  QString json_path_;
  QString media_path_;
  QString pending_output_;
  QString errors_;
  bool cancelled_ = false;
};

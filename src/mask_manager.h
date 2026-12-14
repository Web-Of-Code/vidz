#pragma once

#include <QElapsedTimer>
#include <QHash>
#include <QObject>
#include <QString>
#include <QStringList>

#include <atomic>
#include <functional>
#include <string>
#include <thread>

// Keeps files derived from media, such as background masks and editing copies: one per
// source, made once in the background, one at a time, and found again by later
// sessions. A changed source file gets a new one.
class DerivedMediaStore : public QObject {
  Q_OBJECT

 public:
  enum class State { None, Waiting, Processing, Ready, Failed };

  struct Status {
    State state = State::None;
    double progress = 0;
    double seconds_left = 0;
    QString error;
    QString mask_path;  // The finished file.
  };

  // Makes one file. Returns false if cancelled, and throws on failure.
  using Job = std::function<bool(const std::string& source, const std::string& output, const std::atomic<bool>& cancelled,
                                 const std::function<void(double)>& on_progress)>;

  // Files are named by a hash of the source, with this extension.
  DerivedMediaStore(const QString& directory, Job job, QString extension = QStringLiteral(".mp4"), QObject* parent = nullptr);
  ~DerivedMediaStore() override;

  // Starts making a file if there isn't one yet.
  void request(const QString& source_path);
  void cancel(const QString& source_path);
  Status status(const QString& source_path) const;
  bool any_pending() const;

  // Where a store in this directory keeps its file for a source: named by a hash of the
  // source's path, size and time, so a changed source gets a new file.
  static QString file_for(const QString& directory, const QString& source_path, const QString& extension);

  // A store can keep several results per source, one per variant (such as a sound preset's
  // hash). The key stands in for the source path in request, cancel and status, and the job
  // gets it as its source; split_key gives the path and variant back. A variant must not
  // contain path separators.
  static QString variant_key(const QString& source_path, const QString& variant);
  static void split_key(const QString& key, QString& source_path, QString& variant);

  // For tests: uses an existing file as a source's result.
  void use_existing_mask(const QString& source_path, const QString& mask_path);

 signals:
  void statusChanged();
  // A file has finished, so anything displaying that source needs to refresh.
  void maskReady();

 private:
  void start_next();
  void on_progress(const QString& source_path, double progress);
  void on_finished(const QString& source_path, const QString& mask_path, bool completed, const QString& error);
  QString mask_file_for(const QString& source_path) const;

  QString directory_;
  Job job_;
  QString extension_;
  QHash<QString, Status> entries_;
  QStringList queue_;
  QString active_;
  QElapsedTimer active_time_;
  std::atomic<bool> cancel_active_{false};
  std::thread worker_;
};

using MaskManager = DerivedMediaStore;

#include "mask_manager.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMetaObject>
#include <QPointer>

#include <exception>

DerivedMediaStore::DerivedMediaStore(const QString& directory, Job job, QString extension, QObject* parent)
    : QObject(parent), directory_(directory), job_(std::move(job)), extension_(std::move(extension)) {
  QDir().mkpath(directory_);
}

DerivedMediaStore::~DerivedMediaStore() {
  cancel_active_ = true;
  if (worker_.joinable()) worker_.join();
}

// The name changes if the file does, so a replaced video can't show a stale result.
namespace {
constexpr QChar kVariantSeparator(0x1F);
}  // namespace

QString DerivedMediaStore::variant_key(const QString& source_path, const QString& variant) {
  return variant.isEmpty() ? source_path : source_path + kVariantSeparator + variant;
}

void DerivedMediaStore::split_key(const QString& key, QString& source_path, QString& variant) {
  const qsizetype at = key.indexOf(kVariantSeparator);
  source_path = at < 0 ? key : key.left(at);
  variant = at < 0 ? QString() : key.mid(at + 1);
}

QString DerivedMediaStore::file_for(const QString& directory, const QString& key, const QString& extension) {
  QString source_path;
  QString variant;
  split_key(key, source_path, variant);
  const QFileInfo info(source_path);
  QByteArray identity = info.absoluteFilePath().toUtf8() + '|' + QByteArray::number(info.size()) + '|' +
                        QByteArray::number(info.lastModified().toMSecsSinceEpoch());
  if (!variant.isEmpty()) identity += '|' + variant.toUtf8();
  const QByteArray hash = QCryptographicHash::hash(identity, QCryptographicHash::Sha1).toHex();
  return directory + QLatin1Char('/') + QString::fromLatin1(hash) + extension;
}

QString DerivedMediaStore::mask_file_for(const QString& source_path) const {
  return file_for(directory_, source_path, extension_);
}

DerivedMediaStore::Status DerivedMediaStore::status(const QString& source_path) const {
  return entries_.value(source_path);
}

bool DerivedMediaStore::any_pending() const {
  return !active_.isEmpty() || !queue_.isEmpty();
}

void DerivedMediaStore::use_existing_mask(const QString& source_path, const QString& mask_path) {
  Status status;
  status.state = State::Ready;
  status.progress = 1;
  status.mask_path = mask_path;
  entries_[source_path] = status;
  emit statusChanged();
  emit maskReady();
}

void DerivedMediaStore::request(const QString& source_path) {
  Status& entry = entries_[source_path];
  if (entry.state == State::Ready || entry.state == State::Waiting || entry.state == State::Processing) return;

  const QString file = mask_file_for(source_path);
  if (QFile::exists(file)) {
    entry.state = State::Ready;
    entry.progress = 1;
    entry.mask_path = file;
    emit statusChanged();
    emit maskReady();
    return;
  }
  entry = Status{};
  entry.state = State::Waiting;
  queue_.append(source_path);
  emit statusChanged();
  start_next();
}

void DerivedMediaStore::cancel(const QString& source_path) {
  if (queue_.removeAll(source_path) > 0) {
    entries_.remove(source_path);
    emit statusChanged();
  }
  if (active_ == source_path) cancel_active_ = true;
}

void DerivedMediaStore::start_next() {
  if (!active_.isEmpty() || queue_.isEmpty()) return;
  if (worker_.joinable()) worker_.join();

  active_ = queue_.takeFirst();
  cancel_active_ = false;
  active_time_.start();
  entries_[active_].state = State::Processing;
  emit statusChanged();

  const QString source = active_;
  const QString output = mask_file_for(source);
  QPointer<DerivedMediaStore> self(this);
  worker_ = std::thread([this, self, source, output] {
    bool completed = false;
    QString error;
    try {
      completed = job_(QDir::toNativeSeparators(source).toStdString(), QDir::toNativeSeparators(output).toStdString(), cancel_active_,
                       [&](double fraction) {
        QMetaObject::invokeMethod(this, [self, source, fraction] { if (self) self->on_progress(source, fraction); }, Qt::QueuedConnection);
      });
    } catch (const std::exception& failure) {
      error = QString::fromUtf8(failure.what());
    }
    QMetaObject::invokeMethod(this, [self, source, output, completed, error] {
      if (self) self->on_finished(source, output, completed, error);
    }, Qt::QueuedConnection);
  });
}

void DerivedMediaStore::on_progress(const QString& source_path, double progress) {
  Status& entry = entries_[source_path];
  entry.progress = progress;
  const double seconds = static_cast<double>(active_time_.elapsed()) / 1000.0;
  entry.seconds_left = progress > 0 ? seconds / progress - seconds : 0;
  emit statusChanged();
}

void DerivedMediaStore::on_finished(const QString& source_path, const QString& mask_path, bool completed, const QString& error) {
  active_.clear();
  if (completed) {
    Status& entry = entries_[source_path];
    entry.state = State::Ready;
    entry.progress = 1;
    entry.mask_path = mask_path;
  } else if (!error.isEmpty()) {
    Status& entry = entries_[source_path];
    entry = Status{};
    entry.state = State::Failed;
    entry.error = error;
  } else {
    entries_.remove(source_path);
  }
  emit statusChanged();
  if (completed) emit maskReady();
  start_next();
}

#include <QCoreApplication>
#include "media_bin_model.h"

#include <QDesktopServices>
#include <QDir>
#include <QDirIterator>
#include <QFileInfo>
#include <QStandardPaths>
#include <QUrl>
#include <QMetaObject>
#include <QMutexLocker>
#include <QPointer>
#include <QThreadPool>

#include <algorithm>
#include <cmath>

namespace {

QString format_duration(double seconds) {
  const int total = static_cast<int>(std::lround(seconds));
  const int hours = total / 3600;
  const int minutes = (total % 3600) / 60;
  const int remainder = total % 60;
  if (hours > 0) {
    return QStringLiteral("%1:%2:%3").arg(hours).arg(minutes, 2, 10, QChar('0')).arg(remainder, 2, 10, QChar('0'));
  }
  return QStringLiteral("%1:%2").arg(minutes).arg(remainder, 2, 10, QChar('0'));
}

QString format_size(qint64 bytes) {
  const double megabytes = static_cast<double>(bytes) / (1024.0 * 1024.0);
  if (megabytes >= 1024.0) return QStringLiteral("%1 GB").arg(megabytes / 1024.0, 0, 'f', 2);
  return QStringLiteral("%1 MB").arg(megabytes, 0, 'f', 0);
}

QString format_frame_rate(double rate) {
  return QStringLiteral("%1 FPS").arg(rate, 0, 'f', std::abs(rate - std::round(rate)) < 0.005 ? 0 : 2);
}

}  // namespace

void ThumbnailStore::put(const QString& id, const QImage& image) {
  QMutexLocker lock(&mutex_);
  images_.insert(id, image);
}

QImage ThumbnailStore::get(const QString& id) const {
  QMutexLocker lock(&mutex_);
  return images_.value(id);
}

ThumbnailProvider::ThumbnailProvider(std::shared_ptr<ThumbnailStore> store)
    : QQuickImageProvider(QQuickImageProvider::Image), store_(std::move(store)) {}

QImage ThumbnailProvider::requestImage(const QString& id, QSize* size, const QSize& requested_size) {
  QImage image = store_->get(id);
  if (size) *size = image.size();
  if (image.isNull()) return image;
  // QML often asks for just one dimension, leaving the other to follow.
  if (requested_size.width() > 0 && requested_size.height() > 0) {
    return image.scaled(requested_size, Qt::KeepAspectRatio, Qt::SmoothTransformation);
  }
  if (requested_size.height() > 0) return image.scaledToHeight(requested_size.height(), Qt::SmoothTransformation);
  if (requested_size.width() > 0) return image.scaledToWidth(requested_size.width(), Qt::SmoothTransformation);
  return image;
}

MediaBinModel::MediaBinModel(std::shared_ptr<ThumbnailStore> store, QObject* parent)
    : QAbstractListModel(parent), store_(std::move(store)) {}

int MediaBinModel::rowCount(const QModelIndex& parent) const {
  return parent.isValid() ? 0 : count();
}

QVariant MediaBinModel::data(const QModelIndex& index, int role) const {
  if (!index.isValid() || index.row() >= count()) return {};
  const Item& item = items_[static_cast<size_t>(index.row())];
  switch (role) {
    case NameRole:
      return item.name;
    case ThumbnailRole:
      return item.thumbnail_id;
    case SummaryRole:
      if (item.loading) return QCoreApplication::translate("Vidz", "Reading…");
      if (!item.info.error.isEmpty()) return item.info.error;
      if (item.info.is_image) return QCoreApplication::translate("Vidz", "Photo · %1 × %2").arg(item.info.width).arg(item.info.height);
      if (!item.info.has_video) return format_duration(item.info.duration_seconds);
      return QStringLiteral("%1 · %2p%3").arg(format_duration(item.info.duration_seconds)).arg(item.info.height).arg(item.info.has_alpha ? QStringLiteral(" · alpha") : QString());
    case StatusRole:
      if (item.loading) return QStringLiteral("loading");
      return item.info.error.isEmpty() ? QStringLiteral("ready") : QStringLiteral("error");
    default:
      return {};
  }
}

QHash<int, QByteArray> MediaBinModel::roleNames() const {
  return {{NameRole, "name"}, {ThumbnailRole, "thumbnail"}, {SummaryRole, "summary"}, {StatusRole, "status"}};
}

void MediaBinModel::addUrls(const QList<QUrl>& urls) {
  for (const QUrl& url : urls) {
    if (url.isLocalFile()) addPath(url.toLocalFile());
  }
}

void MediaBinModel::addPath(const QString& path) {
  const QFileInfo file(path);
  if (!file.isFile()) return;
  const QString absolute = file.absoluteFilePath();
  const bool already_added = std::any_of(items_.begin(), items_.end(), [&](const Item& item) { return item.path == absolute; });
  if (already_added) return;

  beginInsertRows({}, count(), count());
  Item item;
  item.path = absolute;
  item.name = file.fileName();
  item.file_size = file.size();
  items_.push_back(std::move(item));
  endInsertRows();
  emit countChanged();
  ++revision_;
  emit revisionChanged();

  if (pending_++ == 0) emit busyChanged();
  QThreadPool::globalInstance()->start([self = QPointer<MediaBinModel>(this), absolute] {
    MediaInfo info = probe_media(absolute);
    if (!self) return;
    QMetaObject::invokeMethod(self.data(), [self, absolute, info = std::move(info)] {
      if (self) self->apply_result(absolute, info);
    }, Qt::QueuedConnection);
  });
}

void MediaBinModel::apply_result(const QString& path, const MediaInfo& info) {
  if (--pending_ == 0) emit busyChanged();
  auto found = std::find_if(items_.begin(), items_.end(), [&](const Item& item) { return item.path == path; });
  if (found == items_.end()) return;

  found->loading = false;
  found->info = info;
  if (!info.thumbnail.isNull()) {
    found->thumbnail_id = QString::number(next_thumbnail_id_++);
    store_->put(found->thumbnail_id, info.thumbnail);
  }
  const QModelIndex changed = index(static_cast<int>(found - items_.begin()));
  emit dataChanged(changed, changed);
  ++revision_;
  emit revisionChanged();
}

void MediaBinModel::remove(int index) {
  if (index < 0 || index >= count()) return;
  beginRemoveRows({}, index, index);
  items_.erase(items_.begin() + index);
  endRemoveRows();
  emit countChanged();
  ++revision_;
  emit revisionChanged();
}

QString default_overlay_folder() {
  const QString override_folder = qEnvironmentVariable("VIDZ_OVERLAY_DIR");
  if (!override_folder.isEmpty()) return QDir::cleanPath(override_folder);
  return QDir::cleanPath(QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation) + QStringLiteral("/overlays"));
}

int MediaBinModel::scanFolder(const QString& folder) {
  folder_ = folder;
  QDir().mkpath(folder);
  if (!items_.empty()) {
    beginRemoveRows({}, 0, count() - 1);
    items_.clear();
    endRemoveRows();
    emit countChanged();
  }
  // Videos with transparency, and the stills and clips that overlays are usually made from.
  const QStringList filters = {QStringLiteral("*.webm"), QStringLiteral("*.mov"),  QStringLiteral("*.mp4"), QStringLiteral("*.mkv"),
                               QStringLiteral("*.avi"),  QStringLiteral("*.m4v"),  QStringLiteral("*.png"), QStringLiteral("*.webp"),
                               QStringLiteral("*.jpg"),  QStringLiteral("*.jpeg"), QStringLiteral("*.gif"), QStringLiteral("*.bmp")};
  constexpr int kMaxLibraryFiles = 500;
  int found = 0;
  QDirIterator files(folder, filters, QDir::Files, QDirIterator::Subdirectories);
  while (files.hasNext() && found < kMaxLibraryFiles) {
    addPath(files.next());
    ++found;
  }
  ++revision_;
  emit revisionChanged();
  return found;
}

void MediaBinModel::openFolder() const {
  if (!folder_.isEmpty()) QDesktopServices::openUrl(QUrl::fromLocalFile(folder_));
}

QString MediaBinModel::thumbnailFor(const QString& path) const {
  const QString absolute = QFileInfo(path).absoluteFilePath();
  for (const Item& item : items_) {
    if (item.path == absolute) return item.thumbnail_id;
  }
  return {};
}

QSize MediaBinModel::sizeFor(const QString& path) const {
  const QString absolute = QFileInfo(path).absoluteFilePath();
  for (const Item& item : items_) {
    if (item.path == absolute) return QSize(item.info.width, item.info.height);
  }
  return {};
}

QVariantMap MediaBinModel::get(int index) const {
  if (index < 0 || index >= count()) return {};
  const Item& item = items_[static_cast<size_t>(index)];
  const MediaInfo& info = item.info;
  QVariantMap map{{QStringLiteral("name"), item.name},
                  {QStringLiteral("path"), QDir::toNativeSeparators(item.path)},
                  {QStringLiteral("thumbnail"), item.thumbnail_id},
                  {QStringLiteral("loading"), item.loading},
                  {QStringLiteral("error"), info.error},
                  {QStringLiteral("size"), format_size(item.file_size)}};
  if (item.loading || !info.error.isEmpty()) return map;

  if (info.is_image) {
    map.insert(QStringLiteral("isImage"), true);
    map.insert(QStringLiteral("resolution"), QStringLiteral("%1 × %2").arg(info.width).arg(info.height));
    map.insert(QStringLiteral("widthValue"), info.width);
    map.insert(QStringLiteral("heightValue"), info.height);
    map.insert(QStringLiteral("aspect"), static_cast<double>(info.width) / std::max(1, info.height));
    map.insert(QStringLiteral("videoCodec"), info.video_codec.toUpper());
    return map;
  }
  map.insert(QStringLiteral("duration"), format_duration(info.duration_seconds));
  map.insert(QStringLiteral("durationSeconds"), info.duration_seconds);
  map.insert(QStringLiteral("hasAudio"), info.has_audio);
  map.insert(QStringLiteral("frameRateValue"), info.frame_rate);
  if (info.has_video) {
    map.insert(QStringLiteral("resolution"), QStringLiteral("%1 × %2").arg(info.width).arg(info.height));
    map.insert(QStringLiteral("widthValue"), info.width);
    map.insert(QStringLiteral("heightValue"), info.height);
    map.insert(QStringLiteral("frameRate"), format_frame_rate(info.frame_rate));
    map.insert(QStringLiteral("videoCodec"), info.video_codec.toUpper());
    map.insert(QStringLiteral("aspect"), static_cast<double>(info.width) / std::max(1, info.height));
    map.insert(QStringLiteral("hasAlpha"), info.has_alpha);
  }
  map.insert(QStringLiteral("audioCodec"), info.has_audio ? info.audio_codec.toUpper() : QCoreApplication::translate("Vidz", "None"));
  if (info.bit_rate > 0) {
    map.insert(QStringLiteral("bitRate"), QStringLiteral("%1 Mbps").arg(static_cast<double>(info.bit_rate) / 1e6, 0, 'f', 1));
  }
  return map;
}

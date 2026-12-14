#pragma once

#include <QAbstractListModel>
#include <QHash>
#include <QImage>
#include <QMutex>
#include <QQuickImageProvider>
#include <QUrl>
#include <QVariantMap>
#include <QtQml/qqmlregistration.h>

#include <memory>
#include <vector>

#include "media_probe.h"

// Poster frames shared between the model and the QML image provider.
class ThumbnailStore {
 public:
  void put(const QString& id, const QImage& image);
  QImage get(const QString& id) const;

 private:
  mutable QMutex mutex_;
  QHash<QString, QImage> images_;
};

class ThumbnailProvider : public QQuickImageProvider {
 public:
  explicit ThumbnailProvider(std::shared_ptr<ThumbnailStore> store);
  QImage requestImage(const QString& id, QSize* size, const QSize& requested_size) override;

 private:
  std::shared_ptr<ThumbnailStore> store_;
};

// The clips imported into the project, read in the background so the UI never waits.
class MediaBinModel : public QAbstractListModel {
  Q_OBJECT
  QML_ELEMENT
  QML_UNCREATABLE("Created by the application")
  Q_PROPERTY(int count READ count NOTIFY countChanged)
  Q_PROPERTY(int revision READ revision NOTIFY revisionChanged)
  Q_PROPERTY(bool busy READ busy NOTIFY busyChanged)

 public:
  enum Role { NameRole = Qt::UserRole + 1, ThumbnailRole, SummaryRole, StatusRole };

  explicit MediaBinModel(std::shared_ptr<ThumbnailStore> store, QObject* parent = nullptr);

  int rowCount(const QModelIndex& parent = {}) const override;
  QVariant data(const QModelIndex& index, int role) const override;
  QHash<int, QByteArray> roleNames() const override;

  int count() const { return static_cast<int>(items_.size()); }
  int revision() const { return revision_; }
  bool busy() const { return pending_ > 0; }

  Q_INVOKABLE void addUrls(const QList<QUrl>& urls);
  Q_INVOKABLE void addPath(const QString& path);
  Q_INVOKABLE void remove(int index);
  // Makes the model list the media files in a folder and its subfolders, replacing what it had.
  // This is how the overlay library is read. Returns the number of files found.
  Q_INVOKABLE int scanFolder(const QString& folder);
  Q_INVOKABLE QString folder() const { return folder_; }
  Q_INVOKABLE void openFolder() const;
  Q_INVOKABLE QVariantMap get(int index) const;
  Q_INVOKABLE QString thumbnailFor(const QString& path) const;
  QSize sizeFor(const QString& path) const;

 signals:
  void countChanged();
  void revisionChanged();
  void busyChanged();

 private:
  struct Item {
    QString path;
    QString name;
    QString thumbnail_id;
    qint64 file_size = 0;
    bool loading = true;
    MediaInfo info;
  };

  void apply_result(const QString& path, const MediaInfo& info);

  std::vector<Item> items_;
  std::shared_ptr<ThumbnailStore> store_;
  int pending_ = 0;
  int revision_ = 0;
  int next_thumbnail_id_ = 0;
  QString folder_;
};

// Where overlays are kept: VIDZ_OVERLAY_DIR if set, otherwise an "overlays" folder in the app's data.
QString default_overlay_folder();

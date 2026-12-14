#pragma once

#include <QQuickItem>
#include <QtQml/qqmlregistration.h>

class GpuDevice;
class Player;

// Shows the player's current frame. Video is drawn into a texture on the GPU,
// and Qt then displays that texture like any other part of the interface.
class VideoPreview : public QQuickItem {
  Q_OBJECT
  QML_ELEMENT
  Q_PROPERTY(Player* player READ player WRITE setPlayer NOTIFY playerChanged)

 public:
  explicit VideoPreview(QQuickItem* parent = nullptr);

  Player* player() const { return player_; }
  void setPlayer(Player* player);

  // Called once at startup, before any window is created.
  static void set_gpu(GpuDevice* gpu);

 signals:
  void playerChanged();

 protected:
  QSGNode* updatePaintNode(QSGNode* node, UpdatePaintNodeData* data) override;
  void itemChange(ItemChange change, const ItemChangeData& value) override;

 private:
  Player* player_ = nullptr;
  QMetaObject::Connection frame_swapped_;
};

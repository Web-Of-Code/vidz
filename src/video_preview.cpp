#include "video_preview.h"

#include <QQuickWindow>
#include <QSGSimpleTextureNode>
#include <QSGTexture>
#include <QtQuick/qsgtexture_platform.h>

#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>

extern "C" {
#include <libavutil/frame.h>
}

#include <array>
#include <cmath>
#include <memory>

#include "engine/compositor.h"
#include "engine/gpu_device.h"
#include "player.h"

using Microsoft::WRL::ComPtr;

namespace {

GpuDevice* g_gpu = nullptr;

class PreviewNode : public QObject, public QSGSimpleTextureNode {
  Q_OBJECT

 public:
  explicit PreviewNode(QQuickWindow* window) : window_(window), compositor_(*g_gpu) {
    // Fires on the render thread after the scene is synced, before Qt's own drawing.
    connect(window, &QQuickWindow::beforeRendering, this, &PreviewNode::render, Qt::DirectConnection);
    setOwnsTexture(true);
    setFiltering(QSGTexture::Linear);

    QSGRendererInterface* renderer = window->rendererInterface();
    qt_device_ = static_cast<ID3D11Device*>(renderer->getResource(window, QSGRendererInterface::DeviceResource));
    qt_context_ = static_cast<ID3D11DeviceContext*>(renderer->getResource(window, QSGRendererInterface::DeviceContextResource));

    const D3D11_QUERY_DESC query = {D3D11_QUERY_EVENT, 0};
    g_gpu->device()->CreateQuery(&query, &finished_);
  }

  // Runs while the UI thread is blocked, so reading from the item is safe.
  void sync(Player* player, int width, int height, const QRectF& rect) {
    player_ = player;
    setRect(rect);
    if (width == width_ && height == height_) return;
    width_ = width;
    height_ = height;

    D3D11_TEXTURE2D_DESC description = {};
    description.Width = static_cast<UINT>(width);
    description.Height = static_cast<UINT>(height);
    description.MipLevels = 1;
    description.ArraySize = 1;
    description.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    description.SampleDesc.Count = 1;
    description.Usage = D3D11_USAGE_DEFAULT;
    description.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    description.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
    for (Target& target : targets_) {
      target = {};
      g_gpu->device()->CreateTexture2D(&description, nullptr, &target.texture);
      g_gpu->device()->CreateRenderTargetView(target.texture.Get(), nullptr, &target.view);
      ComPtr<IDXGIResource> resource;
      target.texture.As(&resource);
      HANDLE shared = nullptr;
      resource->GetSharedHandle(&shared);
      qt_device_->OpenSharedResource(shared, IID_PPV_ARGS(&target.opened));
    }
    description.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    description.MiscFlags = 0;
    display_.Reset();
    qt_device_->CreateTexture2D(&description, nullptr, &display_);
    setTexture(QNativeInterface::QSGD3D11Texture::fromNative(display_.Get(), window_, QSize(width, height)));
    drawn_signature_.clear();
  }

 private slots:
  void render() {
    if (!player_ || !display_) return;
    RenderedPicture picture = player_->acquire_picture();

    // A picture is only redrawn when something in it has actually changed.
    QByteArray signature = QByteArray::number(picture.revision);
    int64_t top_clip = -2;  // Marks a gap, for the self-test's records.
    double top_seconds = 0;
    for (const RenderedLayer& rendered : picture.layers) {
      signature += ';' + QByteArray::number(static_cast<qlonglong>(rendered.layer.clip_id)) + ',' +
                   QByteArray::number(rendered.source_seconds, 'f', 6) + ',' + QByteArray::number(rendered.layer.opacity, 'f', 6) +
                   (rendered.mask ? ",m" : "");
      // Keyframes can move a picture whose frame does not change, such as a held photo.
      const timeline::Effects& look = rendered.layer.effects;
      signature += ',' + QByteArray::number(look.x, 'f', 6) + ',' + QByteArray::number(look.y, 'f', 6) + ',' +
                   QByteArray::number(look.scale, 'f', 6) + ',' + QByteArray::number(look.rotation, 'f', 6);
      // Grain and glitch change from frame to frame even when the picture underneath does not.
      if (rendered.layer.transition_role != 0) {
        signature += ",t" + QByteArray::number(rendered.layer.transition_mode) + ':' +
                     QByteArray::number(rendered.layer.transition_progress, 'f', 6) + ',f' +
                     QByteArray::number(static_cast<qlonglong>(rendered.layer.frame));
      }
      if (!rendered.layer.effects.fx.empty()) signature += ",f" + QByteArray::number(static_cast<qlonglong>(rendered.layer.frame));
      // A caption redraws as each word is spoken.
      if (rendered.layer.active_word >= 0) signature += ",w" + QByteArray::number(rendered.layer.active_word);
      if (rendered.layer.kind == timeline::ClipKind::Video) {
        top_clip = rendered.layer.clip_id;
        top_seconds = rendered.source_seconds;
      }
    }

    if (picture.complete && signature != drawn_signature_) {
      // Alternating targets keeps this draw clear of the previous frame's copy.
      next_target_ = (next_target_ + 1) % targets_.size();
      Target& target = targets_[next_target_];
      compositor_.begin(target.view.Get(), width_, height_);
      for (const RenderedLayer& rendered : picture.layers) {
        if (rendered.frame) compositor_.draw_video(*rendered.frame, rendered.layer, rendered.mask);
        else if (rendered.layer.kind == timeline::ClipKind::Text) compositor_.draw_text(rendered.layer);
        else if (rendered.layer.kind == timeline::ClipKind::Image) compositor_.draw_image(rendered.layer);
      }

      // The two devices don't synchronize, so wait for the draw before Qt reads it.
      ID3D11DeviceContext* context = g_gpu->context();
      context->End(finished_.Get());
      context->Flush();
      while (context->GetData(finished_.Get(), nullptr, 0, 0) == S_FALSE) YieldProcessor();

      window_->beginExternalCommands();
      qt_context_->CopyResource(display_.Get(), target.opened.Get());
      window_->endExternalCommands();

      drawn_signature_ = signature;
      markDirty(QSGNode::DirtyMaterial);
      player_->note_displayed(top_clip, top_seconds);
    }
    for (RenderedLayer& rendered : picture.layers) {
      av_frame_free(&rendered.frame);
      av_frame_free(&rendered.mask);
    }
  }

 private:
  struct Target {
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<ID3D11RenderTargetView> view;
    ComPtr<ID3D11Texture2D> opened;  // The same texture, as seen by Qt's device.
  };

  QQuickWindow* window_;
  Compositor compositor_;
  Player* player_ = nullptr;
  ID3D11Device* qt_device_ = nullptr;
  ID3D11DeviceContext* qt_context_ = nullptr;
  ComPtr<ID3D11Query> finished_;
  std::array<Target, 2> targets_;
  size_t next_target_ = 0;
  ComPtr<ID3D11Texture2D> display_;
  int width_ = 0;
  int height_ = 0;
  QByteArray drawn_signature_;
};

}  // namespace

VideoPreview::VideoPreview(QQuickItem* parent) : QQuickItem(parent) {
  setFlag(ItemHasContents, true);
}

void VideoPreview::set_gpu(GpuDevice* gpu) {
  g_gpu = gpu;
}

void VideoPreview::setPlayer(Player* player) {
  if (player_ == player) return;
  if (player_) disconnect(player_, nullptr, this, nullptr);
  player_ = player;
  if (player_) connect(player_, &Player::repaintNeeded, this, &QQuickItem::update);
  emit playerChanged();
  update();
}

void VideoPreview::itemChange(ItemChange change, const ItemChangeData& value) {
  if (change == ItemSceneChange) {
    disconnect(frame_swapped_);
    if (value.window) {
      // Keep drawing at the display's rate for as long as the clip is playing.
      frame_swapped_ = connect(value.window, &QQuickWindow::frameSwapped, this, [this] {
        if (player_ && player_->playing()) update();
      }, Qt::QueuedConnection);
    }
  }
  QQuickItem::itemChange(change, value);
}

QSGNode* VideoPreview::updatePaintNode(QSGNode* old_node, UpdatePaintNodeData*) {
  const double scale = window() ? window()->effectiveDevicePixelRatio() : 1.0;
  const int width = static_cast<int>(std::round(this->width() * scale));
  const int height = static_cast<int>(std::round(this->height() * scale));
  if (!player_ || !player_->loaded() || width <= 0 || height <= 0) {
    delete old_node;
    return nullptr;
  }
  auto* node = static_cast<PreviewNode*>(old_node);
  if (!node) node = new PreviewNode(window());
  node->sync(player_, width, height, boundingRect());
  return node;
}

#include "video_preview.moc"

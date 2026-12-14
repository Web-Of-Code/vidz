#pragma once

#include <d3d11.h>
#include <wrl/client.h>

#include <QString>

struct AVBufferRef;
struct AVD3D11VADeviceContext;

// The D3D11 device used by the video decoders and the compositor, so decoded
// frames are drawn without ever leaving the GPU. Qt has its own device on the
// same GPU, and receives finished pictures through shared textures.
class GpuDevice {
 public:
  GpuDevice();
  ~GpuDevice();
  GpuDevice(const GpuDevice&) = delete;
  GpuDevice& operator=(const GpuDevice&) = delete;

  ID3D11Device* device() const { return device_.Get(); }
  ID3D11DeviceContext* context() const { return context_.Get(); }
  AVBufferRef* hw_device() const { return hw_device_; }
  const QString& adapter_name() const { return adapter_name_; }
  LUID adapter_luid() const { return adapter_luid_; }

  // Held around multi-call GPU work that must not interleave with decoding.
  void lock();
  void unlock();

 private:
  Microsoft::WRL::ComPtr<ID3D11Device> device_;
  Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
  AVBufferRef* hw_device_ = nullptr;
  AVD3D11VADeviceContext* d3d11va_ = nullptr;
  QString adapter_name_;
  LUID adapter_luid_ = {};
};

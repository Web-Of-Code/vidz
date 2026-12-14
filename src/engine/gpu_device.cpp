#include "engine/gpu_device.h"

#include <d3d11_4.h>
#include <dxgi1_6.h>

extern "C" {
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
}

#include <iterator>
#include <stdexcept>
#include <string>

using Microsoft::WRL::ComPtr;

namespace {

void check(HRESULT hr, const char* what) {
  if (FAILED(hr)) throw std::runtime_error(std::string(what) + " failed");
}

}  // namespace

GpuDevice::GpuDevice() {
  // Hybrid laptops default to the integrated GPU, so ask for the discrete one.
  ComPtr<IDXGIFactory6> factory;
  check(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)), "CreateDXGIFactory2");
  ComPtr<IDXGIAdapter1> adapter;
  check(factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter)),
        "EnumAdapterByGpuPreference");
  DXGI_ADAPTER_DESC1 description;
  adapter->GetDesc1(&description);
  adapter_name_ = QString::fromWCharArray(description.Description);
  adapter_luid_ = description.AdapterLuid;

  const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
  check(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                          D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels,
                          static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION, &device_, nullptr, &context_),
        "D3D11CreateDevice");

  ComPtr<ID3D10Multithread> multithread;
  check(context_.As(&multithread), "ID3D10Multithread");
  multithread->SetMultithreadProtected(TRUE);

  ComPtr<IDXGIDevice> dxgi_device;
  check(device_.As(&dxgi_device), "IDXGIDevice");
  dxgi_device->SetGPUThreadPriority(7);

  hw_device_ = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA);
  if (!hw_device_) throw std::runtime_error("av_hwdevice_ctx_alloc failed");
  auto* hw_context = reinterpret_cast<AVHWDeviceContext*>(hw_device_->data);
  d3d11va_ = static_cast<AVD3D11VADeviceContext*>(hw_context->hwctx);
  device_.CopyTo(&d3d11va_->device);
  if (av_hwdevice_ctx_init(hw_device_) < 0) throw std::runtime_error("av_hwdevice_ctx_init failed");
}

GpuDevice::~GpuDevice() {
  av_buffer_unref(&hw_device_);
}

void GpuDevice::lock() {
  d3d11va_->lock(d3d11va_->lock_ctx);
}

void GpuDevice::unlock() {
  d3d11va_->unlock(d3d11va_->lock_ctx);
}

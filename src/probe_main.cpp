// Phase 0 performance probe: hardware decode -> zero-copy D3D11 composite -> present.
//
//   vidz_probe <file> [--mode paced|fast] [--streams N] [--max-seconds S] [--snapshot out.ppm]
//
// paced: plays in real time and counts frames that miss their deadline.
// fast:  renders as fast as possible, to measure headroom above real time.
//
// A frame only counts as rendered after the GPU reports the draw and present as
// finished, so asynchronous decode or draw work cannot flatter the numbers.
// Software decoding is refused rather than used as a silent fallback.

#include <windows.h>
#include <avrt.h>
#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <timeapi.h>
#include <wrl/client.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
#include <libavutil/pixdesc.h>
}

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;

namespace {

constexpr size_t kQueueCapacity = 8;
constexpr int kWindowWidth = 1280;
constexpr int kWindowHeight = 720;

[[noreturn]] void fail(const std::string& message) {
  std::fprintf(stderr, "ERROR: %s\n", message.c_str());
  std::exit(1);
}

void check(HRESULT hr, const char* what) {
  if (FAILED(hr)) {
    char text[128];
    std::snprintf(text, sizeof(text), "%s failed (hr=0x%08lX)", what, static_cast<unsigned long>(hr));
    fail(text);
  }
}

std::string averror(int code) {
  char text[AV_ERROR_MAX_STRING_SIZE] = {};
  av_strerror(code, text, sizeof(text));
  return text;
}

// Registers the calling thread with the Windows multimedia scheduler.
void use_playback_priority() {
  DWORD task_index = 0;
  AvSetMmThreadCharacteristicsW(L"Playback", &task_index);
}

double milliseconds_between(Clock::time_point from, Clock::time_point to) {
  return std::chrono::duration<double, std::milli>(to - from).count();
}

double seconds_since(Clock::time_point start) {
  return std::chrono::duration<double>(Clock::now() - start).count();
}

std::string to_utf8(const wchar_t* wide) {
  int size = WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
  std::string text(static_cast<size_t>(size), '\0');
  WideCharToMultiByte(CP_UTF8, 0, wide, -1, text.data(), size, nullptr, nullptr);
  text.resize(static_cast<size_t>(size) - 1);
  return text;
}

const char kShaderSource[] = R"(
Texture2D<float> LumaPlane : register(t0);
Texture2D<float2> ChromaPlane : register(t1);
SamplerState LinearSampler : register(s0);
cbuffer Crop : register(b0) { float2 uvScale; float2 padding; };

struct VsOut { float4 position : SV_Position; float2 uv : TEXCOORD0; };

VsOut VsMain(uint id : SV_VertexID) {
  VsOut output;
  float2 uv = float2((id << 1) & 2, id & 2);
  output.position = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
  output.uv = uv * uvScale;
  return output;
}

// BT.709 limited range. P010 stores 10 bits in the high bits of 16, so its
// normalized values line up with this same matrix.
float4 PsMain(VsOut input) : SV_Target {
  float y = (LumaPlane.Sample(LinearSampler, input.uv) - 16.0 / 255.0) * (255.0 / 219.0);
  float2 c = (ChromaPlane.Sample(LinearSampler, input.uv) - 128.0 / 255.0) * (255.0 / 224.0);
  return float4(y + 1.5748 * c.y, y - 0.1873 * c.x - 0.4681 * c.y, y + 1.8556 * c.x, 1);
}
)";

ComPtr<ID3DBlob> compile_shader(const char* entry, const char* target) {
  ComPtr<ID3DBlob> code, errors;
  HRESULT hr = D3DCompile(kShaderSource, sizeof(kShaderSource) - 1, nullptr, nullptr, nullptr, entry, target,
                          D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
  if (FAILED(hr)) {
    fail(errors ? static_cast<const char*>(errors->GetBufferPointer()) : "shader compile failed");
  }
  return code;
}

enum AVPixelFormat choose_d3d11_format(AVCodecContext* ctx, const enum AVPixelFormat* formats) {
  for (const enum AVPixelFormat* format = formats; *format != AV_PIX_FMT_NONE; ++format) {
    if (*format != AV_PIX_FMT_D3D11) continue;

    AVBufferRef* frames_ref = nullptr;
    int result = avcodec_get_hw_frames_parameters(ctx, ctx->hw_device_ctx, AV_PIX_FMT_D3D11, &frames_ref);
    if (result < 0) {
      std::fprintf(stderr, "ERROR: no hardware frames for this stream: %s\n", averror(result).c_str());
      return AV_PIX_FMT_NONE;
    }
    auto* frames = reinterpret_cast<AVHWFramesContext*>(frames_ref->data);
    // Queued frames hold pool surfaces, and the renderer samples them directly.
    frames->initial_pool_size += static_cast<int>(kQueueCapacity) + 2;
    static_cast<AVD3D11VAFramesContext*>(frames->hwctx)->BindFlags |= D3D11_BIND_SHADER_RESOURCE;
    result = av_hwframe_ctx_init(frames_ref);
    if (result < 0) {
      std::fprintf(stderr, "ERROR: hardware frame pool init failed: %s\n", averror(result).c_str());
      av_buffer_unref(&frames_ref);
      return AV_PIX_FMT_NONE;
    }
    av_buffer_unref(&ctx->hw_frames_ctx);
    ctx->hw_frames_ctx = frames_ref;
    return AV_PIX_FMT_D3D11;
  }
  std::fprintf(stderr, "ERROR: the GPU cannot hardware-decode this stream\n");
  return AV_PIX_FMT_NONE;
}

// One file, decoded on its own thread into a bounded queue of GPU frames.
class Stream {
 public:
  Stream(const std::string& path, AVBufferRef* device) {
    int result = avformat_open_input(&format_, path.c_str(), nullptr, nullptr);
    if (result < 0) fail("cannot open " + path + ": " + averror(result));
    result = avformat_find_stream_info(format_, nullptr);
    if (result < 0) fail("cannot read stream info: " + averror(result));

    const AVCodec* codec = nullptr;
    video_index_ = av_find_best_stream(format_, AVMEDIA_TYPE_VIDEO, -1, -1, &codec, 0);
    if (video_index_ < 0) fail("no video stream in " + path);
    AVStream* video = format_->streams[video_index_];
    time_base_ = video->time_base;
    frame_rate_ = av_q2d(video->avg_frame_rate);

    decoder_ = avcodec_alloc_context3(codec);
    avcodec_parameters_to_context(decoder_, video->codecpar);
    decoder_->hw_device_ctx = av_buffer_ref(device);
    decoder_->get_format = choose_d3d11_format;
    decoder_->thread_count = 1;
    result = avcodec_open2(decoder_, codec, nullptr);
    if (result < 0) fail("cannot open decoder: " + averror(result));
    codec_name_ = codec->name;
    worker_ = std::thread([this] { decode_loop(); });
  }

  ~Stream() {
    {
      std::lock_guard lock(mutex_);
      stop_ = true;
    }
    changed_.notify_all();
    worker_.join();
    for (AVFrame* frame : queue_) av_frame_free(&frame);
    views_.clear();
    avcodec_free_context(&decoder_);
    avformat_close_input(&format_);
  }

  // Blocks until the queue is full or decoding has ended.
  void wait_for_preroll() {
    std::unique_lock lock(mutex_);
    changed_.wait(lock, [this] { return queue_.size() >= kQueueCapacity || finished_; });
  }

  // Returns nullptr at end of stream.
  AVFrame* pop() {
    std::unique_lock lock(mutex_);
    changed_.wait(lock, [this] { return !queue_.empty() || finished_; });
    if (queue_.empty()) return nullptr;
    AVFrame* frame = queue_.front();
    queue_.pop_front();
    changed_.notify_all();
    return frame;
  }

  ID3D11ShaderResourceView* view(ID3D11Device* device, ID3D11Texture2D* texture, UINT slice, int plane, DXGI_FORMAT format) {
    ComPtr<ID3D11ShaderResourceView>& view = views_[{texture, slice, plane}];
    if (!view) {
      D3D11_SHADER_RESOURCE_VIEW_DESC desc = {};
      desc.Format = format;
      desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
      desc.Texture2DArray.MipLevels = 1;
      desc.Texture2DArray.FirstArraySlice = slice;
      desc.Texture2DArray.ArraySize = 1;
      check(device->CreateShaderResourceView(texture, &desc, &view), "CreateShaderResourceView");
    }
    return view.Get();
  }

  double frame_rate() const { return frame_rate_; }
  AVRational time_base() const { return time_base_; }
  const std::string& codec_name() const { return codec_name_; }

 private:
  void decode_loop() {
    use_playback_priority();
    AVPacket* packet = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    bool input_ended = false;
    while (!input_ended && !stopping()) {
      int result = av_read_frame(format_, packet);
      if (result < 0) {
        input_ended = true;
        result = avcodec_send_packet(decoder_, nullptr);
      } else if (packet->stream_index == video_index_) {
        result = avcodec_send_packet(decoder_, packet);
        av_packet_unref(packet);
      } else {
        av_packet_unref(packet);
        continue;
      }
      if (result < 0 && result != AVERROR_EOF) fail("decode failed: " + averror(result));

      while (!stopping()) {
        result = avcodec_receive_frame(decoder_, frame);
        if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) break;
        if (result < 0) fail("decode failed: " + averror(result));
        if (frame->format != AV_PIX_FMT_D3D11) fail("decoder fell back to software");
        push(av_frame_clone(frame));
        av_frame_unref(frame);
      }
    }
    av_frame_free(&frame);
    av_packet_free(&packet);
    {
      std::lock_guard lock(mutex_);
      finished_ = true;
    }
    changed_.notify_all();
  }

  void push(AVFrame* frame) {
    std::unique_lock lock(mutex_);
    changed_.wait(lock, [this] { return queue_.size() < kQueueCapacity || stop_; });
    if (stop_) {
      av_frame_free(&frame);
      return;
    }
    queue_.push_back(frame);
    changed_.notify_all();
  }

  bool stopping() {
    std::lock_guard lock(mutex_);
    return stop_;
  }

  AVFormatContext* format_ = nullptr;
  AVCodecContext* decoder_ = nullptr;
  int video_index_ = -1;
  AVRational time_base_{};
  double frame_rate_ = 0;
  std::string codec_name_;
  std::thread worker_;
  std::mutex mutex_;
  std::condition_variable changed_;
  std::deque<AVFrame*> queue_;
  bool stop_ = false;
  bool finished_ = false;
  std::map<std::tuple<ID3D11Texture2D*, UINT, int>, ComPtr<ID3D11ShaderResourceView>> views_;
};

LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
  if (message == WM_DESTROY) {
    PostQuitMessage(0);
    return 0;
  }
  if (message == WM_KEYDOWN && wparam == VK_ESCAPE) {
    DestroyWindow(window);
    return 0;
  }
  return DefWindowProc(window, message, wparam, lparam);
}

HWND create_window() {
  WNDCLASSW window_class = {};
  window_class.lpfnWndProc = window_proc;
  window_class.hInstance = GetModuleHandle(nullptr);
  window_class.hCursor = LoadCursor(nullptr, IDC_ARROW);
  window_class.lpszClassName = L"VidzProbe";
  RegisterClassW(&window_class);
  RECT rect = {0, 0, kWindowWidth, kWindowHeight};
  AdjustWindowRect(&rect, WS_OVERLAPPEDWINDOW, FALSE);
  HWND window = CreateWindowW(window_class.lpszClassName, L"Vidz probe", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                              CW_USEDEFAULT, CW_USEDEFAULT, rect.right - rect.left, rect.bottom - rect.top,
                              nullptr, nullptr, window_class.hInstance, nullptr);
  if (!window) fail("cannot create window");
  return window;
}

double percentile(std::vector<double> values, double fraction) {
  if (values.empty()) return 0;
  std::sort(values.begin(), values.end());
  return values[static_cast<size_t>(fraction * static_cast<double>(values.size() - 1))];
}

double process_cpu_seconds() {
  FILETIME created, exited, kernel, user;
  GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user);
  auto to_seconds = [](FILETIME t) {
    return static_cast<double>((static_cast<unsigned long long>(t.dwHighDateTime) << 32) | t.dwLowDateTime) * 1e-7;
  };
  return to_seconds(kernel) + to_seconds(user);
}

// Writes the rendered image to a binary PPM so its picture can be checked.
void save_snapshot(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* source, const std::string& path) {
  D3D11_TEXTURE2D_DESC desc;
  source->GetDesc(&desc);
  desc.Usage = D3D11_USAGE_STAGING;
  desc.BindFlags = 0;
  desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  desc.MiscFlags = 0;
  ComPtr<ID3D11Texture2D> staging;
  check(device->CreateTexture2D(&desc, nullptr, &staging), "CreateTexture2D");
  context->CopyResource(staging.Get(), source);
  D3D11_MAPPED_SUBRESOURCE mapped;
  check(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped), "Map");
  FILE* file = nullptr;
  if (fopen_s(&file, path.c_str(), "wb") != 0 || !file) fail("cannot write " + path);
  std::fprintf(file, "P6\n%u %u\n255\n", desc.Width, desc.Height);
  std::vector<unsigned char> row(desc.Width * 3);
  for (UINT y = 0; y < desc.Height; ++y) {
    const auto* bgra = static_cast<const unsigned char*>(mapped.pData) + y * mapped.RowPitch;
    for (UINT x = 0; x < desc.Width; ++x) {
      row[x * 3] = bgra[x * 4 + 2];
      row[x * 3 + 1] = bgra[x * 4 + 1];
      row[x * 3 + 2] = bgra[x * 4];
    }
    std::fwrite(row.data(), 1, row.size(), file);
  }
  std::fclose(file);
  context->Unmap(staging.Get(), 0);
}

void wait_until(Clock::time_point deadline) {
  using namespace std::chrono_literals;
  while (deadline - Clock::now() > 2ms) Sleep(1);
  while (Clock::now() < deadline) YieldProcessor();
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: vidz_probe <file> [--mode paced|fast] [--streams N] [--max-seconds S]\n");
    return 2;
  }
  std::string path = to_utf8(argv[1]);
  bool paced = true;
  int stream_count = 1;
  double max_seconds = 0;
  std::string snapshot_path;
  for (int i = 2; i + 1 < argc; i += 2) {
    std::wstring option = argv[i];
    if (option == L"--mode") paced = std::wstring(argv[i + 1]) != L"fast";
    else if (option == L"--streams") stream_count = std::max(1, _wtoi(argv[i + 1]));
    else if (option == L"--max-seconds") max_seconds = _wtof(argv[i + 1]);
    else if (option == L"--snapshot") snapshot_path = to_utf8(argv[i + 1]);
    else fail("unknown option");
  }

  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  timeBeginPeriod(1);
  av_log_set_level(AV_LOG_ERROR);
  HWND window = create_window();

  // Hybrid laptops default to the integrated GPU, so ask for the discrete one.
  ComPtr<IDXGIFactory6> factory;
  check(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)), "CreateDXGIFactory2");
  ComPtr<IDXGIAdapter1> adapter;
  check(factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter)),
        "EnumAdapterByGpuPreference");
  DXGI_ADAPTER_DESC1 adapter_desc;
  adapter->GetDesc1(&adapter_desc);

  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> context;
  const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
  check(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                          D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels,
                          static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION, &device, nullptr, &context),
        "D3D11CreateDevice");
  ComPtr<ID3D10Multithread> multithread;
  check(context.As(&multithread), "ID3D10Multithread");
  multithread->SetMultithreadProtected(TRUE);
  use_playback_priority();
  ComPtr<IDXGIDevice> dxgi_device;
  check(device.As(&dxgi_device), "IDXGIDevice");
  dxgi_device->SetGPUThreadPriority(7);

  BOOL allow_tearing = FALSE;
  factory->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allow_tearing, sizeof(allow_tearing));
  DXGI_SWAP_CHAIN_DESC1 swap_desc = {};
  swap_desc.Width = kWindowWidth;
  swap_desc.Height = kWindowHeight;
  swap_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  swap_desc.SampleDesc.Count = 1;
  swap_desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  swap_desc.BufferCount = 2;
  swap_desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
  swap_desc.Flags = allow_tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
  ComPtr<IDXGISwapChain1> swap_chain;
  check(factory->CreateSwapChainForHwnd(device.Get(), window, &swap_desc, nullptr, nullptr, &swap_chain),
        "CreateSwapChainForHwnd");
  ComPtr<ID3D11Texture2D> back_buffer;
  check(swap_chain->GetBuffer(0, IID_PPV_ARGS(&back_buffer)), "GetBuffer");
  ComPtr<ID3D11RenderTargetView> render_target;
  check(device->CreateRenderTargetView(back_buffer.Get(), nullptr, &render_target), "CreateRenderTargetView");

  ComPtr<ID3DBlob> vs_code = compile_shader("VsMain", "vs_5_0");
  ComPtr<ID3DBlob> ps_code = compile_shader("PsMain", "ps_5_0");
  ComPtr<ID3D11VertexShader> vertex_shader;
  ComPtr<ID3D11PixelShader> pixel_shader;
  check(device->CreateVertexShader(vs_code->GetBufferPointer(), vs_code->GetBufferSize(), nullptr, &vertex_shader), "CreateVertexShader");
  check(device->CreatePixelShader(ps_code->GetBufferPointer(), ps_code->GetBufferSize(), nullptr, &pixel_shader), "CreatePixelShader");

  D3D11_SAMPLER_DESC sampler_desc = {};
  sampler_desc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
  sampler_desc.AddressU = sampler_desc.AddressV = sampler_desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
  sampler_desc.MaxLOD = D3D11_FLOAT32_MAX;
  ComPtr<ID3D11SamplerState> sampler;
  check(device->CreateSamplerState(&sampler_desc, &sampler), "CreateSamplerState");

  D3D11_BUFFER_DESC crop_desc = {};
  crop_desc.ByteWidth = 16;
  crop_desc.Usage = D3D11_USAGE_DEFAULT;
  crop_desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
  ComPtr<ID3D11Buffer> crop_buffer;
  check(device->CreateBuffer(&crop_desc, nullptr, &crop_buffer), "CreateBuffer");

  D3D11_QUERY_DESC query_desc = {D3D11_QUERY_EVENT, 0};
  ComPtr<ID3D11Query> gpu_done;
  check(device->CreateQuery(&query_desc, &gpu_done), "CreateQuery");

  AVBufferRef* hw_device = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA);
  auto* hw_device_ctx = reinterpret_cast<AVHWDeviceContext*>(hw_device->data);
  auto* d3d11va = static_cast<AVD3D11VADeviceContext*>(hw_device_ctx->hwctx);
  device.CopyTo(&d3d11va->device);
  int init_result = av_hwdevice_ctx_init(hw_device);
  if (init_result < 0) fail("hardware device init failed: " + averror(init_result));

  std::vector<std::unique_ptr<Stream>> streams;
  for (int i = 0; i < stream_count; ++i) streams.push_back(std::make_unique<Stream>(path, hw_device));
  for (auto& stream : streams) stream->wait_for_preroll();

  const double frame_rate = streams[0]->frame_rate();
  const double interval = 1.0 / frame_rate;
  const AVRational time_base = streams[0]->time_base();
  const int columns = static_cast<int>(std::ceil(std::sqrt(stream_count)));
  const int rows = (stream_count + columns - 1) / columns;
  const UINT present_flags = allow_tearing ? DXGI_PRESENT_ALLOW_TEARING : 0;

  std::vector<double> work_ms;
  std::vector<AVFrame*> frames(streams.size());
  std::string pixel_format = "?";
  int width = 0, height = 0;
  long long rendered = 0, dropped = 0, late = 0;
  std::string late_frames, late_stages;
  long long first_pts = AV_NOPTS_VALUE;
  double worst_lateness = 0;
  bool user_closed = false;
  double startup_ms = 0;
  long long worst_frame = 0;
  Clock::time_point start = Clock::now();
  const double cpu_start = process_cpu_seconds();

  while (!user_closed) {
    MSG message;
    while (PeekMessage(&message, nullptr, 0, 0, PM_REMOVE)) {
      if (message.message == WM_QUIT) user_closed = true;
      TranslateMessage(&message);
      DispatchMessage(&message);
    }
    if (user_closed) break;
    if (max_seconds > 0 && seconds_since(start) >= max_seconds) break;

    const Clock::time_point pop_start = Clock::now();
    bool ended = false;
    for (size_t i = 0; i < streams.size(); ++i) {
      frames[i] = streams[i]->pop();
      if (!frames[i]) ended = true;
    }
    auto release_frames = [&] {
      for (AVFrame*& frame : frames) av_frame_free(&frame);
    };
    if (ended) {
      release_frames();
      break;
    }

    const Clock::time_point pop_end = Clock::now();
    if (first_pts == AV_NOPTS_VALUE) first_pts = frames[0]->best_effort_timestamp;
    const double pts = static_cast<double>(frames[0]->best_effort_timestamp - first_pts) * av_q2d(time_base);
    const auto due = start + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(pts));

    if (paced && rendered > 0) {
      if (Clock::now() > due + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(interval))) {
        ++dropped;
        release_frames();
        continue;
      }
      wait_until(due);
    }

    const Clock::time_point work_start = Clock::now();
    d3d11va->lock(d3d11va->lock_ctx);
    const Clock::time_point lock_end = Clock::now();
    const float clear[4] = {0, 0, 0, 1};
    context->ClearRenderTargetView(render_target.Get(), clear);
    context->OMSetRenderTargets(1, render_target.GetAddressOf(), nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->VSSetShader(vertex_shader.Get(), nullptr, 0);
    context->PSSetShader(pixel_shader.Get(), nullptr, 0);
    context->PSSetSamplers(0, 1, sampler.GetAddressOf());
    for (size_t i = 0; i < streams.size(); ++i) {
      AVFrame* frame = frames[i];
      auto* texture = reinterpret_cast<ID3D11Texture2D*>(frame->data[0]);
      const UINT slice = static_cast<UINT>(reinterpret_cast<intptr_t>(frame->data[1]));
      D3D11_TEXTURE2D_DESC texture_desc;
      texture->GetDesc(&texture_desc);
      const bool ten_bit = texture_desc.Format == DXGI_FORMAT_P010;
      if (!ten_bit && texture_desc.Format != DXGI_FORMAT_NV12) fail("unsupported decoded texture format");
      pixel_format = ten_bit ? "P010" : "NV12";
      width = frame->width;
      height = frame->height;

      // Decoder surfaces are padded (2160 lines become 2176), so crop the padding.
      const float crop[4] = {static_cast<float>(frame->width) / static_cast<float>(texture_desc.Width),
                             static_cast<float>(frame->height) / static_cast<float>(texture_desc.Height), 0, 0};
      context->UpdateSubresource(crop_buffer.Get(), 0, nullptr, crop, 0, 0);
      context->PSSetConstantBuffers(0, 1, crop_buffer.GetAddressOf());
      context->VSSetConstantBuffers(0, 1, crop_buffer.GetAddressOf());

      ID3D11ShaderResourceView* planes[2] = {
          streams[i]->view(device.Get(), texture, slice, 0, ten_bit ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R8_UNORM),
          streams[i]->view(device.Get(), texture, slice, 1, ten_bit ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R8G8_UNORM)};
      context->PSSetShaderResources(0, 2, planes);

      const D3D11_VIEWPORT viewport = {
          static_cast<float>(static_cast<int>(i) % columns) * kWindowWidth / columns,
          static_cast<float>(static_cast<int>(i) / columns) * kWindowHeight / rows,
          static_cast<float>(kWindowWidth) / columns,
          static_cast<float>(kWindowHeight) / rows,
          0, 1};
      context->RSSetViewports(1, &viewport);
      context->Draw(3, 0);
    }
    ID3D11ShaderResourceView* no_planes[2] = {};
    context->PSSetShaderResources(0, 2, no_planes);
    if (!snapshot_path.empty() && rendered == 60) {
      save_snapshot(device.Get(), context.Get(), back_buffer.Get(), snapshot_path);
    }
    check(swap_chain->Present(0, present_flags), "Present");
    context->End(gpu_done.Get());
    context->Flush();
    d3d11va->unlock(d3d11va->lock_ctx);
    const Clock::time_point submit_end = Clock::now();

    // Polling with a 1 ms sleep while paced keeps the CPU figure realistic.
    while (context->GetData(gpu_done.Get(), nullptr, 0, 0) == S_FALSE) {
      if (paced) Sleep(1);
      else YieldProcessor();
    }

    const Clock::time_point finished = Clock::now();
    // The first frame carries one-off GPU warm-up, so the playback clock starts
    // once it is on screen and its cost is reported separately as startup_ms.
    if (rendered == 0) {
      startup_ms = std::chrono::duration<double, std::milli>(finished - start).count();
      start = finished;
      ++rendered;
      release_frames();
      continue;
    }
    work_ms.push_back(milliseconds_between(work_start, finished));
    const double lateness = std::chrono::duration<double>(finished - due).count();
    if (lateness > worst_lateness) {
      worst_lateness = lateness;
      worst_frame = rendered;
    }
    if (paced && lateness > interval) {
      char stages[96];
      std::snprintf(stages, sizeof(stages), "%lld:pop=%.1f,lock=%.1f,submit=%.1f,gpu=%.1f;", rendered,
                    milliseconds_between(pop_start, pop_end), milliseconds_between(work_start, lock_end),
                    milliseconds_between(lock_end, submit_end), milliseconds_between(submit_end, finished));
      if (late_stages.size() < 400) late_stages += stages;
      ++late;
      late_frames += std::to_string(rendered) + ",";
    }
    ++rendered;
    release_frames();
  }

  const double elapsed = seconds_since(start);
  const double cpu_percent = (process_cpu_seconds() - cpu_start) / elapsed / GetActiveProcessorCount(ALL_PROCESSOR_GROUPS) * 100.0;
  char gpu_name[128] = {};
  WideCharToMultiByte(CP_UTF8, 0, adapter_desc.Description, -1, gpu_name, sizeof(gpu_name), nullptr, nullptr);

  std::printf("gpu=\"%s\" file=\"%s\" codec=%s surface=%s res=%dx%d target_fps=%.2f mode=%s streams=%d "
              "rendered=%lld dropped=%lld late=%lld late_frames=[%s] fps=%.1f work_ms_p50=%.2f p95=%.2f p99=%.2f max=%.2f "
              "startup_ms=%.1f worst_lateness_ms=%.1f worst_frame=%lld cpu_pct=%.1f completed=%s verdict=%s\n",
              gpu_name, path.c_str(), streams[0]->codec_name().c_str(), pixel_format.c_str(), width, height, frame_rate,
              paced ? "paced" : "fast", stream_count, rendered, dropped, late, late_frames.c_str(), static_cast<double>(rendered) / elapsed,
              percentile(work_ms, 0.5), percentile(work_ms, 0.95), percentile(work_ms, 0.99), percentile(work_ms, 1.0),
              startup_ms, worst_lateness * 1000.0, worst_frame, cpu_percent, user_closed ? "no" : "yes",
              !paced ? "n/a" : (!user_closed && dropped == 0 && late == 0 && rendered > 0 ? "PASS" : "FAIL"));
  if (!late_stages.empty()) std::printf("late_stages_ms %s\n", late_stages.c_str());
  std::fflush(stdout);

  streams.clear();
  av_buffer_unref(&hw_device);
  timeEndPeriod(1);
  return 0;
}

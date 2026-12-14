#include "engine/mask_generator.h"

#include <windows.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <dml_provider_factory.h>
#include <onnxruntime_cxx_api.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <vector>

#include "engine/frame_reader.h"

using Microsoft::WRL::ComPtr;

namespace {

// Larger pictures add little to the mask's accuracy and cost a lot of time.
constexpr int kMaxLongSide = 1920;
// The model looks for the subject at this size, and refines edges at full size. Measured
// on real footage: lower loses hands and small details, and far higher loses whole heads.
constexpr double kCoarseLongSide = 768.0;
// How different two frames must be, on average from 0 to 1, to count as a new shot.
constexpr double kSceneCutDifference = 0.12;
constexpr int kSceneProbeStep = 32;
// Runs of the first frame of a shot, to let the model's memory settle on it.
constexpr int kSettleRuns = 4;
constexpr int kMaskQuantizer = 14;
// Close keyframes keep seeking in the mask quick.
constexpr int kMaskKeyframeInterval = 15;

std::mutex g_device_mutex;
std::string g_last_device;

std::string describe(int code) {
  char text[AV_ERROR_MAX_STRING_SIZE] = {};
  av_strerror(code, text, sizeof(text));
  return text;
}

void check_av(int result, const char* what) {
  if (result < 0) throw std::runtime_error(std::string(what) + ": " + describe(result));
}

int even(double value) {
  return std::max(2, static_cast<int>(std::lround(value / 2.0)) * 2);
}

// DirectML numbers adapters in plain enumeration order, so find the discrete GPU's place.
int high_performance_adapter_index() {
  ComPtr<IDXGIFactory6> factory;
  if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)))) return 0;
  ComPtr<IDXGIAdapter1> preferred;
  if (FAILED(factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&preferred)))) return 0;
  DXGI_ADAPTER_DESC1 wanted;
  preferred->GetDesc1(&wanted);
  ComPtr<IDXGIAdapter1> adapter;
  for (UINT index = 0; factory->EnumAdapters1(index, &adapter) != DXGI_ERROR_NOT_FOUND; ++index) {
    DXGI_ADAPTER_DESC1 description;
    adapter->GetDesc1(&description);
    if (description.AdapterLuid.LowPart == wanted.AdapterLuid.LowPart &&
        description.AdapterLuid.HighPart == wanted.AdapterLuid.HighPart) {
      return static_cast<int>(index);
    }
  }
  return 0;
}

class MaskWriter {
 public:
  MaskWriter(const std::string& path, int width, int height, AVRational time_base, AVRational frame_rate) {
    check_av(avformat_alloc_output_context2(&format_, nullptr, "mp4", path.c_str()), "Could not create the mask");
    const AVCodec* encoder = avcodec_find_encoder_by_name("hevc_nvenc");
    if (!encoder) throw std::runtime_error("The HEVC encoder is missing");
    codec_ = avcodec_alloc_context3(encoder);
    codec_->width = width;
    codec_->height = height;
    codec_->pix_fmt = AV_PIX_FMT_NV12;
    codec_->time_base = time_base;
    codec_->framerate = frame_rate;
    codec_->gop_size = kMaskKeyframeInterval;
    codec_->max_b_frames = 0;
    codec_->color_range = AVCOL_RANGE_JPEG;
    if (format_->oformat->flags & AVFMT_GLOBALHEADER) codec_->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    av_opt_set(codec_->priv_data, "preset", "p4", 0);
    av_opt_set(codec_->priv_data, "rc", "constqp", 0);
    av_opt_set_int(codec_->priv_data, "qp", kMaskQuantizer, 0);
    check_av(avcodec_open2(codec_, encoder, nullptr), "Could not start the mask encoder");

    stream_ = avformat_new_stream(format_, nullptr);
    check_av(avcodec_parameters_from_context(stream_->codecpar, codec_), "Mask setup failed");
    stream_->time_base = time_base;
    stream_->avg_frame_rate = frame_rate;
    check_av(avio_open(&format_->pb, path.c_str(), AVIO_FLAG_WRITE), "Could not write the mask");
    file_open_ = true;
    check_av(avformat_write_header(format_, nullptr), "Could not write the mask");

    packet_ = av_packet_alloc();
    frame_ = av_frame_alloc();
    frame_->format = AV_PIX_FMT_NV12;
    frame_->width = width;
    frame_->height = height;
    check_av(av_frame_get_buffer(frame_, 0), "Mask setup failed");
  }

  ~MaskWriter() {
    av_frame_free(&frame_);
    av_packet_free(&packet_);
    avcodec_free_context(&codec_);
    if (format_) {
      if (file_open_) avio_closep(&format_->pb);
      avformat_free_context(format_);
    }
  }

  void write(const float* alpha, size_t row_stride, int64_t pts) {
    check_av(av_frame_make_writable(frame_), "Mask encoding failed");
    for (int y = 0; y < frame_->height; ++y) {
      uint8_t* row = frame_->data[0] + static_cast<ptrdiff_t>(y) * frame_->linesize[0];
      const float* source = alpha + static_cast<size_t>(y) * row_stride;
      for (int x = 0; x < frame_->width; ++x) {
        row[x] = static_cast<uint8_t>(std::clamp(source[x], 0.0f, 1.0f) * 255.0f + 0.5f);
      }
    }
    // Only brightness carries information, so colour is left neutral.
    for (int y = 0; y < frame_->height / 2; ++y) {
      std::fill_n(frame_->data[1] + static_cast<ptrdiff_t>(y) * frame_->linesize[1], frame_->width, static_cast<uint8_t>(128));
    }
    frame_->pts = pts;
    frame_->color_range = AVCOL_RANGE_JPEG;
    send(frame_);
  }

  void finish() {
    send(nullptr);
    check_av(av_write_trailer(format_), "Could not finish the mask");
  }

 private:
  void send(AVFrame* frame) {
    check_av(avcodec_send_frame(codec_, frame), "Mask encoding failed");
    for (;;) {
      const int result = avcodec_receive_packet(codec_, packet_);
      if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) return;
      check_av(result, "Mask encoding failed");
      av_packet_rescale_ts(packet_, codec_->time_base, stream_->time_base);
      packet_->stream_index = stream_->index;
      check_av(av_interleaved_write_frame(format_, packet_), "Could not write the mask");
    }
  }

  AVFormatContext* format_ = nullptr;
  AVCodecContext* codec_ = nullptr;
  AVStream* stream_ = nullptr;
  AVPacket* packet_ = nullptr;
  AVFrame* frame_ = nullptr;
  bool file_open_ = false;
};

// The matting model, with its memory of the previous frame.
class MattingModel {
 public:
  MattingModel(const std::string& model_path, int width, int height, double downsample) : width_(width), height_(height) {
    Ort::SessionOptions options;
    // DirectML requires these two settings.
    options.DisableMemPattern();
    options.SetExecutionMode(ORT_SEQUENTIAL);
    options.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
    std::string device = "DirectML";
    OrtStatus* status = OrtSessionOptionsAppendExecutionProvider_DML(options, high_performance_adapter_index());
    if (status) {
      device = std::string("CPU (") + Ort::GetApi().GetErrorMessage(status) + ")";
      Ort::GetApi().ReleaseStatus(status);
    }
    const std::wstring wide(std::filesystem::u8path(model_path).wstring());
    session_ = std::make_unique<Ort::Session>(environment(), wide.c_str(), options);
    {
      std::lock_guard lock(g_device_mutex);
      g_last_device = device;
    }

    reset();
    ratio_ = static_cast<float>(downsample);
    source_.resize(static_cast<size_t>(width) * height * 3);
  }

  float* source_plane() { return source_.data(); }

  // Forgets earlier frames. Memory of a different shot confuses the model for a long
  // time afterwards, so this must happen at every scene change.
  void reset() {
    const int64_t one[4] = {1, 1, 1, 1};
    for (size_t i = 0; i < state_.size(); ++i) {
      state_data_[i] = 0.0f;
      state_[i] = Ort::Value::CreateTensor<float>(memory_, &state_data_[i], 1, one, 4);
    }
  }

  // Runs one frame from source_plane(). The result stays valid until the next call.
  const float* run() {
    const int64_t source_shape[4] = {1, 3, height_, width_};
    const int64_t ratio_shape[1] = {1};
    Ort::Value source = Ort::Value::CreateTensor<float>(memory_, source_.data(), source_.size(), source_shape, 4);
    Ort::Value ratio = Ort::Value::CreateTensor<float>(memory_, &ratio_, 1, ratio_shape, 1);

    const char* input_names[] = {"src", "r1i", "r2i", "r3i", "r4i", "downsample_ratio"};
    const char* output_names[] = {"pha", "r1o", "r2o", "r3o", "r4o"};
    std::array<Ort::Value, 6> inputs = {std::move(source), std::move(state_[0]), std::move(state_[1]),
                                        std::move(state_[2]), std::move(state_[3]), std::move(ratio)};
    std::vector<Ort::Value> outputs = session_->Run(Ort::RunOptions{nullptr}, input_names, inputs.data(), inputs.size(), output_names, 5);
    alpha_ = std::move(outputs[0]);
    for (size_t i = 0; i < state_.size(); ++i) state_[i] = std::move(outputs[i + 1]);
    return alpha_.GetTensorData<float>();
  }

 private:
  static Ort::Env& environment() {
    static Ort::Env env(ORT_LOGGING_LEVEL_ERROR, "vidz");
    return env;
  }

  int width_;
  int height_;
  float ratio_ = 0.25f;
  Ort::MemoryInfo memory_ = Ort::MemoryInfo::CreateCpu(OrtDeviceAllocator, OrtMemTypeCPU);
  std::unique_ptr<Ort::Session> session_;
  std::vector<float> source_;
  std::array<float, 4> state_data_ = {};
  std::array<Ort::Value, 4> state_ = {Ort::Value(nullptr), Ort::Value(nullptr), Ort::Value(nullptr), Ort::Value(nullptr)};
  Ort::Value alpha_{nullptr};
};

}  // namespace

std::string MaskGenerator::last_device() {
  std::lock_guard lock(g_device_mutex);
  return g_last_device;
}

bool MaskGenerator::run(const std::string& source_path, const std::string& output_path, const std::string& model_path,
                        const std::atomic<bool>& cancelled, const std::function<void(const Progress&)>& on_progress) {
  const std::string temporary = output_path + ".part";
  bool finished = false;
  {
    FrameReader reader(source_path);
    AVCodecContext* source = reader.codec();
    const double shrink = std::min(1.0, kMaxLongSide / static_cast<double>(std::max(source->width, source->height)));
    const int width = even(source->width * shrink);
    const int height = even(source->height * shrink);
    const double downsample = std::min(1.0, kCoarseLongSide / std::max(width, height));

    AVRational rate = reader.stream()->avg_frame_rate;
    if (rate.num <= 0 || rate.den <= 0) rate = AVRational{30, 1};
    MaskWriter writer(temporary, width, height, reader.stream()->time_base, rate);
    MattingModel model(model_path, width, height, downsample);

    std::unique_ptr<SwsContext, void (*)(SwsContext*)> scaler(nullptr, sws_freeContext);
    AVPixelFormat scaler_format = AV_PIX_FMT_NONE;
    std::vector<uint8_t> rgb(static_cast<size_t>(width) * height * 3);
    Progress progress;
    progress.frames_total = reader.estimated_frames();
    int64_t first_pts = AV_NOPTS_VALUE;
    std::vector<uint8_t> previous_probe;
    std::vector<uint8_t> probe;

    while (!cancelled) {
      AVFrame* frame = reader.next();
      if (!frame) {
        finished = true;
        break;
      }
      if (static_cast<AVPixelFormat>(frame->format) != scaler_format) {
        scaler_format = static_cast<AVPixelFormat>(frame->format);
        scaler.reset(sws_getContext(frame->width, frame->height, scaler_format, width, height, AV_PIX_FMT_RGB24, SWS_BILINEAR, nullptr, nullptr, nullptr));
        if (!scaler) throw std::runtime_error("This clip's pixel format isn't supported");
        const bool is_sd = frame->height < 720;
        const int* coefficients = sws_getCoefficients(is_sd ? SWS_CS_ITU601 : SWS_CS_ITU709);
        sws_setColorspaceDetails(scaler.get(), coefficients, frame->color_range == AVCOL_RANGE_JPEG ? 1 : 0,
                                 sws_getCoefficients(SWS_CS_DEFAULT), 1, 0, 1 << 16, 1 << 16);
      }
      uint8_t* destination[4] = {rgb.data(), nullptr, nullptr, nullptr};
      int stride[4] = {width * 3, 0, 0, 0};
      sws_scale(scaler.get(), frame->data, frame->linesize, 0, frame->height, destination, stride);

      // The model takes separate planes of red, green and blue, from 0 to 1.
      float* plane = model.source_plane();
      const size_t pixels = static_cast<size_t>(width) * height;
      constexpr float kToUnit = 1.0f / 255.0f;
      for (size_t i = 0; i < pixels; ++i) {
        plane[i] = rgb[i * 3] * kToUnit;
        plane[pixels + i] = rgb[i * 3 + 1] * kToUnit;
        plane[pixels * 2 + i] = rgb[i * 3 + 2] * kToUnit;
      }

      // Compare a sparse grid of pixels with the last frame, to spot a change of shot.
      probe.clear();
      for (int y = kSceneProbeStep / 2; y < height; y += kSceneProbeStep) {
        for (int x = kSceneProbeStep / 2; x < width; x += kSceneProbeStep) {
          const uint8_t* pixel = rgb.data() + (static_cast<size_t>(y) * width + x) * 3;
          probe.push_back(static_cast<uint8_t>((pixel[0] + 2 * pixel[1] + pixel[2]) / 4));
        }
      }
      bool new_shot = previous_probe.empty();
      if (!new_shot) {
        int64_t difference = 0;
        for (size_t i = 0; i < probe.size(); ++i) difference += std::abs(probe[i] - previous_probe[i]);
        new_shot = static_cast<double>(difference) / static_cast<double>(probe.size()) / 255.0 > kSceneCutDifference;
      }
      previous_probe.swap(probe);
      if (new_shot) {
        model.reset();
        for (int run = 0; run < kSettleRuns; ++run) model.run();
      }

      const float* alpha = model.run();

      if (first_pts == AV_NOPTS_VALUE) first_pts = frame->best_effort_timestamp;
      writer.write(alpha, static_cast<size_t>(width), frame->best_effort_timestamp - first_pts);
      ++progress.frames_done;
      if (on_progress) on_progress(progress);
    }
    if (finished) writer.finish();
  }

  std::error_code ignored;
  const auto temporary_path = std::filesystem::u8path(temporary);
  if (!finished) {
    std::filesystem::remove(temporary_path, ignored);
    return false;
  }
  std::filesystem::rename(temporary_path, std::filesystem::u8path(output_path));
  return true;
}

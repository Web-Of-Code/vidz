#include "engine/exporter.h"
#include "engine/loudness.h"

#include <d3d11.h>
#include <windows.h>
#include <wrl/client.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
#include <libavutil/opt.h>
}

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <map>
#include <memory>
#include <stdexcept>
#include <thread>

#include "engine/audio_sequence.h"
#include "engine/clip_decoder.h"
#include "engine/compositor.h"
#include "engine/gpu_device.h"

using Microsoft::WRL::ComPtr;

namespace {

constexpr int kAudioBitRate = 256000;
constexpr double kLimiterCeilingDb = -1.5;
constexpr int kMaxBitRate = 300000000;
constexpr double kKeyframeSeconds = 2.0;
constexpr double kAudioLeadSeconds = 0.25;
constexpr size_t kMaxOpenDecoders = 8;
constexpr auto kFrameTimeout = std::chrono::seconds(30);

std::string describe(int code) {
  char text[AV_ERROR_MAX_STRING_SIZE] = {};
  av_strerror(code, text, sizeof(text));
  return text;
}

void check_av(int result, const char* what) {
  if (result < 0) throw std::runtime_error(std::string(what) + ": " + describe(result));
}

void check_hr(HRESULT result, const char* what) {
  if (FAILED(result)) throw std::runtime_error(std::string(what) + " failed");
}

const char* encoder_name(Exporter::Codec codec) {
  switch (codec) {
    case Exporter::Codec::H264:
      return "h264_nvenc";
    case Exporter::Codec::Hevc:
      return "hevc_nvenc";
    case Exporter::Codec::Av1:
      return "av1_nvenc";
  }
  return "";
}

// Constant-quality levels, measured on real footage so that each named quality gives
// about the same picture in every format (roughly 37, 34.5 and 32.5 dB).
int quality_level(Exporter::Codec codec, Exporter::Quality quality) {
  constexpr int levels[3][3] = {{23, 27, 31},   // H.264
                                {22, 28, 32},   // HEVC
                                {26, 32, 38}};  // AV1
  return levels[static_cast<int>(codec)][static_cast<int>(quality)];
}

struct Output {
  AVFormatContext* format = nullptr;
  AVCodecContext* video = nullptr;
  AVCodecContext* audio = nullptr;
  AVStream* video_stream = nullptr;
  AVStream* audio_stream = nullptr;
  AVBufferRef* surfaces = nullptr;
  AVPacket* packet = nullptr;
  bool header_written = false;
  bool file_open = false;

  ~Output() {
    av_packet_free(&packet);
    avcodec_free_context(&video);
    avcodec_free_context(&audio);
    av_buffer_unref(&surfaces);
    if (format) {
      if (file_open) avio_closep(&format->pb);
      avformat_free_context(format);
    }
  }

  // Sends one frame, or nullptr to finish, and writes every packet that comes back.
  void write(AVCodecContext* codec, AVStream* stream, AVFrame* frame) {
    check_av(avcodec_send_frame(codec, frame), "Encoding failed");
    for (;;) {
      const int result = avcodec_receive_packet(codec, packet);
      if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) return;
      check_av(result, "Encoding failed");
      av_packet_rescale_ts(packet, codec->time_base, stream->time_base);
      packet->stream_index = stream->index;
      check_av(av_interleaved_write_frame(format, packet), "Writing the file failed");
    }
  }
};

// Feeds the audio encoder in the fixed-size blocks it needs.
class AudioPump {
 public:
  // With a limiter, gain is applied first and the limiter then keeps peaks under its ceiling.
  AudioPump(Output& output, std::vector<timeline::AudioClip> clips, int64_t total_samples, float gain,
            std::unique_ptr<PeakLimiter> limiter)
      : output_(output),
        reader_(std::move(clips), 0.0),
        total_samples_(total_samples),
        gain_(gain),
        limiter_(std::move(limiter)),
        skip_frames_(limiter_ ? limiter_->latency() : 0) {
    frame_ = av_frame_alloc();
    frame_->format = output.audio->sample_fmt;
    frame_->sample_rate = output.audio->sample_rate;
    frame_->nb_samples = output.audio->frame_size;
    check_av(av_channel_layout_copy(&frame_->ch_layout, &output.audio->ch_layout), "Audio setup failed");
    check_av(av_frame_get_buffer(frame_, 0), "Audio setup failed");
  }

  ~AudioPump() { av_frame_free(&frame_); }

  // Encodes until the audio is slightly ahead of this time.
  void advance_to(double seconds) {
    while (!finished_ && static_cast<double>(written_) / kAudioSampleRate < seconds) encode_block();
  }

  void finish() {
    while (!finished_) encode_block();
    output_.write(output_.audio, output_.audio_stream, nullptr);
  }

  double loudness_after() const { return after_.integrated(); }

 private:
  void encode_block() {
    const auto block = static_cast<size_t>(output_.audio->frame_size);
    while (pending_.size() < block * kAudioChannels && !input_ended_) {
      if (!reader_.read(buffer_)) {
        input_ended_ = true;
        if (!limiter_) break;
        // Push silence through, so the limiter lets go of the last of the sound.
        buffer_.assign(limiter_->latency() * kAudioChannels, 0.0f);
      }
      if (gain_ != 1.0f) {
        for (float& sample : buffer_) sample *= gain_;
      }
      if (limiter_) limiter_->process(buffer_.data(), buffer_.size() / kAudioChannels);
      // The limiter's first output is from before the start, so it is dropped.
      const size_t skip = std::min(skip_frames_, buffer_.size() / kAudioChannels);
      skip_frames_ -= skip;
      pending_.insert(pending_.end(), buffer_.begin() + static_cast<std::ptrdiff_t>(skip * kAudioChannels), buffer_.end());
    }
    // The audio must end exactly with the picture, even if the mix ends earlier.
    const int64_t remaining = total_samples_ - written_;
    if (remaining <= 0) {
      finished_ = true;
      return;
    }
    const size_t count = std::min<size_t>(block, static_cast<size_t>(remaining));
    if (pending_.size() < count * kAudioChannels) pending_.resize(count * kAudioChannels, 0.0f);

    check_av(av_frame_make_writable(frame_), "Audio encoding failed");
    frame_->nb_samples = static_cast<int>(count);
    auto* left = reinterpret_cast<float*>(frame_->data[0]);
    auto* right = reinterpret_cast<float*>(frame_->data[1]);
    for (size_t i = 0; i < count; ++i) {
      left[i] = pending_[i * kAudioChannels];
      right[i] = pending_[i * kAudioChannels + 1];
    }
    if (limiter_) after_.add(pending_.data(), count);
    frame_->pts = written_;
    output_.write(output_.audio, output_.audio_stream, frame_);
    pending_.erase(pending_.begin(), pending_.begin() + static_cast<std::ptrdiff_t>(count * kAudioChannels));
    written_ += static_cast<int64_t>(count);
  }

  Output& output_;
  AudioSequenceReader reader_;
  int64_t total_samples_;
  float gain_;
  std::unique_ptr<PeakLimiter> limiter_;
  size_t skip_frames_;
  LoudnessMeter after_;  // What is actually encoded, when normalising.
  AVFrame* frame_ = nullptr;
  std::vector<float> pending_;
  std::vector<float> buffer_;
  int64_t written_ = 0;
  bool input_ended_ = false;
  bool finished_ = false;
};

void open_video(Output& output, const Exporter::Settings& settings, GpuDevice& gpu) {
  const AVCodec* encoder = avcodec_find_encoder_by_name(encoder_name(settings.codec));
  if (!encoder) throw std::runtime_error("This FFmpeg build has no " + std::string(encoder_name(settings.codec)) + " encoder");

  output.surfaces = av_hwframe_ctx_alloc(gpu.hw_device());
  auto* frames = reinterpret_cast<AVHWFramesContext*>(output.surfaces->data);
  frames->format = AV_PIX_FMT_D3D11;
  frames->sw_format = AV_PIX_FMT_NV12;
  frames->width = settings.width;
  frames->height = settings.height;
  // No fixed pool, because a fixed pool is one texture array and D3D11 can't render
  // to an NV12 array. Without one, each surface is its own texture.
  frames->initial_pool_size = 0;
  static_cast<AVD3D11VAFramesContext*>(frames->hwctx)->BindFlags = D3D11_BIND_RENDER_TARGET;
  check_av(av_hwframe_ctx_init(output.surfaces), "Could not create encoder surfaces");

  AVCodecContext* video = avcodec_alloc_context3(encoder);
  output.video = video;
  const double fps = settings.project.fps;
  const AVRational rate = av_d2q(fps, 1000000);
  video->width = settings.width;
  video->height = settings.height;
  video->pix_fmt = AV_PIX_FMT_D3D11;
  video->hw_frames_ctx = av_buffer_ref(output.surfaces);
  video->framerate = rate;
  video->time_base = av_inv_q(rate);
  video->gop_size = std::max(1, static_cast<int>(std::lround(fps * kKeyframeSeconds)));
  video->colorspace = AVCOL_SPC_BT709;
  video->color_primaries = AVCOL_PRI_BT709;
  video->color_trc = AVCOL_TRC_BT709;
  video->color_range = AVCOL_RANGE_MPEG;
  video->bit_rate = 0;
  // Without an explicit ceiling, the HEVC and AV1 encoders quietly cap the bit rate
  // and ignore the quality level. This one is high enough never to get in the way.
  video->rc_max_rate = kMaxBitRate;
  video->rc_buffer_size = kMaxBitRate * 2;
  if (output.format->oformat->flags & AVFMT_GLOBALHEADER) video->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
  av_opt_set(video->priv_data, "preset", "p5", 0);
  av_opt_set(video->priv_data, "tune", "hq", 0);
  av_opt_set(video->priv_data, "rc", "vbr", 0);
  av_opt_set_int(video->priv_data, "cq", quality_level(settings.codec, settings.quality), 0);
  av_opt_set_int(video->priv_data, "spatial-aq", 1, 0);
  av_opt_set_int(video->priv_data, "rc-lookahead", 20, 0);
  const int result = avcodec_open2(video, encoder, nullptr);
  if (result < 0) {
    throw std::runtime_error(std::string("Could not start the ") + encoder_name(settings.codec) + " encoder: " + describe(result));
  }

  output.video_stream = avformat_new_stream(output.format, nullptr);
  check_av(avcodec_parameters_from_context(output.video_stream->codecpar, video), "Video setup failed");
  output.video_stream->time_base = video->time_base;
  output.video_stream->avg_frame_rate = rate;
}

void open_audio(Output& output) {
  const AVCodec* encoder = avcodec_find_encoder(AV_CODEC_ID_AAC);
  if (!encoder) throw std::runtime_error("This FFmpeg build has no AAC encoder");
  AVCodecContext* audio = avcodec_alloc_context3(encoder);
  output.audio = audio;
  audio->sample_fmt = AV_SAMPLE_FMT_FLTP;
  audio->sample_rate = kAudioSampleRate;
  audio->bit_rate = kAudioBitRate;
  audio->time_base = AVRational{1, kAudioSampleRate};
  const AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
  check_av(av_channel_layout_copy(&audio->ch_layout, &stereo), "Audio setup failed");
  if (output.format->oformat->flags & AVFMT_GLOBALHEADER) audio->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
  check_av(avcodec_open2(audio, encoder, nullptr), "Could not start the audio encoder");

  output.audio_stream = avformat_new_stream(output.format, nullptr);
  check_av(avcodec_parameters_from_context(output.audio_stream->codecpar, audio), "Audio setup failed");
  output.audio_stream->time_base = audio->time_base;
}

// The render target between decoding and encoding. It has more precision than the
// final 8-bit video, so that converting twice doesn't add banding.
struct Canvas {
  ComPtr<ID3D11Texture2D> texture;
  ComPtr<ID3D11RenderTargetView> target;
  ComPtr<ID3D11ShaderResourceView> view;

  Canvas(GpuDevice& gpu, int width, int height) {
    D3D11_TEXTURE2D_DESC description = {};
    description.Width = static_cast<UINT>(width);
    description.Height = static_cast<UINT>(height);
    description.MipLevels = 1;
    description.ArraySize = 1;
    description.Format = DXGI_FORMAT_R16G16B16A16_UNORM;
    description.SampleDesc.Count = 1;
    description.Usage = D3D11_USAGE_DEFAULT;
    description.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    check_hr(gpu.device()->CreateTexture2D(&description, nullptr, &texture), "CreateTexture2D");
    check_hr(gpu.device()->CreateRenderTargetView(texture.Get(), nullptr, &target), "CreateRenderTargetView");
    check_hr(gpu.device()->CreateShaderResourceView(texture.Get(), nullptr, &view), "CreateShaderResourceView");
  }
};

// The encoder's surfaces are slices of one texture, so views are made once per slice.
class SurfaceViews {
 public:
  explicit SurfaceViews(GpuDevice& gpu) : gpu_(gpu) {}

  std::pair<ID3D11RenderTargetView*, ID3D11RenderTargetView*> get(ID3D11Texture2D* texture, UINT slice) {
    Views& views = views_[{texture, slice}];
    if (!views.luma) {
      D3D11_RENDER_TARGET_VIEW_DESC description = {};
      description.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
      description.Texture2DArray.FirstArraySlice = slice;
      description.Texture2DArray.ArraySize = 1;
      description.Format = DXGI_FORMAT_R8_UNORM;
      check_hr(gpu_.device()->CreateRenderTargetView(texture, &description, &views.luma), "CreateRenderTargetView");
      description.Format = DXGI_FORMAT_R8G8_UNORM;
      check_hr(gpu_.device()->CreateRenderTargetView(texture, &description, &views.chroma), "CreateRenderTargetView");
    }
    return {views.luma.Get(), views.chroma.Get()};
  }

 private:
  struct Views {
    ComPtr<ID3D11RenderTargetView> luma;
    ComPtr<ID3D11RenderTargetView> chroma;
  };

  GpuDevice& gpu_;
  std::map<std::pair<ID3D11Texture2D*, UINT>, Views> views_;
};

// Hands out a decoder for each clip on screen, reusing any no longer needed.
class DecoderPool {
 public:
  DecoderPool(GpuDevice& gpu, const timeline::Project& project) : gpu_(gpu), project_(project) {}

  ClipDecoder& picture(const timeline::Layer& layer, const std::vector<timeline::Layer>& visible) {
    return get(layer.clip_id, layer.path, layer.source_seconds, visible);
  }

  // A clip's mask is decoded separately, under the clip's id made negative.
  ClipDecoder& mask(const timeline::Layer& layer, const std::vector<timeline::Layer>& visible) {
    return get(-layer.clip_id, layer.mask_path, layer.source_seconds, visible);
  }

 private:
  // visible holds every clip on screen in this frame, so none of them gets taken.
  ClipDecoder& get(int64_t id, const std::string& path, double source_seconds, const std::vector<timeline::Layer>& visible) {
    for (Entry& entry : entries_) {
      if (entry.clip_id == id) {
        entry.last_used = ++clock_;
        return *entry.decoder;
      }
    }
    const auto in_use = [&](const Entry& entry) {
      return std::any_of(visible.begin(), visible.end(), [&](const timeline::Layer& item) {
        return item.clip_id == entry.clip_id || -item.clip_id == entry.clip_id;
      });
    };

    // Crossing a split with nothing removed just carries on decoding.
    if (const timeline::Clip* clip = timeline::find(project_, id < 0 ? -id : id)) {
      if (const timeline::Clip* before = timeline::continues_from(project_, *clip)) {
        const int64_t before_id = id < 0 ? -before->id : before->id;
        for (Entry& entry : entries_) {
          if (entry.clip_id == before_id) {
            entry.clip_id = id;
            entry.last_used = ++clock_;
            return *entry.decoder;
          }
        }
      }
    }

    Entry* chosen = nullptr;
    for (Entry& entry : entries_) {
      if (entry.path == path && !in_use(entry)) chosen = &entry;
    }
    if (!chosen) {
      // Other files' idle decoders only hold video memory, so one can go now.
      if (entries_.size() >= kMaxOpenDecoders) {
        auto oldest = entries_.end();
        for (auto entry = entries_.begin(); entry != entries_.end(); ++entry) {
          if (!in_use(*entry) && (oldest == entries_.end() || entry->last_used < oldest->last_used)) oldest = entry;
        }
        if (oldest != entries_.end()) entries_.erase(oldest);
      }
      entries_.push_back({path, id, std::make_unique<ClipDecoder>(path, gpu_.hw_device(), nullptr), 0});
      chosen = &entries_.back();
    }
    chosen->clip_id = id;
    chosen->last_used = ++clock_;
    chosen->decoder->seek(source_seconds);
    return *chosen->decoder;
  }

  struct Entry {
    std::string path;
    int64_t clip_id;
    std::unique_ptr<ClipDecoder> decoder;
    int64_t last_used;
  };

  GpuDevice& gpu_;
  const timeline::Project& project_;
  std::vector<Entry> entries_;
  int64_t clock_ = 0;
};

}  // namespace

Exporter::Exporter(Settings settings, std::function<void(const std::string&)> on_finished)
    : settings_(std::move(settings)), on_finished_(std::move(on_finished)) {
  frames_total_ = timeline::length(settings_.project);
  worker_ = std::thread([this] { run(); });
}

Exporter::~Exporter() {
  cancelled_ = true;
  worker_.join();
}

void Exporter::run() {
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  // A partly written file must never be mistaken for a finished one.
  const std::string temporary = settings_.path + ".part";
  std::string error;
  try {
    GpuDevice gpu;
    Compositor compositor(gpu);
    Canvas canvas(gpu, settings_.width, settings_.height);
    SurfaceViews surface_views(gpu);
    const timeline::Project& project = settings_.project;
    DecoderPool decoders(gpu, project);

    Output output;
    output.packet = av_packet_alloc();
    check_av(avformat_alloc_output_context2(&output.format, nullptr, settings_.matroska ? "matroska" : "mp4", temporary.c_str()),
             "Could not create the output file");
    open_video(output, settings_, gpu);

    std::vector<timeline::AudioClip> sound = timeline::audio_clips(project);
    const bool any_audio = !sound.empty();
    if (any_audio) open_audio(output);

    check_av(avio_open(&output.format->pb, temporary.c_str(), AVIO_FLAG_WRITE), "Could not write to that location");
    output.file_open = true;
    AVDictionary* options = nullptr;
    // Lets a web player start before the whole file has downloaded.
    if (!settings_.matroska) av_dict_set(&options, "movflags", "+faststart", 0);
    const int header_result = avformat_write_header(output.format, &options);
    av_dict_free(&options);
    check_av(header_result, "Could not write the file header");
    output.header_written = true;

    const double fps = project.fps;
    const double total_seconds = static_cast<double>(frames_total_) / fps;
    const int64_t total_samples = std::llround(total_seconds * kAudioSampleRate);
    float gain = 1;
    if (any_audio && settings_.normalize_loudness) {
      // A first pass over the mix alone, so the whole programme's loudness is known before encoding.
      LoudnessMeter meter;
      AudioSequenceReader reader(sound, 0.0);
      std::vector<float> buffer;
      int64_t measured = 0;
      while (measured < total_samples && !cancelled_ && reader.read(buffer)) {
        const auto frames = std::min<int64_t>(static_cast<int64_t>(buffer.size() / kAudioChannels), total_samples - measured);
        meter.add(buffer.data(), static_cast<size_t>(frames));
        measured += frames;
      }
      loudness_before_ = meter.integrated();
      peak_before_ = meter.true_peak();
      gain_db_ = loudness_gain_db(loudness_before_, peak_before_);
      gain = static_cast<float>(std::pow(10.0, gain_db_ / 20));
    }
    std::unique_ptr<AudioPump> audio;
    if (any_audio && !cancelled_) {
      // A little under the -1 dBTP target, to leave room for peaks between samples and for AAC.
      auto limiter = settings_.normalize_loudness ? std::make_unique<PeakLimiter>(kLimiterCeilingDb) : nullptr;
      audio = std::make_unique<AudioPump>(output, std::move(sound), total_samples, gain, std::move(limiter));
    }

    AVFrame* surface = av_frame_alloc();
    std::unique_ptr<AVFrame, void (*)(AVFrame*)> surface_owner(surface, [](AVFrame* frame) { av_frame_free(&frame); });

    for (int64_t frame_index = 0; frame_index < frames_total_ && !cancelled_; ++frame_index) {
      const std::vector<timeline::Layer> layers = timeline::layers_at(project, frame_index);
      compositor.begin(canvas.target.Get(), settings_.width, settings_.height);
      for (const timeline::Layer& layer : layers) {
        if (cancelled_) break;
        if (layer.kind == timeline::ClipKind::Text) {
          compositor.draw_text(layer);
          continue;
        }
        if (layer.kind == timeline::ClipKind::Image) {
          compositor.draw_image(layer);
          continue;
        }
        const auto acquire_exact = [&](ClipDecoder& decoder) -> AVFrame* {
          decoder.set_clock(layer.source_seconds, 1);
          const auto waited_from = std::chrono::steady_clock::now();
          while (!decoder.is_ready(layer.source_seconds) && !cancelled_) {
            const std::string decode_error = decoder.error();
            if (!decode_error.empty()) throw std::runtime_error(decode_error);
            if (std::chrono::steady_clock::now() - waited_from > kFrameTimeout) {
              throw std::runtime_error("Timed out decoding " + layer.path);
            }
            std::this_thread::sleep_for(std::chrono::microseconds(200));
          }
          if (cancelled_) return nullptr;
          AVFrame* decoded = decoder.acquire(layer.source_seconds, nullptr);
          if (!decoded) throw std::runtime_error("Could not decode " + layer.path);
          return decoded;
        };

        AVFrame* decoded = acquire_exact(decoders.picture(layer, layers));
        AVFrame* mask = decoded && !layer.mask_path.empty() ? acquire_exact(decoders.mask(layer, layers)) : nullptr;
        if (decoded && (mask || layer.mask_path.empty())) compositor.draw_video(*decoded, layer, mask);
        av_frame_free(&decoded);
        av_frame_free(&mask);
      }
      if (cancelled_) break;

      av_frame_unref(surface);
      check_av(av_hwframe_get_buffer(output.surfaces, surface, 0), "Out of encoder surfaces");
      auto* texture = reinterpret_cast<ID3D11Texture2D*>(surface->data[0]);
      const UINT slice = static_cast<UINT>(reinterpret_cast<intptr_t>(surface->data[1]));
      const auto [luma, chroma] = surface_views.get(texture, slice);
      compositor.convert_to_nv12(canvas.view.Get(), luma, chroma, settings_.width, settings_.height);
      gpu.context()->Flush();

      surface->pts = frame_index;
      surface->colorspace = AVCOL_SPC_BT709;
      surface->color_primaries = AVCOL_PRI_BT709;
      surface->color_trc = AVCOL_TRC_BT709;
      surface->color_range = AVCOL_RANGE_MPEG;
      output.write(output.video, output.video_stream, surface);

      if (audio) audio->advance_to(static_cast<double>(frame_index + 1) / fps + kAudioLeadSeconds);
      frames_done_ = frame_index + 1;
    }

    if (!cancelled_) {
      output.write(output.video, output.video_stream, nullptr);
      if (audio) {
        audio->finish();
        if (settings_.normalize_loudness) loudness_after_ = audio->loudness_after();
      }
      check_av(av_write_trailer(output.format), "Could not finish the file");
    }
  } catch (const std::exception& failure) {
    error = failure.what();
  }

  // The encoder and file are closed by now, so the file can safely move or go.
  std::error_code ignored;
  if (cancelled_ || !error.empty()) {
    std::filesystem::remove(std::filesystem::u8path(temporary), ignored);
  } else {
    std::error_code rename_error;
    std::filesystem::rename(std::filesystem::u8path(temporary), std::filesystem::u8path(settings_.path), rename_error);
    if (rename_error) {
      error = "Could not save the finished file: " + rename_error.message();
      std::filesystem::remove(std::filesystem::u8path(temporary), ignored);
    }
  }
  CoUninitialize();
  if (on_finished_) on_finished_(error);
}

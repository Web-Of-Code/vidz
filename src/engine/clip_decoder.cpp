#include "engine/clip_decoder.h"

#include <d3d11.h>
#include <windows.h>
#include <avrt.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
}

#include "engine/alpha_stream.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <stdexcept>
#include <vector>

namespace {

constexpr size_t kCacheFrames = 32;
// Software frames are full pictures in system memory, so fewer are kept. This still covers the read-ahead.
constexpr size_t kSoftwareCacheFrames = 14;
constexpr int kReadAheadFrames = 8;
constexpr int kReverseRefillFrames = 6;
constexpr int kSkipAheadFrames = 16;
constexpr int kBackgroundPauseMs = 8;
// A forward seek this close is reached faster by decoding on than by seeking.
constexpr double kDecodeThroughSeconds = 1.0;
// Frames held outside the cache: the one on screen, and one being handed over.
constexpr int kExtraSurfaces = 4;

std::string describe(int code) {
  char text[AV_ERROR_MAX_STRING_SIZE] = {};
  av_strerror(code, text, sizeof(text));
  return text;
}

enum AVPixelFormat choose_d3d11_format(AVCodecContext* context, const enum AVPixelFormat* formats) {
  for (const enum AVPixelFormat* format = formats; *format != AV_PIX_FMT_NONE; ++format) {
    if (*format != AV_PIX_FMT_D3D11) continue;
    AVBufferRef* frames_ref = nullptr;
    if (avcodec_get_hw_frames_parameters(context, context->hw_device_ctx, AV_PIX_FMT_D3D11, &frames_ref) < 0) {
      return AV_PIX_FMT_NONE;
    }
    auto* frames = reinterpret_cast<AVHWFramesContext*>(frames_ref->data);
    frames->initial_pool_size += static_cast<int>(kCacheFrames) + kExtraSurfaces;
    static_cast<AVD3D11VAFramesContext*>(frames->hwctx)->BindFlags |= D3D11_BIND_SHADER_RESOURCE;
    if (av_hwframe_ctx_init(frames_ref) < 0) {
      av_buffer_unref(&frames_ref);
      return AV_PIX_FMT_NONE;
    }
    av_buffer_unref(&context->hw_frames_ctx);
    context->hw_frames_ctx = frames_ref;
    return AV_PIX_FMT_D3D11;
  }
  return AV_PIX_FMT_NONE;
}

}  // namespace

ClipDecoder::ClipDecoder(const std::string& path, AVBufferRef* hw_device, std::function<void()> on_frame)
    : on_frame_(std::move(on_frame)) {
  int result = avformat_open_input(&format_, path.c_str(), nullptr, nullptr);
  if (result < 0) throw std::runtime_error("Cannot open file: " + describe(result));
  result = avformat_find_stream_info(format_, nullptr);
  if (result < 0) {
    avformat_close_input(&format_);
    throw std::runtime_error("Cannot read file: " + describe(result));
  }

  const AVCodec* codec = nullptr;
  stream_index_ = av_find_best_stream(format_, AVMEDIA_TYPE_VIDEO, -1, -1, &codec, 0);
  if (stream_index_ < 0 || !codec) {
    avformat_close_input(&format_);
    throw std::runtime_error("No playable video in this file");
  }
  AVStream* stream = format_->streams[stream_index_];
  // Transparent video cannot use the GPU decoders, which drop the alpha channel.
  software_ = alpha_stream::needs_software(stream);
  if (software_) {
    codec = alpha_stream::decoder_for(stream);
    cache_frames_ = kSoftwareCacheFrames;
    if (!codec) {
      avformat_close_input(&format_);
      throw std::runtime_error("No decoder for this transparent video");
    }
  }
  time_base_ = av_q2d(stream->time_base);
  first_pts_ = stream->start_time != AV_NOPTS_VALUE ? stream->start_time : 0;
  AVRational rate = stream->avg_frame_rate;
  if (rate.num <= 0 || rate.den <= 0) rate = stream->r_frame_rate;
  if (rate.num > 0 && rate.den > 0) frame_rate_ = av_q2d(rate);
  frame_ticks_ = std::max<int64_t>(1, std::llround(1.0 / (frame_rate_ * time_base_)));
  if (format_->duration > 0) duration_ = static_cast<double>(format_->duration) / AV_TIME_BASE;
  has_audio_ = av_find_best_stream(format_, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0) >= 0;

  codec_ = avcodec_alloc_context3(codec);
  avcodec_parameters_to_context(codec_, stream->codecpar);
  if (software_) {
    codec_->thread_count = static_cast<int>(std::clamp(std::thread::hardware_concurrency(), 2u, 8u));
  } else {
    codec_->hw_device_ctx = av_buffer_ref(hw_device);
    codec_->get_format = choose_d3d11_format;
    codec_->thread_count = 1;
  }
  result = avcodec_open2(codec_, codec, nullptr);
  if (result < 0) {
    avcodec_free_context(&codec_);
    avformat_close_input(&format_);
    throw std::runtime_error("Cannot open decoder: " + describe(result));
  }
  worker_ = std::thread([this] { decode_loop(); });
}

ClipDecoder::~ClipDecoder() {
  {
    std::lock_guard lock(mutex_);
    stop_ = true;
  }
  changed_.notify_all();
  worker_.join();
  for (auto& entry : frames_) av_frame_free(&entry.second);
  sws_freeContext(scaler_);
  avcodec_free_context(&codec_);
  avformat_close_input(&format_);
}

// Converts a decoded picture to RGBA with the colour matrix the footage asks for, then
// multiplies the colour by alpha, which is the form the compositor blends.
AVFrame* ClipDecoder::to_premultiplied_rgba(const AVFrame& frame) {
  AVFrame* out = av_frame_alloc();
  out->format = AV_PIX_FMT_RGBA;
  out->width = frame.width;
  out->height = frame.height;
  if (av_frame_get_buffer(out, 32) < 0) {
    av_frame_free(&out);
    return nullptr;
  }
  scaler_ = sws_getCachedContext(scaler_, frame.width, frame.height, static_cast<AVPixelFormat>(frame.format), frame.width, frame.height,
                                 AV_PIX_FMT_RGBA, SWS_BILINEAR, nullptr, nullptr, nullptr);
  if (!scaler_) {
    av_frame_free(&out);
    return nullptr;
  }
  // Unlabelled HD video is BT.709 in practice, while swscale assumes BT.601.
  const bool use_601 = frame.colorspace == AVCOL_SPC_BT470BG || frame.colorspace == AVCOL_SPC_SMPTE170M ||
                       (frame.colorspace == AVCOL_SPC_UNSPECIFIED && frame.height < 720);
  const int* coefficients = sws_getCoefficients(use_601 ? SWS_CS_ITU601 : SWS_CS_ITU709);
  sws_setColorspaceDetails(scaler_, coefficients, frame.color_range == AVCOL_RANGE_JPEG ? 1 : 0, sws_getCoefficients(SWS_CS_DEFAULT), 1, 0,
                           1 << 16, 1 << 16);
  sws_scale(scaler_, frame.data, frame.linesize, 0, frame.height, out->data, out->linesize);

  for (int y = 0; y < out->height; ++y) {
    uint8_t* pixel = out->data[0] + static_cast<ptrdiff_t>(y) * out->linesize[0];
    for (int x = 0; x < out->width; ++x, pixel += 4) {
      const int alpha = pixel[3];
      if (alpha == 255) continue;
      pixel[0] = static_cast<uint8_t>((pixel[0] * alpha + 127) / 255);
      pixel[1] = static_cast<uint8_t>((pixel[1] * alpha + 127) / 255);
      pixel[2] = static_cast<uint8_t>((pixel[2] * alpha + 127) / 255);
    }
  }
  av_frame_copy_props(out, &frame);
  out->format = AV_PIX_FMT_RGBA;
  return out;
}

int ClipDecoder::width() const {
  return codec_->width;
}

int ClipDecoder::height() const {
  return codec_->height;
}

int64_t ClipDecoder::to_ticks(double seconds) const {
  return first_pts_ + std::llround(seconds / time_base_);
}

double ClipDecoder::to_seconds(int64_t ticks) const {
  return static_cast<double>(ticks - first_pts_) * time_base_;
}

void ClipDecoder::set_clock(double seconds, int direction) {
  {
    std::lock_guard lock(mutex_);
    clock_ticks_ = to_ticks(seconds);
    direction_ = direction;
  }
  changed_.notify_all();
}

void ClipDecoder::seek(double seconds, bool force) {
  {
    std::lock_guard lock(mutex_);
    seek_target_ = to_ticks(seconds);
    clock_ticks_ = seek_target_;
    seek_pending_ = true;
    seek_forced_ = seek_forced_ || force;
  }
  changed_.notify_all();
}

AVFrame* ClipDecoder::acquire(double seconds, double* frame_seconds) {
  std::lock_guard lock(mutex_);
  if (frames_.empty()) return nullptr;
  // Timestamps are rounded in many containers, so allow a little slack.
  auto next = frames_.upper_bound(to_ticks(seconds) + frame_ticks_ / 4);
  auto chosen = next == frames_.begin() ? next : std::prev(next);
  if (frame_seconds) *frame_seconds = to_seconds(chosen->first);
  return av_frame_clone(chosen->second);
}

bool ClipDecoder::is_ready(double seconds) const {
  std::lock_guard lock(mutex_);
  const int64_t target = to_ticks(seconds);
  auto next = frames_.upper_bound(target + frame_ticks_ / 4);
  if (next == frames_.begin()) return false;
  if (target - std::prev(next)->first < frame_ticks_ / 2 + frame_ticks_ / 4) return true;
  if (seek_pending_) return false;
  // Otherwise the frame found is only final once decoding has moved past it.
  return input_ended_ || decoded_ticks_ >= target;
}

std::string ClipDecoder::error() const {
  std::lock_guard lock(mutex_);
  return error_;
}

bool ClipDecoder::wants_reverse_refill() const {
  if (direction_ >= 0 || frames_.empty()) return false;
  const int64_t lowest = frames_.begin()->first;
  return lowest > first_pts_ + frame_ticks_ / 2 && lowest > clock_ticks_ - kReverseRefillFrames * frame_ticks_;
}

bool ClipDecoder::should_decode() const {
  if (input_ended_) return false;
  if (direction_ < 0) return decoded_ticks_ < reverse_limit_;
  return decoded_ticks_ < clock_ticks_ + kReadAheadFrames * frame_ticks_;
}

void ClipDecoder::perform_seek(int64_t target) {
  avcodec_flush_buffers(codec_);
  if (av_seek_frame(format_, stream_index_, target, AVSEEK_FLAG_BACKWARD) < 0) {
    av_seek_frame(format_, stream_index_, first_pts_, AVSEEK_FLAG_BACKWARD);
  }
  // Frames from wherever the playhead was before would look like part of this stretch.
  // With keyframes close together, too few new ones arrive to push them out.
  const int64_t reach = static_cast<int64_t>(cache_frames_) * frame_ticks_;
  for (auto entry = frames_.begin(); entry != frames_.end();) {
    if (std::llabs(entry->first - target) > reach) {
      av_frame_free(&entry->second);
      entry = frames_.erase(entry);
    } else {
      ++entry;
    }
  }
  decoded_ticks_ = INT64_MIN;
  input_ended_ = false;
  frame_since_seek_ = false;
}

void ClipDecoder::insert(AVFrame* frame) {
  const int64_t pts = frame->best_effort_timestamp;
  if (frames_.count(pts) != 0) {
    av_frame_free(&frame);
    return;
  }
  if (frames_.size() >= cache_frames_) {
    auto farthest = frames_.begin();
    int64_t farthest_distance = -1;
    for (auto entry = frames_.begin(); entry != frames_.end(); ++entry) {
      const int64_t distance = std::llabs(entry->first - clock_ticks_);
      if (distance > farthest_distance) {
        farthest_distance = distance;
        farthest = entry;
      }
    }
    if (std::llabs(pts - clock_ticks_) >= farthest_distance) {
      av_frame_free(&frame);
      return;
    }
    av_frame_free(&farthest->second);
    frames_.erase(farthest);
  }
  frames_[pts] = frame;
}

void ClipDecoder::decode_loop() {
  DWORD task_index = 0;
  AvSetMmThreadCharacteristicsW(L"Playback", &task_index);

  AVPacket* packet = av_packet_alloc();
  AVFrame* frame = av_frame_alloc();
  bool drained = false;

  for (;;) {
    {
      std::unique_lock lock(mutex_);
      changed_.wait(lock, [this] {
        return stop_ || seek_pending_ || should_decode() || (wants_reverse_refill() && decoded_ticks_ >= reverse_limit_);
      });
      if (stop_) break;

      if (wants_reverse_refill() && !seek_pending_ && decoded_ticks_ >= reverse_limit_) {
        const int64_t lowest = frames_.begin()->first;
        reverse_limit_ = lowest;
        perform_seek(lowest - frame_ticks_);
        drained = false;
      }

      // During a scrub, finish at least one frame before moving on, so the
      // picture keeps updating however quickly new targets arrive.
      if (seek_pending_ && (frame_since_seek_ || seek_forced_)) {
        const int64_t target = seek_target_;
        const bool forced = seek_forced_;
        seek_pending_ = false;
        seek_forced_ = false;
        auto next = frames_.upper_bound(target + frame_ticks_ / 4);
        const bool cached = next != frames_.begin() && target - std::prev(next)->first < frame_ticks_ / 2 + frame_ticks_ / 4;
        const auto near_ticks = static_cast<int64_t>(kDecodeThroughSeconds / time_base_);
        const bool reachable = !input_ended_ && decoded_ticks_ != INT64_MIN && target >= decoded_ticks_ &&
                               target - decoded_ticks_ < near_ticks;
        if (forced || !(cached || reachable)) {
          perform_seek(target);
          reverse_limit_ = target;
          drained = false;
        }
      }
      if (input_ended_) continue;

      // When far behind the target, skip frames nothing else depends on. With a
      // keyframe only every 10 seconds, this saves most of the work of a seek.
      const int64_t goal = direction_ < 0 ? reverse_limit_ : clock_ticks_;
      // Nothing is skipped until the first frame arrives and shows where the seek
      // landed, because the target may be one of the very next frames.
      const bool far_behind = decoded_ticks_ != INT64_MIN && goal - decoded_ticks_ > kSkipAheadFrames * frame_ticks_;
      codec_->skip_frame = far_behind ? AVDISCARD_NONREF : AVDISCARD_DEFAULT;
    }

    int result = 0;
    if (!drained) {
      result = av_read_frame(format_, packet);
      if (result < 0) {
        drained = true;
        result = avcodec_send_packet(codec_, nullptr);
      } else if (packet->stream_index == stream_index_) {
        result = avcodec_send_packet(codec_, packet);
        av_packet_unref(packet);
      } else {
        av_packet_unref(packet);
        continue;
      }
    }
    if (result < 0 && result != AVERROR_EOF && result != AVERROR(EAGAIN)) {
      std::lock_guard lock(mutex_);
      if (!software_ && !codec_->hw_frames_ctx) {
        error_ = "This format can't be played yet: your GPU has no hardware decoder for it";
        input_ended_ = true;
        continue;
      }
    }

    for (;;) {
      result = avcodec_receive_frame(codec_, frame);
      if (result == AVERROR_EOF) {
        std::lock_guard lock(mutex_);
        input_ended_ = true;
        drained = false;
        break;
      }
      if (result < 0) break;

      bool notify = false;
      // Converting a software picture is slow, so it happens before taking the lock.
      AVFrame* converted = software_ && frame->format != AV_PIX_FMT_D3D11 ? to_premultiplied_rgba(*frame) : nullptr;
      {
        std::lock_guard lock(mutex_);
        if (frame->format == AV_PIX_FMT_D3D11 || converted) {
          decoded_ticks_ = frame->best_effort_timestamp;
          notify = !frame_since_seek_ || std::llabs(decoded_ticks_ - clock_ticks_) <= frame_ticks_;
          frame_since_seek_ = true;
          insert(converted ? converted : av_frame_clone(frame));
          converted = nullptr;
        }
      }
      av_frame_unref(frame);
      if (notify && on_frame_) on_frame_();
      if (background_) std::this_thread::sleep_for(std::chrono::milliseconds(kBackgroundPauseMs));
    }
  }

  av_frame_free(&frame);
  av_packet_free(&packet);
}

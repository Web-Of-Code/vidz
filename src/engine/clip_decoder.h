#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>

struct AVCodecContext;
struct AVFormatContext;
struct AVFrame;
struct AVBufferRef;
struct SwsContext;

// Decodes one file on its own thread into a cache of GPU frames around the
// playhead. Backward steps, reverse play and scrubbing all read from this cache.
class ClipDecoder {
 public:
  // Throws std::runtime_error if the file cannot be opened.
  ClipDecoder(const std::string& path, AVBufferRef* hw_device, std::function<void()> on_frame);
  ~ClipDecoder();
  ClipDecoder(const ClipDecoder&) = delete;
  ClipDecoder& operator=(const ClipDecoder&) = delete;

  double duration() const { return duration_; }
  double frame_rate() const { return frame_rate_; }
  double frame_duration() const { return 1.0 / frame_rate_; }
  bool has_audio() const { return has_audio_; }
  // True when the pictures come from the software decoder with transparency. They are handed out
  // as AV_PIX_FMT_RGBA frames in system memory, premultiplied by alpha, instead of GPU frames.
  bool is_software() const { return software_; }
  int width() const;
  int height() const;

  // Tells the cache where the playhead is. direction is below 0 for reverse play.
  void set_clock(double seconds, int direction);

  // A background decoder is getting ready for a later clip. It paces itself, because
  // the GPU has one decode engine and the clip now playing must come first.
  void set_background(bool background) { background_ = background; }

  // Requests the frame at this time. force discards the current decode position.
  void seek(double seconds, bool force = false);

  // Returns a new reference to the frame showing at this time, or the nearest
  // one if it has not been decoded yet, or nullptr if nothing is available.
  AVFrame* acquire(double seconds, double* frame_seconds);

  // True once the exact frame for this time is in the cache.
  bool is_ready(double seconds) const;

  std::string error() const;

 private:
  void decode_loop();
  void perform_seek(int64_t target);
  void insert(AVFrame* frame);
  bool should_decode() const;
  bool wants_reverse_refill() const;
  AVFrame* to_premultiplied_rgba(const AVFrame& frame);

  int64_t to_ticks(double seconds) const;
  double to_seconds(int64_t ticks) const;

  AVFormatContext* format_ = nullptr;
  AVCodecContext* codec_ = nullptr;
  int stream_index_ = -1;
  double time_base_ = 0;
  int64_t first_pts_ = 0;
  int64_t frame_ticks_ = 1;
  double duration_ = 0;
  double frame_rate_ = 30;
  bool has_audio_ = false;
  bool software_ = false;
  size_t cache_frames_ = 32;
  SwsContext* scaler_ = nullptr;
  std::atomic<bool> background_{false};
  std::function<void()> on_frame_;

  mutable std::mutex mutex_;
  std::condition_variable changed_;
  std::map<int64_t, AVFrame*> frames_;
  int64_t clock_ticks_ = 0;
  int direction_ = 0;
  bool seek_pending_ = false;
  bool seek_forced_ = false;
  int64_t seek_target_ = 0;
  bool frame_since_seek_ = true;
  int64_t decoded_ticks_ = INT64_MIN;
  int64_t reverse_limit_ = INT64_MIN;
  bool input_ended_ = false;
  bool stop_ = false;
  std::string error_;

  std::thread worker_;
};

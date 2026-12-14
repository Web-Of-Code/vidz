#pragma once

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
}

#include <cmath>
#include <stdexcept>
#include <string>

// Reads a file's frames in display order, on the CPU. This handles every format, for
// background jobs that have no need for the speed of hardware decoding.
class FrameReader {
 public:
  explicit FrameReader(const std::string& path) {
    check(avformat_open_input(&format_, path.c_str(), nullptr, nullptr), "Could not open the clip");
    check(avformat_find_stream_info(format_, nullptr), "Could not read the clip");
    const AVCodec* decoder = nullptr;
    stream_index_ = av_find_best_stream(format_, AVMEDIA_TYPE_VIDEO, -1, -1, &decoder, 0);
    if (stream_index_ < 0 || !decoder) throw std::runtime_error("The clip has no video");
    stream_ = format_->streams[stream_index_];
    codec_ = avcodec_alloc_context3(decoder);
    avcodec_parameters_to_context(codec_, stream_->codecpar);
    codec_->thread_count = 0;
    check(avcodec_open2(codec_, decoder, nullptr), "Could not start the decoder");
    packet_ = av_packet_alloc();
    frame_ = av_frame_alloc();
  }

  ~FrameReader() {
    av_frame_free(&frame_);
    av_packet_free(&packet_);
    avcodec_free_context(&codec_);
    avformat_close_input(&format_);
  }

  FrameReader(const FrameReader&) = delete;
  FrameReader& operator=(const FrameReader&) = delete;

  // Returns the next frame, valid until the next call, or nullptr at the end.
  AVFrame* next() {
    av_frame_unref(frame_);
    for (;;) {
      const int result = avcodec_receive_frame(codec_, frame_);
      if (result == 0) return frame_;
      if (result == AVERROR_EOF) return nullptr;
      if (input_ended_) return nullptr;
      if (av_read_frame(format_, packet_) < 0) {
        input_ended_ = true;
        avcodec_send_packet(codec_, nullptr);
        continue;
      }
      if (packet_->stream_index == stream_index_) avcodec_send_packet(codec_, packet_);
      av_packet_unref(packet_);
    }
  }

  AVStream* stream() const { return stream_; }
  AVCodecContext* codec() const { return codec_; }
  int64_t estimated_frames() const {
    if (stream_->nb_frames > 0) return stream_->nb_frames;
    return std::llround(static_cast<double>(format_->duration) / AV_TIME_BASE * av_q2d(stream_->avg_frame_rate));
  }

 private:
  static void check(int result, const char* what) {
    if (result < 0) {
      char text[AV_ERROR_MAX_STRING_SIZE] = {};
      av_strerror(result, text, sizeof(text));
      throw std::runtime_error(std::string(what) + ": " + text);
    }
  }

  AVFormatContext* format_ = nullptr;
  AVCodecContext* codec_ = nullptr;
  AVStream* stream_ = nullptr;
  AVPacket* packet_ = nullptr;
  AVFrame* frame_ = nullptr;
  int stream_index_ = -1;
  bool input_ended_ = false;
};

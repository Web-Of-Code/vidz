#include "engine/proxy_generator.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <memory>
#include <stdexcept>

#include "engine/frame_reader.h"

namespace {

constexpr int kExportQuantizer = 18;
constexpr int kEditingQuantizer = 30;
constexpr double kKeyframeSeconds = 0.5;

void check_av(int result, const char* what) {
  if (result < 0) {
    char text[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(result, text, sizeof(text));
    throw std::runtime_error(std::string(what) + ": " + text);
  }
}

class CopyWriter {
 public:
  CopyWriter(const std::string& path, int width, int height, AVRational time_base, AVRational rate, int quantizer) {
    check_av(avformat_alloc_output_context2(&format_, nullptr, "mp4", path.c_str()), "Could not create the editing copy");
    const AVCodec* encoder = avcodec_find_encoder_by_name("hevc_nvenc");
    if (!encoder) throw std::runtime_error("The HEVC encoder is missing");
    codec_ = avcodec_alloc_context3(encoder);
    codec_->width = width;
    codec_->height = height;
    codec_->pix_fmt = AV_PIX_FMT_NV12;
    codec_->time_base = time_base;
    codec_->framerate = rate;
    codec_->gop_size = std::max(1, static_cast<int>(std::lround(av_q2d(rate) * kKeyframeSeconds)));
    codec_->max_b_frames = 0;
    codec_->colorspace = AVCOL_SPC_BT709;
    codec_->color_primaries = AVCOL_PRI_BT709;
    codec_->color_trc = AVCOL_TRC_BT709;
    codec_->color_range = AVCOL_RANGE_MPEG;
    if (format_->oformat->flags & AVFMT_GLOBALHEADER) codec_->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    av_opt_set(codec_->priv_data, "preset", "p4", 0);
    av_opt_set(codec_->priv_data, "rc", "constqp", 0);
    av_opt_set_int(codec_->priv_data, "qp", quantizer, 0);
    check_av(avcodec_open2(codec_, encoder, nullptr), "Could not start the encoder");

    stream_ = avformat_new_stream(format_, nullptr);
    check_av(avcodec_parameters_from_context(stream_->codecpar, codec_), "Editing copy setup failed");
    stream_->time_base = time_base;
    stream_->avg_frame_rate = rate;
    check_av(avio_open(&format_->pb, path.c_str(), AVIO_FLAG_WRITE), "Could not write the editing copy");
    file_open_ = true;
    check_av(avformat_write_header(format_, nullptr), "Could not write the editing copy");

    packet_ = av_packet_alloc();
    frame_ = av_frame_alloc();
    frame_->format = AV_PIX_FMT_NV12;
    frame_->width = width;
    frame_->height = height;
    check_av(av_frame_get_buffer(frame_, 0), "Editing copy setup failed");
  }

  ~CopyWriter() {
    av_frame_free(&frame_);
    av_packet_free(&packet_);
    avcodec_free_context(&codec_);
    if (format_) {
      if (file_open_) avio_closep(&format_->pb);
      avformat_free_context(format_);
    }
  }

  AVFrame* frame() {
    check_av(av_frame_make_writable(frame_), "Encoding failed");
    return frame_;
  }

  void write(int64_t pts) {
    frame_->pts = pts;
    frame_->colorspace = AVCOL_SPC_BT709;
    frame_->color_range = AVCOL_RANGE_MPEG;
    send(frame_);
  }

  void finish() {
    send(nullptr);
    check_av(av_write_trailer(format_), "Could not finish the editing copy");
  }

 private:
  void send(AVFrame* frame) {
    check_av(avcodec_send_frame(codec_, frame), "Encoding failed");
    for (;;) {
      const int result = avcodec_receive_packet(codec_, packet_);
      if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) return;
      check_av(result, "Encoding failed");
      av_packet_rescale_ts(packet_, codec_->time_base, stream_->time_base);
      packet_->stream_index = stream_->index;
      check_av(av_interleaved_write_frame(format_, packet_), "Could not write the editing copy");
    }
  }

  AVFormatContext* format_ = nullptr;
  AVCodecContext* codec_ = nullptr;
  AVStream* stream_ = nullptr;
  AVPacket* packet_ = nullptr;
  AVFrame* frame_ = nullptr;
  bool file_open_ = false;
};

}  // namespace

bool make_editing_copy(const std::string& source_path, const std::string& output_path, bool for_export,
                       const std::atomic<bool>& cancelled, const std::function<void(double)>& on_progress) {
  const std::string temporary = output_path + ".part";
  bool finished = false;
  {
    FrameReader reader(source_path);
    const int width = reader.codec()->width & ~1;
    const int height = reader.codec()->height & ~1;
    AVRational rate = reader.stream()->avg_frame_rate;
    if (rate.num <= 0 || rate.den <= 0) rate = AVRational{30, 1};
    CopyWriter writer(temporary, width, height, reader.stream()->time_base, rate, for_export ? kExportQuantizer : kEditingQuantizer);

    std::unique_ptr<SwsContext, void (*)(SwsContext*)> scaler(nullptr, sws_freeContext);
    AVPixelFormat scaler_format = AV_PIX_FMT_NONE;
    const int64_t total = reader.estimated_frames();
    int64_t done = 0;
    int64_t first_pts = AV_NOPTS_VALUE;

    while (!cancelled) {
      AVFrame* source = reader.next();
      if (!source) {
        finished = true;
        break;
      }
      if (static_cast<AVPixelFormat>(source->format) != scaler_format) {
        scaler_format = static_cast<AVPixelFormat>(source->format);
        scaler.reset(sws_getContext(source->width, source->height, scaler_format, width, height, AV_PIX_FMT_NV12, SWS_BICUBIC, nullptr, nullptr, nullptr));
        if (!scaler) throw std::runtime_error("This clip's pixel format isn't supported");
        const int* from = sws_getCoefficients(source->height < 720 ? SWS_CS_ITU601 : SWS_CS_ITU709);
        sws_setColorspaceDetails(scaler.get(), from, source->color_range == AVCOL_RANGE_JPEG ? 1 : 0,
                                 sws_getCoefficients(SWS_CS_ITU709), 0, 0, 1 << 16, 1 << 16);
      }
      AVFrame* target = writer.frame();
      sws_scale(scaler.get(), source->data, source->linesize, 0, source->height, target->data, target->linesize);
      if (first_pts == AV_NOPTS_VALUE) first_pts = source->best_effort_timestamp;
      writer.write(source->best_effort_timestamp - first_pts);
      ++done;
      if (on_progress && total > 0 && done % 15 == 0) on_progress(std::min(1.0, static_cast<double>(done) / static_cast<double>(total)));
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

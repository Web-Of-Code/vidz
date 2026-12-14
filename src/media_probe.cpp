#include <QCoreApplication>
#include "media_probe.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/imgutils.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>
}

#include <QImageReader>

#include "engine/alpha_stream.h"

#include <algorithm>
#include <cstring>
#include <memory>

namespace {

constexpr int kThumbnailWidth = 640;
constexpr double kThumbnailSeekSeconds = 1.0;

struct FormatCloser {
  void operator()(AVFormatContext* context) const { avformat_close_input(&context); }
};
struct CodecFreer {
  void operator()(AVCodecContext* context) const { avcodec_free_context(&context); }
};
struct FrameFreer {
  void operator()(AVFrame* frame) const { av_frame_free(&frame); }
};
struct PacketFreer {
  void operator()(AVPacket* packet) const { av_packet_free(&packet); }
};

QImage to_image(const AVFrame* frame, enum AVColorSpace color_space) {
  const int height = std::max(1, frame->height * kThumbnailWidth / frame->width);
  SwsContext* scaler = sws_getContext(frame->width, frame->height, static_cast<AVPixelFormat>(frame->format),
                                      kThumbnailWidth, height, AV_PIX_FMT_BGRA, SWS_BILINEAR, nullptr, nullptr, nullptr);
  if (!scaler) return {};

  // Unlabelled HD video is BT.709 in practice, while swscale assumes BT.601.
  const bool use_601 = color_space == AVCOL_SPC_BT470BG || color_space == AVCOL_SPC_SMPTE170M ||
                       (color_space == AVCOL_SPC_UNSPECIFIED && frame->height < 720);
  const int* coefficients = sws_getCoefficients(use_601 ? SWS_CS_ITU601 : SWS_CS_ITU709);
  const int source_range = frame->color_range == AVCOL_RANGE_JPEG ? 1 : 0;
  sws_setColorspaceDetails(scaler, coefficients, source_range, sws_getCoefficients(SWS_CS_DEFAULT), 1, 0, 1 << 16, 1 << 16);

  QImage image(kThumbnailWidth, height, QImage::Format_ARGB32);
  uint8_t* destination[4] = {image.bits(), nullptr, nullptr, nullptr};
  int destination_stride[4] = {static_cast<int>(image.bytesPerLine()), 0, 0, 0};
  sws_scale(scaler, frame->data, frame->linesize, 0, frame->height, destination, destination_stride);
  sws_freeContext(scaler);
  return image;
}

QImage decode_thumbnail(AVFormatContext* format, int stream_index, const AVCodec* codec) {
  AVStream* stream = format->streams[stream_index];
  std::unique_ptr<AVCodecContext, CodecFreer> decoder(avcodec_alloc_context3(codec));
  if (!decoder || avcodec_parameters_to_context(decoder.get(), stream->codecpar) < 0) return {};
  decoder->thread_count = 0;
  if (avcodec_open2(decoder.get(), codec, nullptr) < 0) return {};

  // Opening frames are often black, so look slightly into the clip.
  const double duration = format->duration > 0 ? static_cast<double>(format->duration) / AV_TIME_BASE : 0;
  if (duration > kThumbnailSeekSeconds * 2) {
    const auto target = static_cast<int64_t>(kThumbnailSeekSeconds / av_q2d(stream->time_base));
    if (av_seek_frame(format, stream_index, target, AVSEEK_FLAG_BACKWARD) < 0) {
      av_seek_frame(format, stream_index, 0, AVSEEK_FLAG_BACKWARD);
    }
  }

  std::unique_ptr<AVPacket, PacketFreer> packet(av_packet_alloc());
  std::unique_ptr<AVFrame, FrameFreer> frame(av_frame_alloc());
  bool input_ended = false;
  while (!input_ended) {
    int result = av_read_frame(format, packet.get());
    if (result < 0) {
      input_ended = true;
      avcodec_send_packet(decoder.get(), nullptr);
    } else {
      const bool is_video = packet->stream_index == stream_index;
      if (is_video) result = avcodec_send_packet(decoder.get(), packet.get());
      av_packet_unref(packet.get());
      if (!is_video) continue;
      if (result < 0 && result != AVERROR(EAGAIN)) continue;
    }
    if (avcodec_receive_frame(decoder.get(), frame.get()) == 0) {
      return to_image(frame.get(), decoder->colorspace);
    }
  }
  return {};
}

// A format built for pictures, and a codec with no notion of motion.
bool format_is_still(const AVFormatContext* format, enum AVCodecID codec) {
  const char* name = format->iformat->name;
  const bool picture_format = std::strstr(name, "image2") != nullptr || std::strstr(name, "_pipe") != nullptr;
  if (!picture_format) return false;
  switch (codec) {
    case AV_CODEC_ID_PNG:
    case AV_CODEC_ID_MJPEG:
    case AV_CODEC_ID_WEBP:
    case AV_CODEC_ID_BMP:
    case AV_CODEC_ID_TIFF:
    case AV_CODEC_ID_TARGA:
      return true;
    default:
      return false;
  }
}

}  // namespace

bool needs_editing_copy(const QString& path) {
  AVFormatContext* raw_format = nullptr;
  if (avformat_open_input(&raw_format, path.toUtf8().constData(), nullptr, nullptr) < 0) return false;
  std::unique_ptr<AVFormatContext, FormatCloser> format(raw_format);
  if (avformat_find_stream_info(format.get(), nullptr) < 0) return false;
  const int index = av_find_best_stream(format.get(), AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
  if (index < 0) return false;
  const AVCodecParameters* parameters = format->streams[index]->codecpar;
  if (format_is_still(format.get(), parameters->codec_id)) return false;
  // Transparent video plays through the software decoder, because a copy would lose the alpha.
  if (alpha_stream::needs_software(format->streams[index])) return false;

  // What Windows hardware decoding covers: 4:2:0 only, at these bit depths.
  int deepest = 0;
  switch (parameters->codec_id) {
    case AV_CODEC_ID_H264:
    case AV_CODEC_ID_MPEG2VIDEO:
    case AV_CODEC_ID_VC1:
    case AV_CODEC_ID_WMV3:
      deepest = 8;
      break;
    case AV_CODEC_ID_HEVC:
    case AV_CODEC_ID_VP9:
    case AV_CODEC_ID_AV1:
      deepest = 10;
      break;
    default:
      return true;
  }
  const AVPixFmtDescriptor* pixels = av_pix_fmt_desc_get(static_cast<AVPixelFormat>(parameters->format));
  if (!pixels) return false;
  const bool is_420 = pixels->log2_chroma_w == 1 && pixels->log2_chroma_h == 1;
  return !is_420 || pixels->comp[0].depth > deepest;
}

bool is_still_image(const QString& path) {
  AVFormatContext* raw_format = nullptr;
  if (avformat_open_input(&raw_format, path.toUtf8().constData(), nullptr, nullptr) < 0) return false;
  std::unique_ptr<AVFormatContext, FormatCloser> format(raw_format);
  if (avformat_find_stream_info(format.get(), nullptr) < 0) return false;
  const int index = av_find_best_stream(format.get(), AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
  return index >= 0 && format_is_still(format.get(), format->streams[index]->codecpar->codec_id);
}

QImage load_still_image(const QString& path) {
  QImageReader reader(path);
  reader.setAutoTransform(true);
  QImage image = reader.read();
  if (!image.isNull()) return image.convertToFormat(QImage::Format_RGBA8888_Premultiplied);

  // Qt can't read every format that FFmpeg can, such as WebP without its plugin.
  AVFormatContext* raw_format = nullptr;
  if (avformat_open_input(&raw_format, path.toUtf8().constData(), nullptr, nullptr) < 0) return {};
  std::unique_ptr<AVFormatContext, FormatCloser> format(raw_format);
  if (avformat_find_stream_info(format.get(), nullptr) < 0) return {};
  const AVCodec* decoder = nullptr;
  const int index = av_find_best_stream(format.get(), AVMEDIA_TYPE_VIDEO, -1, -1, &decoder, 0);
  if (index < 0 || !decoder) return {};
  std::unique_ptr<AVCodecContext, CodecFreer> codec(avcodec_alloc_context3(decoder));
  if (!codec || avcodec_parameters_to_context(codec.get(), format->streams[index]->codecpar) < 0) return {};
  if (avcodec_open2(codec.get(), decoder, nullptr) < 0) return {};
  std::unique_ptr<AVPacket, PacketFreer> packet(av_packet_alloc());
  std::unique_ptr<AVFrame, FrameFreer> frame(av_frame_alloc());
  while (av_read_frame(format.get(), packet.get()) >= 0) {
    const bool wanted = packet->stream_index == index;
    if (wanted) avcodec_send_packet(codec.get(), packet.get());
    av_packet_unref(packet.get());
    if (wanted && avcodec_receive_frame(codec.get(), frame.get()) == 0) break;
  }
  if (frame->width <= 0 && avcodec_send_packet(codec.get(), nullptr) >= 0) avcodec_receive_frame(codec.get(), frame.get());
  if (frame->width <= 0) return {};
  QImage result(frame->width, frame->height, QImage::Format_RGBA8888_Premultiplied);
  SwsContext* scaler = sws_getContext(frame->width, frame->height, static_cast<AVPixelFormat>(frame->format), frame->width, frame->height,
                                      AV_PIX_FMT_RGBA, SWS_POINT, nullptr, nullptr, nullptr);
  if (!scaler) return {};
  uint8_t* destination[4] = {result.bits(), nullptr, nullptr, nullptr};
  int stride[4] = {static_cast<int>(result.bytesPerLine()), 0, 0, 0};
  sws_scale(scaler, frame->data, frame->linesize, 0, frame->height, destination, stride);
  sws_freeContext(scaler);
  return QImage(result.constBits(), result.width(), result.height(), result.bytesPerLine(), QImage::Format_RGBA8888)
      .convertToFormat(QImage::Format_RGBA8888_Premultiplied);
}

MediaInfo probe_media(const QString& path) {
  MediaInfo info;
  AVFormatContext* raw_format = nullptr;
  if (avformat_open_input(&raw_format, path.toUtf8().constData(), nullptr, nullptr) < 0) {
    info.error = QCoreApplication::translate("Vidz", "Not a readable media file");
    return info;
  }
  std::unique_ptr<AVFormatContext, FormatCloser> format(raw_format);
  if (avformat_find_stream_info(format.get(), nullptr) < 0) {
    info.error = QCoreApplication::translate("Vidz", "Could not read this file's streams");
    return info;
  }

  // FFmpeg will happily open plain text as "video" by drawing it as terminal output.
  if (strcmp(format->iformat->name, "tty") == 0) {
    info.error = QCoreApplication::translate("Vidz", "Not a readable media file");
    return info;
  }

  if (format->duration > 0) info.duration_seconds = static_cast<double>(format->duration) / AV_TIME_BASE;
  info.bit_rate = format->bit_rate;

  const AVCodec* audio_codec = nullptr;
  const int audio_index = av_find_best_stream(format.get(), AVMEDIA_TYPE_AUDIO, -1, -1, &audio_codec, 0);
  if (audio_index >= 0) {
    info.has_audio = true;
    info.audio_codec = QString::fromLatin1(avcodec_get_name(format->streams[audio_index]->codecpar->codec_id));
  }

  const AVCodec* video_codec = nullptr;
  const int video_index = av_find_best_stream(format.get(), AVMEDIA_TYPE_VIDEO, -1, -1, &video_codec, 0);
  if (video_index >= 0) {
    AVStream* stream = format->streams[video_index];
    info.has_video = true;
    info.width = stream->codecpar->width;
    info.height = stream->codecpar->height;
    info.frame_rate = av_q2d(stream->avg_frame_rate);
    info.video_codec = QString::fromLatin1(avcodec_get_name(stream->codecpar->codec_id));
    info.is_image = format_is_still(format.get(), stream->codecpar->codec_id);
    info.has_alpha = !info.is_image && alpha_stream::has_alpha(stream);
    if (info.has_alpha) video_codec = alpha_stream::decoder_for(stream);
    if (video_codec) info.thumbnail = decode_thumbnail(format.get(), video_index, video_codec);
  }

  if (!info.has_video && !info.has_audio) info.error = QCoreApplication::translate("Vidz", "No video or audio in this file");
  return info;
}

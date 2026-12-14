#pragma once

// Helpers for video that carries transparency, such as VP9 WebM with alpha or ProRes 4444.
// The GPU's decoders drop the alpha channel, so these streams are decoded in software.

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/dict.h>
#include <libavutil/pixdesc.h>
}

#include <cstdlib>

namespace alpha_stream {

// WebM stores alpha as a second picture beside the first, flagged in the stream's tags.
inline bool webm_alpha_flag(const AVStream* stream) {
  const AVCodecID id = stream->codecpar->codec_id;
  if (id != AV_CODEC_ID_VP8 && id != AV_CODEC_ID_VP9) return false;
  const AVDictionaryEntry* entry = av_dict_get(stream->metadata, "alpha_mode", nullptr, 0);
  return entry && std::atoi(entry->value) == 1;
}

// True when the stream's pictures have an alpha channel.
inline bool has_alpha(const AVStream* stream) {
  const AVPixFmtDescriptor* description = av_pix_fmt_desc_get(static_cast<AVPixelFormat>(stream->codecpar->format));
  if (description && (description->flags & AV_PIX_FMT_FLAG_ALPHA)) return true;
  return webm_alpha_flag(stream);
}

// True for streams that play through the software decoder. Only transparent video does: the
// GPU's decoders drop the alpha channel, and an editing copy would lose it too. Other formats
// the GPU cannot play keep getting an editing copy.
inline bool needs_software(const AVStream* stream) {
  return has_alpha(stream);
}

// The decoder to use. FFmpeg's own VP8 and VP9 decoders ignore the alpha picture, libvpx keeps it.
inline const AVCodec* decoder_for(const AVStream* stream) {
  if (webm_alpha_flag(stream)) {
    const char* name = stream->codecpar->codec_id == AV_CODEC_ID_VP8 ? "libvpx" : "libvpx-vp9";
    if (const AVCodec* codec = avcodec_find_decoder_by_name(name)) return codec;
  }
  return avcodec_find_decoder(stream->codecpar->codec_id);
}

}  // namespace alpha_stream

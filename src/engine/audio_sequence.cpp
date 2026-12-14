#include "engine/audio_sequence.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libswresample/swresample.h>
}

#include <algorithm>
#include <cmath>
#include <string>

#include "engine/time_stretch.h"

namespace {

constexpr int64_t kMixChunk = 1024;
// How far before the wanted point a file is sought, in seconds.
constexpr double kSeekMargin = 0.1;

int64_t to_samples(double seconds) {
  return std::llround(seconds * kAudioSampleRate);
}

}  // namespace

// Decodes one file from a given point. Opened only while its segment is being read.
class AudioSequenceReader::FileReader {
 public:
  FileReader(const std::string& path, double source_seconds) : wanted_seconds_(source_seconds) {
    if (avformat_open_input(&format_, path.c_str(), nullptr, nullptr) < 0) return;
    if (avformat_find_stream_info(format_, nullptr) < 0) return;
    const AVCodec* decoder = nullptr;
    stream_index_ = av_find_best_stream(format_, AVMEDIA_TYPE_AUDIO, -1, -1, &decoder, 0);
    if (stream_index_ < 0 || !decoder) return;
    AVStream* stream = format_->streams[stream_index_];
    time_base_ = av_q2d(stream->time_base);

    // Video and audio share a timeline that begins at the video's first frame.
    const int video_index = av_find_best_stream(format_, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (video_index >= 0 && format_->streams[video_index]->start_time != AV_NOPTS_VALUE) {
      AVStream* video = format_->streams[video_index];
      first_pts_ = av_rescale_q(video->start_time, video->time_base, stream->time_base);
    } else if (stream->start_time != AV_NOPTS_VALUE) {
      first_pts_ = stream->start_time;
    }

    codec_ = avcodec_alloc_context3(decoder);
    avcodec_parameters_to_context(codec_, stream->codecpar);
    if (avcodec_open2(codec_, decoder, nullptr) < 0) return;
    AVChannelLayout output = AV_CHANNEL_LAYOUT_STEREO;
    if (swr_alloc_set_opts2(&resampler_, &output, AV_SAMPLE_FMT_FLT, kAudioSampleRate, &codec_->ch_layout, codec_->sample_fmt,
                            codec_->sample_rate, 0, nullptr) < 0) {
      return;
    }
    // By default, mono becomes stereo 3 dB quieter. A mono clip should sound as loud
    // here as it does anywhere else.
    if (codec_->ch_layout.nb_channels == 1) {
      const double mono_to_stereo[2] = {1.0, 1.0};
      swr_set_matrix(resampler_, mono_to_stereo, 1);
    }
    if (swr_init(resampler_) < 0) return;
    // The decoder drops its first frame's worth of samples as encoder start padding,
    // even when a seek skipped the padding packet. Seeking a little early makes that drop
    // fall before the wanted point, and convert() trims up to it exactly.
    av_seek_frame(format_, stream_index_, first_pts_ + std::llround((source_seconds - kSeekMargin) / time_base_), AVSEEK_FLAG_BACKWARD);
    packet_ = av_packet_alloc();
    frame_ = av_frame_alloc();
    ready_ = true;
  }

  ~FileReader() {
    av_frame_free(&frame_);
    av_packet_free(&packet_);
    swr_free(&resampler_);
    avcodec_free_context(&codec_);
    avformat_close_input(&format_);
  }

  bool ready() const { return ready_; }
  // The file's length in seconds, or 0 if it is not known.
  double duration() const {
    return format_ && format_->duration > 0 ? static_cast<double>(format_->duration) / AV_TIME_BASE : 0;
  }

  // Decodes the next batch of samples. Returns false at the end of the file.
  bool read(std::vector<float>& output) {
    output.clear();
    if (!ready_) return false;
    for (;;) {
      if (avcodec_receive_frame(codec_, frame_) == 0) {
        convert(output);
        av_frame_unref(frame_);
        if (!output.empty()) return true;
        continue;
      }
      if (input_ended_) return false;
      const int result = av_read_frame(format_, packet_);
      if (result < 0) {
        input_ended_ = true;
        avcodec_send_packet(codec_, nullptr);
      } else {
        if (packet_->stream_index == stream_index_) avcodec_send_packet(codec_, packet_);
        av_packet_unref(packet_);
      }
    }
  }

 private:
  void convert(std::vector<float>& output) {
    const int capacity = swr_get_out_samples(resampler_, frame_->nb_samples);
    output.resize(static_cast<size_t>(capacity) * kAudioChannels);
    auto* destination = reinterpret_cast<uint8_t*>(output.data());
    const int produced = swr_convert(resampler_, &destination, capacity, frame_->extended_data, frame_->nb_samples);
    output.resize(static_cast<size_t>(std::max(produced, 0)) * kAudioChannels);

    // A seek lands before the wanted point, so trim up to the exact sample.
    if (frame_->best_effort_timestamp != AV_NOPTS_VALUE && !output.empty()) {
      const double seconds = static_cast<double>(frame_->best_effort_timestamp - first_pts_) * time_base_;
      // If the first sound still starts after the wanted point, silence fills the gap, so
      // everything after it stays at the right time.
      if (!started_ && seconds > wanted_seconds_) {
        const auto gap = static_cast<size_t>(std::llround(std::min(seconds - wanted_seconds_, 1.0) * kAudioSampleRate));
        output.insert(output.begin(), gap * kAudioChannels, 0.0f);
      }
      started_ = true;
      if (seconds < wanted_seconds_) {
        const auto skip = std::min<size_t>(static_cast<size_t>(std::llround((wanted_seconds_ - seconds) * kAudioSampleRate)),
                                           output.size() / kAudioChannels);
        output.erase(output.begin(), output.begin() + static_cast<std::ptrdiff_t>(skip * kAudioChannels));
      }
    }
  }

  AVFormatContext* format_ = nullptr;
  AVCodecContext* codec_ = nullptr;
  SwrContext* resampler_ = nullptr;
  AVPacket* packet_ = nullptr;
  AVFrame* frame_ = nullptr;
  int stream_index_ = -1;
  double time_base_ = 0;
  int64_t first_pts_ = 0;
  double wanted_seconds_ = 0;
  bool input_ended_ = false;
  bool ready_ = false;
  bool started_ = false;  // True once the first samples have been placed.
};

bool AudioSequenceReader::read_mono(const std::string& path, const std::function<bool(const float*, size_t, double)>& on_samples) {
  FileReader file(path, 0);
  if (!file.ready()) return false;
  const double total = file.duration() * kAudioSampleRate;
  std::vector<float> stereo;
  std::vector<float> mono;
  double done = 0;
  while (file.read(stereo)) {
    mono.resize(stereo.size() / kAudioChannels);
    for (size_t i = 0; i < mono.size(); ++i) mono[i] = 0.5f * (stereo[i * kAudioChannels] + stereo[i * kAudioChannels + 1]);
    done += static_cast<double>(mono.size());
    if (!on_samples(mono.data(), mono.size(), total > 0 ? std::min(1.0, done / total) : 0)) return false;
  }
  return true;
}

// One clip being mixed. Its file is open only while the clip is sounding.
struct AudioSequenceReader::Source {
  timeline::AudioClip clip;
  int64_t begin = 0;
  int64_t end = 0;
  std::unique_ptr<FileReader> file;
  // The blended second file and its samples read ahead of the main file's.
  std::unique_ptr<FileReader> blend;
  std::vector<float> blend_buffered;
  bool blend_ended = false;
  // Changes the speed, keeping the pitch, for a clip that doesn't play at its own speed.
  std::unique_ptr<TimeStretcher> stretcher;
  std::vector<float> buffered;
  size_t buffered_start = 0;
  bool file_ended = false;

  float gain_at(int64_t sample) const {
    double gain = clip.volume;
    const double from_start = static_cast<double>(sample - begin) / kAudioSampleRate;
    const double to_end = static_cast<double>(end - sample) / kAudioSampleRate;
    if (clip.fade_in > 0 && from_start < clip.fade_in) gain *= from_start / clip.fade_in;
    if (clip.fade_out > 0 && to_end < clip.fade_out) gain *= to_end / clip.fade_out;
    return static_cast<float>(gain);
  }

  // The next decoded samples of the main file, scaled by its mix, with the blend file mixed
  // in sample for sample. The blend file reads silence once it runs out.
  bool read_input(std::vector<float>& scratch) {
    if (!file->read(scratch)) return false;
    const auto mix = static_cast<float>(clip.mix);
    if (!blend) {
      if (mix != 1.0f) for (float& sample : scratch) sample *= mix;
      return true;
    }
    std::vector<float> more;
    while (blend_buffered.size() < scratch.size() && !blend_ended) {
      if (blend->read(more)) blend_buffered.insert(blend_buffered.end(), more.begin(), more.end());
      else blend_ended = true;
    }
    const auto blend_mix = static_cast<float>(clip.blend_mix);
    const size_t shared = std::min(scratch.size(), blend_buffered.size());
    for (size_t i = 0; i < scratch.size(); ++i) scratch[i] = scratch[i] * mix + (i < shared ? blend_buffered[i] * blend_mix : 0.0f);
    blend_buffered.erase(blend_buffered.begin(), blend_buffered.begin() + static_cast<std::ptrdiff_t>(shared));
    return true;
  }

  // Returns how many frames are ready, up to the number wanted.
  size_t fill(size_t wanted, std::vector<float>& scratch) {
    size_t ready = (buffered.size() - buffered_start) / kAudioChannels;
    if (stretcher) {
      if (ready < wanted) {
        buffered.erase(buffered.begin(), buffered.begin() + static_cast<std::ptrdiff_t>(buffered_start));
        buffered_start = 0;
      }
      while (ready < wanted) {
        if (stretcher->needs_input()) {
          if (!file_ended && read_input(scratch)) {
            stretcher->push(scratch.data(), scratch.size() / kAudioChannels);
          } else {
            file_ended = true;
            stretcher->finish();
          }
          continue;
        }
        buffered.resize((ready + (wanted - ready)) * kAudioChannels);
        ready += stretcher->pull(buffered.data() + ready * kAudioChannels, wanted - ready);
        buffered.resize(ready * kAudioChannels);
      }
      return std::min(ready, wanted);
    }
    while (ready < wanted && !file_ended) {
      if (read_input(scratch)) {
        buffered.erase(buffered.begin(), buffered.begin() + static_cast<std::ptrdiff_t>(buffered_start));
        buffered_start = 0;
        buffered.insert(buffered.end(), scratch.begin(), scratch.end());
        ready = buffered.size() / kAudioChannels;
      } else {
        file_ended = true;
      }
    }
    return std::min(ready, wanted);
  }
};

AudioSequenceReader::AudioSequenceReader(std::vector<timeline::AudioClip> clips, double seconds) : cursor_(to_samples(seconds)) {
  for (timeline::AudioClip& clip : clips) {
    auto source = std::make_unique<Source>();
    source->begin = to_samples(clip.start);
    source->end = to_samples(clip.start + clip.duration);
    source->clip = std::move(clip);
    end_ = std::max(end_, source->end);
    if (source->end > cursor_) sources_.push_back(std::move(source));
  }
}

AudioSequenceReader::~AudioSequenceReader() = default;

bool AudioSequenceReader::read(std::vector<float>& output) {
  if (cursor_ >= end_) {
    output.clear();
    return false;
  }
  const int64_t count = std::min(end_ - cursor_, kMixChunk);
  const int64_t chunk_end = cursor_ + count;
  output.assign(static_cast<size_t>(count) * kAudioChannels, 0.0f);
  std::vector<float> scratch;

  for (auto source = sources_.begin(); source != sources_.end();) {
    Source& active = **source;
    if (active.begin >= chunk_end) {
      ++source;
      continue;
    }
    const int64_t from = std::max(active.begin, cursor_);
    const int64_t to = std::min(active.end, chunk_end);
    if (!active.file) {
      const double into_clip = static_cast<double>(from - active.begin) / kAudioSampleRate;
      const timeline::SpeedCurve& speed = active.clip.speed;
      const double source_seconds = active.clip.source_in + speed.source_seconds(0, into_clip);
      active.file = std::make_unique<FileReader>(active.clip.path, source_seconds);
      if (!active.clip.blend_path.empty()) active.blend = std::make_unique<FileReader>(active.clip.blend_path, source_seconds);
      if (!speed.is_normal()) {
        active.stretcher = std::make_unique<TimeStretcher>([speed, into_clip](int64_t output_frame) {
          const double seconds = into_clip + static_cast<double>(output_frame) / kAudioSampleRate;
          return speed.source_seconds(into_clip, seconds) * kAudioSampleRate;
        });
      }
    }
    const size_t ready = active.fill(static_cast<size_t>(to - from), scratch);
    const float* samples = active.buffered.data() + active.buffered_start;
    for (size_t i = 0; i < ready; ++i) {
      const float gain = active.gain_at(from + static_cast<int64_t>(i));
      const auto position = static_cast<size_t>(from - cursor_ + static_cast<int64_t>(i)) * kAudioChannels;
      output[position] += samples[i * kAudioChannels] * gain;
      output[position + 1] += samples[i * kAudioChannels + 1] * gain;
    }
    active.buffered_start += ready * kAudioChannels;

    if (active.end <= chunk_end) source = sources_.erase(source);
    else ++source;
  }

  // Loud clips added together can exceed full scale, and must not wrap around.
  for (float& sample : output) sample = std::clamp(sample, -1.0f, 1.0f);
  cursor_ = chunk_end;
  return true;
}

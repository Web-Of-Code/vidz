#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <memory>
#include <vector>

#include "timeline/project.h"

constexpr int kAudioSampleRate = 48000;
constexpr int kAudioChannels = 2;

// Mixes every clip's sound into one continuous run of 48 kHz stereo float samples,
// for both playback and export. Positions are counted in samples from the timeline's
// start, so rounding at one cut can't accumulate into the next.
class AudioSequenceReader {
 public:
  AudioSequenceReader(std::vector<timeline::AudioClip> clips, double seconds);
  ~AudioSequenceReader();

  // Fills output with the next interleaved samples. Returns false at the end.
  bool read(std::vector<float>& output);

  // Decodes a file's whole sound as 48 kHz mono through the same path as playback, so
  // times found in it match what is heard. on_samples gets each batch and the fraction
  // done, and returns false to stop. Returns false if the file has no readable sound or
  // was stopped.
  static bool read_mono(const std::string& path, const std::function<bool(const float* samples, size_t count, double done)>& on_samples);

 private:
  class FileReader;
  struct Source;

  std::vector<std::unique_ptr<Source>> sources_;
  int64_t cursor_ = 0;
  int64_t end_ = 0;
};

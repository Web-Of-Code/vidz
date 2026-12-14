#pragma once

#include <array>
#include <memory>
#include <vector>

#include "engine/audio_sequence.h"

// Plays a whole sequence as one continuous WASAPI stream, so there is no gap at a
// cut. While it runs, its device clock is the master clock, so the picture follows
// what is actually coming out of the speakers.
class AudioOutput {
 public:
  AudioOutput();
  ~AudioOutput();
  AudioOutput(const AudioOutput&) = delete;
  AudioOutput& operator=(const AudioOutput&) = delete;

  bool available() const;
  void start(std::vector<timeline::AudioClip> clips, double seconds);
  void stop();

  // The timeline time now being heard, or NaN once stopped or out of audio.
  double clock() const;

  // The highest absolute sample per channel sent to the device since the last call.
  std::array<float, 2> take_peaks();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

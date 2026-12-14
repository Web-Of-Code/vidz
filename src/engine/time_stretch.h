#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

// Changes how fast stereo sound plays without changing its pitch, by WSOLA (waveform
// similarity overlap-add): 2048-frame Hann windows laid every 1024 output frames, each
// taken from near where the speed says the source should be, nudged by up to 512 frames
// to the spot that best continues the previous window. Speed can change from one window
// to the next, which is how ramps keep their sound in step with the picture.
class TimeStretcher {
 public:
  static constexpr int kWindow = 2048;
  static constexpr int kHop = kWindow / 2;
  static constexpr int kSearch = 512;

  // input_position(output_frame) is the input frame, counted from the first frame
  // pushed, that should be heard at that output frame. It must never go backwards.
  explicit TimeStretcher(std::function<double(int64_t)> input_position);

  // Adds interleaved stereo input.
  void push(const float* interleaved, size_t frames);
  // There is no more input. Anything after it is treated as silence.
  void finish();
  // True when no more output can be made until more input is pushed.
  bool needs_input() const;
  // Writes up to frames interleaved stereo frames. Returns how many were written, which
  // is fewer only when more input is needed.
  size_t pull(float* interleaved, size_t frames);

 private:
  // Places the next window if its input is available. Returns false if it needs more.
  bool make_window();
  float input_at(int64_t frame, int channel) const;
  int64_t best_start(int64_t ideal, int64_t natural) const;

  std::function<double(int64_t)> input_position_;
  std::vector<float> input_;     // Interleaved, starting at input frame input_base_.
  int64_t input_base_ = 0;
  bool finished_ = false;
  std::vector<float> window_;    // Hann weights.
  std::vector<float> overlap_;   // kWindow frames being summed, interleaved.
  std::vector<float> ready_;     // Finished output not yet pulled, interleaved.
  size_t ready_start_ = 0;
  int64_t windows_ = 0;          // Windows placed so far.
  int64_t previous_start_ = 0;   // Input frame where the last window began.
};

#pragma once

#include <array>
#include <cstddef>
#include <deque>
#include <utility>
#include <vector>

// Measures programme loudness the way ITU-R BS.1770-4 and EBU R128 do, for 48 kHz
// interleaved stereo float samples: K-weighting, 400 ms blocks every 100 ms, an
// absolute gate at -70 LUFS and a relative gate 10 LU below the ungated level.
// The true peak is found by 4x oversampling, as in BS.1770 Annex 2.
class LoudnessMeter {
 public:
  LoudnessMeter();

  void add(const float* interleaved, size_t frames);

  // Integrated loudness in LUFS. Below -70 (or nothing added) counts as silence: -inf.
  double integrated() const;
  // The highest oversampled peak in dBTP, or -inf for silence.
  double true_peak() const;

 private:
  struct Biquad {
    double b0, b1, b2, a1, a2;
    double z1 = 0, z2 = 0;
    double run(double x);
  };
  static constexpr size_t kTaps = 12;  // Per phase, so 48 in all.
  static constexpr size_t kPhases = 4;

  std::array<std::array<Biquad, 2>, 2> filters_;  // [channel][stage]
  std::array<std::array<float, kTaps * 2>, 2> history_{};
  size_t history_pos_ = 0;
  std::array<std::array<double, kTaps>, kPhases> fir_{};
  double sub_block_energy_ = 0;
  size_t sub_block_frames_ = 0;
  std::vector<double> sub_blocks_;  // Mean square sum over channels, per 100 ms.
  double peak_ = 0;
};

// The gain in dB that brings a programme to target loudness, boosting by at most
// max_boost and asking the limiter for at most max_limiting dB of peak reduction
// below the ceiling. Silence gets 0.
double loudness_gain_db(double integrated, double true_peak, double target = -14, double ceiling = -1,
                        double max_boost = 20, double max_limiting = 6);

// A look-ahead peak limiter for 48 kHz interleaved stereo. Both channels share one
// gain, which ramps down over the look-ahead so no sample goes over the ceiling,
// then recovers smoothly. Output is delayed by latency() frames.
class PeakLimiter {
 public:
  explicit PeakLimiter(double ceiling_db);

  // Limits in place. Each output frame is the input from latency() frames earlier.
  void process(float* interleaved, size_t frames);
  size_t latency() const { return kLookahead - 1; }

 private:
  static constexpr size_t kLookahead = 240;  // 5 ms.

  double ceiling_;
  double release_;
  std::deque<std::pair<size_t, double>> window_;  // (frame, wanted gain), rising.
  std::vector<double> held_;                      // Ring of the last kLookahead held gains.
  double held_sum_ = 0;
  double last_held_ = 1;
  std::vector<float> delay_;                      // Ring of the last kLookahead frames.
  size_t frame_ = 0;
};

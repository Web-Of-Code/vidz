#pragma once

#include <cstddef>
#include <vector>

// What beat detection found in a stretch of sound.
struct BeatAnalysis {
  double tempo = 0;           // Beats per minute, or 0 if no steady beat was found.
  std::vector<double> beats;  // Seconds from the start of the sound, in order.
};

// Finds the beat in mono sound, fed in batches of any size so that a long file never has
// to be held in memory. It works in three steps:
// 1. Onset strength: how sharply the spectrum grows, 100 times a second.
// 2. Tempo: the period at which onset strength repeats best (autocorrelation), between
//    50 and 220 beats per minute, leaning towards 120.
// 3. Beats: the run of onsets, roughly one period apart, that scores best overall
//    (dynamic programming, after Ellis 2007). Each beat is then moved onto the sharpest
//    rise in loudness within 30 ms, measured in 1 ms steps, so cuts land on the hit.
// Beats in silence before the sound starts or after it ends are left out.
class BeatDetector {
 public:
  explicit BeatDetector(int sample_rate);

  void add(const float* mono, size_t frames);
  BeatAnalysis finish() const;

 private:
  void analyse_frame();

  int sample_rate_;
  size_t window_;  // FFT size, a power of two near 21 ms.
  size_t hop_;     // Samples between onset frames: 10 ms.
  size_t block_;   // Samples per fine energy block: 1 ms.
  std::vector<float> history_;  // The last window_ samples, oldest first.
  size_t since_frame_ = 0;
  std::vector<double> hann_;
  std::vector<double> previous_spectrum_;
  std::vector<double> flux_;         // Onset strength per frame.
  std::vector<double> frame_level_;  // Mean square per frame, to find silence.
  std::vector<float> fine_energy_;   // Energy per 1 ms block.
  double block_sum_ = 0;
  size_t block_fill_ = 0;
  size_t frames_seen_ = 0;
};

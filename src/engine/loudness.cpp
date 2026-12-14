#include "engine/loudness.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr size_t kSubBlockFrames = 4800;  // 100 ms at 48 kHz.
constexpr size_t kBlockSubBlocks = 4;      // 400 ms.
constexpr double kAbsoluteGate = -70;
constexpr double kRelativeGate = -10;

double to_lufs(double mean_square) { return -0.691 + 10 * std::log10(mean_square); }

}  // namespace

double LoudnessMeter::Biquad::run(double x) {
  const double y = b0 * x + z1;
  z1 = b1 * x - a1 * y + z2;
  z2 = b2 * x - a2 * y;
  return y;
}

LoudnessMeter::LoudnessMeter() {
  // BS.1770-4 K-weighting at 48 kHz: a high shelf for the head, then a high pass.
  const Biquad shelf{1.53512485958697, -2.69169618940638, 1.19839281085285, -1.69065929318241, 0.73248077421585};
  const Biquad high_pass{1.0, -2.0, 1.0, -1.99004745483398, 0.99007225036621};
  for (auto& channel : filters_) channel = {shelf, high_pass};

  // A Hann-windowed sinc interpolator, split into four phases of twelve taps.
  constexpr size_t total = kTaps * kPhases;
  for (size_t n = 0; n < total; ++n) {
    const double t = (static_cast<double>(n) - (total - 1) / 2.0) / kPhases;
    const double sinc = std::abs(t) < 1e-9 ? 1.0 : std::sin(kPi * t) / (kPi * t);
    const double window = 0.5 - 0.5 * std::cos(2 * kPi * (static_cast<double>(n) + 0.5) / total);
    fir_[n % kPhases][n / kPhases] = sinc * window;
  }
  for (auto& phase : fir_) {
    double sum = 0;
    for (double tap : phase) sum += tap;
    for (double& tap : phase) tap /= sum;
  }
}

void LoudnessMeter::add(const float* interleaved, size_t frames) {
  for (size_t i = 0; i < frames; ++i) {
    for (size_t c = 0; c < 2; ++c) {
      const double x = interleaved[i * 2 + c];
      const double k = filters_[c][1].run(filters_[c][0].run(x));
      sub_block_energy_ += k * k;
      // Stored twice, so the newest kTaps samples are always one unbroken run.
      history_[c][history_pos_] = static_cast<float>(x);
      history_[c][history_pos_ + kTaps] = static_cast<float>(x);
    }
    for (size_t c = 0; c < 2; ++c) {
      const float* newest = &history_[c][history_pos_ + kTaps];
      for (const auto& phase : fir_) {
        double y = 0;
        for (size_t t = 0; t < kTaps; ++t) y += phase[t] * newest[-static_cast<std::ptrdiff_t>(t)];
        peak_ = std::max(peak_, std::abs(y));
      }
      peak_ = std::max(peak_, std::abs(static_cast<double>(interleaved[i * 2 + c])));
    }
    history_pos_ = (history_pos_ + 1) % kTaps;
    if (++sub_block_frames_ == kSubBlockFrames) {
      sub_blocks_.push_back(sub_block_energy_ / kSubBlockFrames);
      sub_block_energy_ = 0;
      sub_block_frames_ = 0;
    }
  }
}

double LoudnessMeter::integrated() const {
  constexpr double silence = -std::numeric_limits<double>::infinity();
  if (sub_blocks_.size() < kBlockSubBlocks) return silence;
  std::vector<double> blocks;
  for (size_t i = 0; i + kBlockSubBlocks <= sub_blocks_.size(); ++i) {
    double sum = 0;
    for (size_t j = 0; j < kBlockSubBlocks; ++j) sum += sub_blocks_[i + j];
    const double mean = sum / kBlockSubBlocks;
    if (mean > 0 && to_lufs(mean) > kAbsoluteGate) blocks.push_back(mean);
  }
  if (blocks.empty()) return silence;
  double ungated = 0;
  for (double block : blocks) ungated += block;
  const double threshold = to_lufs(ungated / blocks.size()) + kRelativeGate;
  double sum = 0;
  size_t count = 0;
  for (double block : blocks) {
    if (to_lufs(block) > threshold) {
      sum += block;
      ++count;
    }
  }
  return count ? to_lufs(sum / count) : silence;
}

double LoudnessMeter::true_peak() const {
  return peak_ > 0 ? 20 * std::log10(peak_) : -std::numeric_limits<double>::infinity();
}

double loudness_gain_db(double integrated, double true_peak, double target, double ceiling, double max_boost,
                        double max_limiting) {
  if (!std::isfinite(integrated) || integrated <= kAbsoluteGate) return 0;
  double gain = std::min(target - integrated, max_boost);
  if (std::isfinite(true_peak)) gain = std::min(gain, ceiling + max_limiting - true_peak);
  return gain;
}

PeakLimiter::PeakLimiter(double ceiling_db)
    : ceiling_(std::pow(10.0, ceiling_db / 20)),
      // Recovers about 63% of the way back in 100 ms.
      release_(1 - std::exp(-1.0 / (0.1 * 48000))),
      held_(kLookahead, 1.0),
      held_sum_(static_cast<double>(kLookahead)),
      delay_(kLookahead * 2, 0.0f) {}

void PeakLimiter::process(float* interleaved, size_t frames) {
  for (size_t i = 0; i < frames; ++i) {
    float& left = interleaved[i * 2];
    float& right = interleaved[i * 2 + 1];
    const double peak = std::max(std::abs(left), std::abs(right));
    const double wanted = peak > ceiling_ ? ceiling_ / peak : 1.0;

    // The lowest wanted gain over the look-ahead window.
    while (!window_.empty() && window_.back().second >= wanted) window_.pop_back();
    window_.emplace_back(frame_, wanted);
    while (window_.front().first + kLookahead <= frame_) window_.pop_front();
    const double lowest = window_.front().second;
    // Down at once, up slowly.
    const double held = lowest < last_held_ ? lowest : last_held_ + (lowest - last_held_) * release_;
    last_held_ = held;

    // Averaging the held gain over the window ramps it down in time for each peak.
    const size_t slot = frame_ % kLookahead;
    held_sum_ += held - held_[slot];
    held_[slot] = held;
    const double gain = held_sum_ / kLookahead;

    // Delay the audio so the gain lines up with the peak that asked for it.
    const size_t write = slot * 2;
    const size_t read = ((frame_ + 1) % kLookahead) * 2;
    delay_[write] = left;
    delay_[write + 1] = right;
    left = static_cast<float>(delay_[read] * gain);
    right = static_cast<float>(delay_[read + 1] * gain);
    ++frame_;
  }
}

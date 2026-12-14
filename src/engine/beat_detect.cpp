#include "engine/beat_detect.h"

#include <algorithm>
#include <cmath>
#include <complex>
#include <numbers>

namespace {

constexpr double kFrameRate = 100;  // Onset frames per second.
constexpr double kMinTempo = 50;
constexpr double kMaxTempo = 220;
constexpr double kPreferredTempo = 120;
// How strongly a beat is kept one period from the last: the cost of being 10% off is
// about one standard deviation of onset strength.
constexpr double kTightness = 100;
// Mean square below this (-60 dBFS) counts as silence.
constexpr double kSilence = 1e-6;
constexpr double kRefineSeconds = 0.03;
constexpr int kRiseBlocks = 10;  // Fine blocks on each side when looking for a hit.
constexpr double kMinRiseDb = 6;

// In-place radix-2 FFT. The size must be a power of two.
void fft(std::vector<std::complex<double>>& data) {
  const size_t n = data.size();
  for (size_t i = 1, j = 0; i < n; ++i) {
    size_t bit = n >> 1;
    for (; j & bit; bit >>= 1) j ^= bit;
    j ^= bit;
    if (i < j) std::swap(data[i], data[j]);
  }
  for (size_t length = 2; length <= n; length <<= 1) {
    const double angle = -2 * std::numbers::pi / static_cast<double>(length);
    const std::complex<double> step(std::cos(angle), std::sin(angle));
    for (size_t i = 0; i < n; i += length) {
      std::complex<double> w(1, 0);
      for (size_t k = 0; k < length / 2; ++k) {
        const std::complex<double> even = data[i + k];
        const std::complex<double> odd = data[i + k + length / 2] * w;
        data[i + k] = even + odd;
        data[i + k + length / 2] = even - odd;
        w *= step;
      }
    }
  }
}

}  // namespace

BeatDetector::BeatDetector(int sample_rate) : sample_rate_(std::max(sample_rate, 1000)) {
  window_ = 1;
  while (static_cast<double>(window_ * 2) <= 0.0213 * sample_rate_ * 1.5) window_ *= 2;
  hop_ = static_cast<size_t>(std::lround(sample_rate_ / kFrameRate));
  block_ = static_cast<size_t>(std::max(1L, std::lround(sample_rate_ / 1000.0)));
  history_.assign(window_, 0.0f);
  hann_.resize(window_);
  for (size_t i = 0; i < window_; ++i) hann_[i] = 0.5 - 0.5 * std::cos(2 * std::numbers::pi * static_cast<double>(i) / static_cast<double>(window_));
  previous_spectrum_.assign(window_ / 2, 0.0);
}

void BeatDetector::add(const float* mono, size_t frames) {
  for (size_t i = 0; i < frames; ++i) {
    const float sample = std::isfinite(mono[i]) ? mono[i] : 0.0f;
    // The history is shifted a hop at a time, not a sample at a time.
    history_[window_ - hop_ + since_frame_] = sample;
    block_sum_ += static_cast<double>(sample) * sample;
    if (++block_fill_ == block_) {
      fine_energy_.push_back(static_cast<float>(block_sum_));
      block_sum_ = 0;
      block_fill_ = 0;
    }
    ++frames_seen_;
    if (++since_frame_ == hop_) {
      analyse_frame();
      since_frame_ = 0;
      std::copy(history_.begin() + static_cast<std::ptrdiff_t>(hop_), history_.end(), history_.begin());
    }
  }
}

void BeatDetector::analyse_frame() {
  std::vector<std::complex<double>> spectrum(window_);
  double level = 0;
  for (size_t i = 0; i < window_; ++i) {
    spectrum[i] = history_[i] * hann_[i];
    level += static_cast<double>(history_[i]) * history_[i];
  }
  fft(spectrum);
  // Log magnitude, so a quiet hit counts as well as a loud one; the scale makes a full
  // scale sine about 25 before the log.
  const double scale = 100.0 / static_cast<double>(window_);
  double flux = 0;
  for (size_t k = 1; k < window_ / 2; ++k) {
    const double magnitude = std::log1p(std::abs(spectrum[k]) * scale);
    flux += std::max(0.0, magnitude - previous_spectrum_[k]);
    previous_spectrum_[k] = magnitude;
  }
  flux_.push_back(flux);
  frame_level_.push_back(level / static_cast<double>(window_));
}

BeatAnalysis BeatDetector::finish() const {
  BeatAnalysis result;
  const size_t n = flux_.size();
  const auto max_lag = static_cast<size_t>(std::floor(60 * kFrameRate / kMinTempo));
  const auto min_lag = static_cast<size_t>(std::ceil(60 * kFrameRate / kMaxTempo));
  if (n < max_lag * 3) return result;

  // Onset frame k is centred here, in seconds.
  const double hop_seconds = static_cast<double>(hop_) / sample_rate_;
  const double centre_offset = (static_cast<double>(hop_) - static_cast<double>(window_) / 2) / sample_rate_;
  const auto frame_time = [&](double k) { return k * hop_seconds + centre_offset; };

  // Remove the slow trend (a second either side) and keep the rises, in standard deviations.
  std::vector<double> prefix(n + 1, 0);
  for (size_t i = 0; i < n; ++i) prefix[i + 1] = prefix[i] + flux_[i];
  std::vector<double> onset(n);
  const size_t half = static_cast<size_t>(kFrameRate);
  for (size_t i = 0; i < n; ++i) {
    const size_t from = i > half ? i - half : 0;
    const size_t to = std::min(n, i + half + 1);
    onset[i] = std::max(0.0, flux_[i] - (prefix[to] - prefix[from]) / static_cast<double>(to - from));
  }
  double mean = 0;
  for (const double value : onset) mean += value;
  mean /= static_cast<double>(n);
  double variance = 0;
  for (const double value : onset) variance += (value - mean) * (value - mean);
  const double deviation = std::sqrt(variance / static_cast<double>(n));
  if (deviation <= 0) return result;
  for (double& value : onset) value /= deviation;

  // Tempo: the autocorrelation peak, weighted towards 120 beats per minute (one octave
  // either side halves the weight about twice over).
  std::vector<double> correlation(max_lag + 2, 0);
  for (size_t lag = min_lag - 1; lag <= max_lag + 1; ++lag) {
    double sum = 0;
    for (size_t i = 0; i + lag < n; ++i) sum += onset[i] * onset[i + lag];
    correlation[lag] = sum / static_cast<double>(n - lag);
  }
  size_t best_lag = 0;
  double best_score = 0;
  for (size_t lag = min_lag; lag <= max_lag; ++lag) {
    const double octaves = std::log2(60 * kFrameRate / static_cast<double>(lag) / kPreferredTempo);
    const double score = correlation[lag] * std::exp(-0.5 * octaves * octaves);
    if (score > best_score) {
      best_score = score;
      best_lag = lag;
    }
  }
  if (best_lag == 0) return result;
  double period = static_cast<double>(best_lag);
  {
    const double a = correlation[best_lag - 1], b = correlation[best_lag], c = correlation[best_lag + 1];
    const double curve = a - 2 * b + c;
    if (curve < 0) period += std::clamp(0.5 * (a - c) / curve, -0.5, 0.5);
  }

  // Smooth the onsets slightly, as a beat's position is only known to a fraction of a period.
  std::vector<double> local(n, 0);
  {
    const double sigma = std::max(1.0, period / 32);
    const int reach = static_cast<int>(std::ceil(sigma * 3));
    for (size_t i = 0; i < n; ++i) {
      double sum = 0;
      for (int d = -reach; d <= reach; ++d) {
        const auto j = static_cast<std::ptrdiff_t>(i) + d;
        if (j < 0 || j >= static_cast<std::ptrdiff_t>(n)) continue;
        sum += onset[static_cast<size_t>(j)] * std::exp(-0.5 * d * d / (sigma * sigma));
      }
      local[i] = sum;
    }
  }

  // Beats: each frame's best total score, coming from a beat between half and two
  // periods earlier, with a cost for straying from one period.
  std::vector<double> score(n);
  std::vector<std::ptrdiff_t> back(n, -1);
  const auto nearest = static_cast<std::ptrdiff_t>(std::lround(period / 2));
  const auto farthest = static_cast<std::ptrdiff_t>(std::lround(period * 2));
  for (std::ptrdiff_t i = 0; i < static_cast<std::ptrdiff_t>(n); ++i) {
    double best = -1e300;
    std::ptrdiff_t from = -1;
    for (std::ptrdiff_t j = i - farthest; j <= i - nearest; ++j) {
      if (j < 0) continue;
      const double stray = std::log(static_cast<double>(i - j) / period);
      const double value = score[static_cast<size_t>(j)] - kTightness * stray * stray;
      if (value > best) {
        best = value;
        from = j;
      }
    }
    score[static_cast<size_t>(i)] = local[static_cast<size_t>(i)] + (from >= 0 ? std::max(best, 0.0) : 0.0);
    back[static_cast<size_t>(i)] = from >= 0 && best > 0 ? from : -1;
  }
  std::ptrdiff_t last = static_cast<std::ptrdiff_t>(n) - 1;
  for (std::ptrdiff_t i = static_cast<std::ptrdiff_t>(n) - 1; i >= std::max<std::ptrdiff_t>(0, static_cast<std::ptrdiff_t>(n) - static_cast<std::ptrdiff_t>(std::lround(period))); --i) {
    if (score[static_cast<size_t>(i)] > score[static_cast<size_t>(last)]) last = i;
  }
  std::vector<std::ptrdiff_t> frames;
  for (std::ptrdiff_t i = last; i >= 0; i = back[static_cast<size_t>(i)]) frames.push_back(i);
  std::reverse(frames.begin(), frames.end());

  // Leave out beats in silence before the sound starts and after it ends.
  size_t first_sound = n, last_sound = 0;
  for (size_t i = 0; i < n; ++i) {
    if (frame_level_[i] > kSilence) {
      first_sound = std::min(first_sound, i);
      last_sound = i;
    }
  }
  if (first_sound == n) return result;
  const double sound_from = frame_time(static_cast<double>(first_sound)) - static_cast<double>(window_) / 2 / sample_rate_;
  const double sound_to = frame_time(static_cast<double>(last_sound)) + static_cast<double>(window_) / 2 / sample_rate_;

  // Each beat moves onto the sharpest rise in loudness nearby: energy over the next
  // 10 ms against the 10 ms before, in 1 ms blocks.
  std::vector<double> energy(fine_energy_.size() + 1, 0);
  for (size_t i = 0; i < fine_energy_.size(); ++i) energy[i + 1] = energy[i] + fine_energy_[i];
  const double block_seconds = static_cast<double>(block_) / sample_rate_;
  const auto blocks = static_cast<std::ptrdiff_t>(fine_energy_.size());
  // Sound below the silence level counts as silence, so faint pre-echo from lossy
  // encoding, which starts a few milliseconds before a hit, is not taken for the hit.
  const double floor = kSilence * static_cast<double>(block_) * kRiseBlocks;
  const auto rise = [&](std::ptrdiff_t b) {
    const double before = energy[static_cast<size_t>(b)] - energy[static_cast<size_t>(b - kRiseBlocks)];
    const double after = energy[static_cast<size_t>(b + kRiseBlocks)] - energy[static_cast<size_t>(b)];
    return 10 * std::log10((after + floor) / (before + floor));
  };
  const auto reach = static_cast<std::ptrdiff_t>(std::lround(kRefineSeconds / block_seconds));
  for (const std::ptrdiff_t frame : frames) {
    // Between frames, the onset's peak is placed by a parabola through its neighbours.
    double k = static_cast<double>(frame);
    if (frame > 0 && frame + 1 < static_cast<std::ptrdiff_t>(n)) {
      const double a = local[static_cast<size_t>(frame - 1)], b = local[static_cast<size_t>(frame)], c = local[static_cast<size_t>(frame + 1)];
      const double curve = a - 2 * b + c;
      if (curve < 0) k += std::clamp(0.5 * (a - c) / curve, -0.5, 0.5);
    }
    double seconds = frame_time(k);
    const auto centre = static_cast<std::ptrdiff_t>(std::lround(seconds / block_seconds));
    double best_rise = kMinRiseDb;
    for (std::ptrdiff_t b = std::max<std::ptrdiff_t>(kRiseBlocks, centre - reach); b <= std::min(blocks - kRiseBlocks, centre + reach); ++b) {
      const double value = rise(b);
      if (value > best_rise) {
        best_rise = value;
        seconds = static_cast<double>(b) * block_seconds;
      }
    }
    if (seconds < sound_from || seconds > sound_to || seconds < 0) continue;
    // Two beats moved onto the same hit count once.
    if (!result.beats.empty() && seconds - result.beats.back() < 0.4 * period * hop_seconds) continue;
    result.beats.push_back(seconds);
  }

  // The tempo comes from the beats themselves (a straight-line fit), which is finer than
  // the autocorrelation's whole frames.
  result.tempo = 60 / (period * hop_seconds);
  const size_t count = result.beats.size();
  if (count >= 4) {
    double mean_index = 0, mean_time = 0;
    for (size_t i = 0; i < count; ++i) {
      mean_index += static_cast<double>(i);
      mean_time += result.beats[i];
    }
    mean_index /= static_cast<double>(count);
    mean_time /= static_cast<double>(count);
    double covariance = 0, spread = 0;
    for (size_t i = 0; i < count; ++i) {
      covariance += (static_cast<double>(i) - mean_index) * (result.beats[i] - mean_time);
      spread += (static_cast<double>(i) - mean_index) * (static_cast<double>(i) - mean_index);
    }
    const double slope = covariance / spread;
    // A fit far from the autocorrelation means beats are missing, so it is not used.
    if (slope > 0 && std::abs(slope / (period * hop_seconds) - 1) < 0.1) result.tempo = 60 / slope;
  }
  if (count == 0) result.tempo = 0;
  return result;
}

#include "engine/time_stretch.h"

#include <algorithm>
#include <cmath>

namespace {

constexpr int kChannels = 2;
// The coarse search compares every 4th frame, then the best spot is refined frame by frame.
constexpr int kCoarseStep = 4;
constexpr int kRefine = kCoarseStep;
// How much a match loses per search width away from the ideal start, against a
// similarity of at most 1.
constexpr double kDistancePenalty = 0.6;

}  // namespace

TimeStretcher::TimeStretcher(std::function<double(int64_t)> input_position)
    : input_position_(std::move(input_position)), window_(kWindow), overlap_(static_cast<size_t>(kWindow) * kChannels, 0.0f) {
  // A periodic Hann window: two of them half a window apart add up to exactly one.
  for (int i = 0; i < kWindow; ++i) window_[static_cast<size_t>(i)] = static_cast<float>(0.5 - 0.5 * std::cos(2 * 3.14159265358979323846 * i / kWindow));
}

void TimeStretcher::push(const float* interleaved, size_t frames) {
  input_.insert(input_.end(), interleaved, interleaved + frames * kChannels);
}

void TimeStretcher::finish() {
  finished_ = true;
}

float TimeStretcher::input_at(int64_t frame, int channel) const {
  const int64_t index = frame - input_base_;
  if (index < 0 || index >= static_cast<int64_t>(input_.size() / kChannels)) return 0.0f;
  return input_[static_cast<size_t>(index) * kChannels + static_cast<size_t>(channel)];
}

// The start near ideal whose window looks most like the natural continuation of the
// previous one, by normalised cross-correlation of the two channels' sum. Steady sound
// matches almost equally well a whole number of periods apart, and the natural
// continuation always lies to one side when the speed isn't 1, so a small penalty for
// distance picks the match nearest the ideal and keeps sound in step with the picture.
int64_t TimeStretcher::best_start(int64_t ideal, int64_t natural) const {
  const auto mono = [this](int64_t frame) { return input_at(frame, 0) + input_at(frame, 1); };
  double template_energy = 1e-9;
  for (int i = 0; i < kWindow; ++i) template_energy += mono(natural + i) * mono(natural + i);
  const auto score = [&](int64_t start, int step) {
    double product = 0;
    double energy = 1e-9;
    for (int i = 0; i < kWindow; i += step) {
      const double candidate = mono(start + i);
      product += candidate * mono(natural + i);
      energy += candidate * candidate;
    }
    const double similarity = product / std::sqrt(energy * template_energy / step);
    return similarity - kDistancePenalty * static_cast<double>(std::llabs(start - ideal)) / kSearch;
  };
  const int64_t lowest = std::max(input_base_, ideal - kSearch);
  const int64_t highest = std::max(lowest, ideal + kSearch);
  int64_t best = std::clamp(ideal, lowest, highest);
  double best_score = -1e300;
  for (int64_t start = lowest; start <= highest; start += kCoarseStep) {
    const double value = score(start, kCoarseStep);
    if (value > best_score) {
      best_score = value;
      best = start;
    }
  }
  const int64_t coarse = best;
  best_score = -1e300;
  for (int64_t start = std::max(lowest, coarse - kRefine); start <= std::min(highest, coarse + kRefine); ++start) {
    const double value = score(start, 1);
    if (value > best_score) {
      best_score = value;
      best = start;
    }
  }
  return best;
}

bool TimeStretcher::make_window() {
  // Centre the window on where the source should be at the window's centre.
  const double centre = input_position_(windows_ * kHop + kHop);
  const int64_t ideal = std::max<int64_t>(0, static_cast<int64_t>(std::llround(centre)) - kHop);
  const int64_t natural = previous_start_ + kHop;
  const int64_t available_end = input_base_ + static_cast<int64_t>(input_.size() / kChannels);
  const int64_t needed_end = (windows_ == 0 ? ideal : std::max(ideal + kSearch, natural)) + kWindow + kRefine;
  if (!finished_ && needed_end > available_end) return false;

  const int64_t start = windows_ == 0 ? ideal : best_start(ideal, natural);
  for (int i = 0; i < kWindow; ++i) {
    // The first window has nothing before it to fade against, so it starts at full level.
    const float weight = windows_ == 0 && i < kHop ? 1.0f : window_[static_cast<size_t>(i)];
    for (int c = 0; c < kChannels; ++c) overlap_[static_cast<size_t>(i) * kChannels + static_cast<size_t>(c)] += input_at(start + i, c) * weight;
  }
  // The first half is now complete; the second waits for the next window.
  ready_.erase(ready_.begin(), ready_.begin() + static_cast<std::ptrdiff_t>(ready_start_));
  ready_start_ = 0;
  ready_.insert(ready_.end(), overlap_.begin(), overlap_.begin() + kHop * kChannels);
  std::move(overlap_.begin() + kHop * kChannels, overlap_.end(), overlap_.begin());
  std::fill(overlap_.end() - kHop * kChannels, overlap_.end(), 0.0f);
  previous_start_ = start;
  ++windows_;

  // Positions only move forwards, so input well before this window is no longer needed.
  const int64_t keep_from = std::min(start, ideal) - kSearch;
  if (keep_from > input_base_) {
    const int64_t drop = std::min<int64_t>(keep_from - input_base_, static_cast<int64_t>(input_.size() / kChannels));
    input_.erase(input_.begin(), input_.begin() + static_cast<std::ptrdiff_t>(drop * kChannels));
    input_base_ += drop;
  }
  return true;
}

bool TimeStretcher::needs_input() const {
  if (finished_ || ready_.size() > ready_start_) return false;
  const double centre = input_position_(windows_ * kHop + kHop);
  const int64_t ideal = std::max<int64_t>(0, static_cast<int64_t>(std::llround(centre)) - kHop);
  const int64_t natural = previous_start_ + kHop;
  const int64_t needed_end = (windows_ == 0 ? ideal : std::max(ideal + kSearch, natural)) + kWindow + kRefine;
  return needed_end > input_base_ + static_cast<int64_t>(input_.size() / kChannels);
}

size_t TimeStretcher::pull(float* interleaved, size_t frames) {
  size_t written = 0;
  while (written < frames) {
    if (ready_.size() == ready_start_ && !make_window()) break;
    const size_t available = (ready_.size() - ready_start_) / kChannels;
    const size_t count = std::min(available, frames - written);
    std::copy_n(ready_.begin() + static_cast<std::ptrdiff_t>(ready_start_), count * kChannels, interleaved + written * kChannels);
    ready_start_ += count * kChannels;
    written += count;
  }
  return written;
}

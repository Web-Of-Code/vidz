#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <limits>
#include <string>
#include <thread>

#include "timeline/project.h"

// Renders an edit to a file on its own thread. It has a GPU device to itself, so
// exporting can't disturb the interface and the interface can't disturb the export.
class Exporter {
 public:
  enum class Codec { H264, Hevc, Av1 };
  enum class Quality { High, Standard, Small };

  struct Settings {
    std::string path;
    bool matroska = false;
    Codec codec = Codec::H264;
    Quality quality = Quality::High;
    int width = 1920;
    int height = 1080;
    // Brings the mix to -14 LUFS (YouTube's level) with true peaks at most -1 dBTP.
    bool normalize_loudness = true;
    timeline::Project project;
  };

  // on_finished runs on the export thread, with an error message or an empty string.
  Exporter(Settings settings, std::function<void(const std::string&)> on_finished);
  ~Exporter();
  Exporter(const Exporter&) = delete;
  Exporter& operator=(const Exporter&) = delete;

  void cancel() { cancelled_ = true; }
  int64_t frames_done() const { return frames_done_; }
  int64_t frames_total() const { return frames_total_; }
  // Set once loudness is measured: the mix before any change (LUFS, dBTP) and the gain applied (dB).
  // NaN when loudness was not measured.
  double loudness_before() const { return loudness_before_; }
  double peak_before() const { return peak_before_; }
  double gain_db() const { return gain_db_; }
  // The finished mix's loudness after gain and limiting, in LUFS. NaN if not measured.
  double loudness_after() const { return loudness_after_; }

 private:
  void run();

  Settings settings_;
  std::function<void(const std::string&)> on_finished_;
  std::atomic<bool> cancelled_{false};
  std::atomic<int64_t> frames_done_{0};
  int64_t frames_total_ = 0;
  std::atomic<double> loudness_before_{std::numeric_limits<double>::quiet_NaN()};
  std::atomic<double> peak_before_{std::numeric_limits<double>::quiet_NaN()};
  std::atomic<double> gain_db_{std::numeric_limits<double>::quiet_NaN()};
  std::atomic<double> loudness_after_{std::numeric_limits<double>::quiet_NaN()};
  std::thread worker_;
};

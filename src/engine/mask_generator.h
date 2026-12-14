#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>

// Runs the video matting model through a whole file, once, and saves the result as a
// greyscale video where brightness is how solid each pixel of the subject is. Playback
// and export read that video like any other, so no AI runs while editing.
//
// The model carries memory from each frame to the next, which is what keeps its edges
// steady. So a file is always processed from the start, one frame after another.
class MaskGenerator {
 public:
  struct Progress {
    int64_t frames_done = 0;
    int64_t frames_total = 0;
  };

  // Blocks until finished. Throws std::runtime_error on failure, and writes no file
  // unless it completes. Returns false if cancelled.
  static bool run(const std::string& source_path, const std::string& output_path, const std::string& model_path,
                  const std::atomic<bool>& cancelled, const std::function<void(const Progress&)>& on_progress);

  // Says which device the model last ran on, for reports.
  static std::string last_device();
};

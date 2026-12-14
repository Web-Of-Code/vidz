// Runs the mask generator on one file and reports its speed, without the app.
//   mask_tool <source> <output.mp4> <model.onnx>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <exception>

#include "engine/mask_generator.h"

int main(int argc, char** argv) {
  if (argc != 4) {
    std::fprintf(stderr, "usage: mask_tool <source> <output.mp4> <model.onnx>\n");
    return 2;
  }
  const auto start = std::chrono::steady_clock::now();
  std::atomic<bool> cancelled{false};
  int64_t frames = 0;
  try {
    MaskGenerator::run(argv[1], argv[2], argv[3], cancelled, [&](const MaskGenerator::Progress& progress) { frames = progress.frames_done; });
  } catch (const std::exception& failure) {
    std::fprintf(stderr, "ERROR after %lld frames: %s\n", static_cast<long long>(frames), failure.what());
    return 1;
  }
  const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
  std::printf("device=%s frames=%lld seconds=%.1f fps=%.1f\n", MaskGenerator::last_device().c_str(), static_cast<long long>(frames),
              seconds, static_cast<double>(frames) / seconds);
  return 0;
}

#pragma once

#include <atomic>
#include <functional>
#include <string>

// Converts a file's picture into an "editing copy" that the GPU decodes quickly, with a
// keyframe every half second so that seeking is fast. Sound stays in the original file.
//
// A copy that exports will read, because the GPU can't decode the original, is made
// close to the original's quality. One that only speeds up editing can be much smaller.
//
// Returns false if cancelled. Throws std::runtime_error on failure. Writes no file
// unless it completes.
bool make_editing_copy(const std::string& source_path, const std::string& output_path, bool for_export,
                       const std::atomic<bool>& cancelled, const std::function<void(double)>& on_progress);

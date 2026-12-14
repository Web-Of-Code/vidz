#pragma once

#include <QImage>
#include <QString>

struct MediaInfo {
  QString error;  // Empty when the file was read successfully.
  bool has_video = false;
  bool has_audio = false;
  bool is_image = false;
  bool has_alpha = false;  // A video with transparency, such as WebM with alpha or ProRes 4444.
  double duration_seconds = 0;
  int width = 0;
  int height = 0;
  double frame_rate = 0;
  QString video_codec;
  QString audio_codec;
  qint64 bit_rate = 0;
  QImage thumbnail;
};

// Reads a file's details and a poster frame. Slow, so call it off the UI thread.
MediaInfo probe_media(const QString& path);

// Whether this video is in a format the GPU's decoder can't play, so that it needs an
// editing copy made first.
bool needs_editing_copy(const QString& path);

// Whether this file is a photo rather than a video.
bool is_still_image(const QString& path);

// Loads a photo at full size, turned the right way up, ready for premultiplied drawing.
QImage load_still_image(const QString& path);

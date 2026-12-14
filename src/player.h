#pragma once

#include <QObject>
#include <QTimer>
#include <QtQml/qqmlregistration.h>

#include <array>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <vector>

#include "engine/audio_output.h"
#include "engine/clip_decoder.h"
#include "timeline/project.h"
#include "timeline_model.h"

constexpr double kSilentLevel = -60;

class GpuDevice;
struct AVFrame;

// One layer ready to draw. Video layers hold a frame, which the caller frees.
struct RenderedLayer {
  timeline::Layer layer;
  AVFrame* frame = nullptr;
  AVFrame* mask = nullptr;
  double source_seconds = 0;
};

// What the render thread should show at this moment.
struct RenderedPicture {
  std::vector<RenderedLayer> layers;
  bool complete = true;  // False while a layer's decoder has nothing to show yet.
  int64_t revision = 0;  // Changes when effects change, so paused frames get redrawn.
};

// Plays a project: a single media file, or the whole timeline. The UI thread drives
// it, and the render thread reads pictures through acquire_picture().
class Player : public QObject {
  Q_OBJECT
  QML_ELEMENT
  QML_UNCREATABLE("Created by the application")
  Q_PROPERTY(bool loaded READ loaded NOTIFY loadedChanged)
  Q_PROPERTY(bool playing READ playing NOTIFY playbackChanged)
  Q_PROPERTY(int rate READ rate NOTIFY playbackChanged)
  Q_PROPERTY(double position READ position NOTIFY positionChanged)
  Q_PROPERTY(double duration READ duration NOTIFY loadedChanged)
  Q_PROPERTY(double frameRate READ frame_rate NOTIFY loadedChanged)
  Q_PROPERTY(QString timecode READ timecode NOTIFY positionChanged)
  Q_PROPERTY(QString error READ error NOTIFY errorChanged)
  Q_PROPERTY(bool showingTimeline READ showing_timeline NOTIFY loadedChanged)
  // Playback peak level per channel in dBFS, from -60 (silence) up; above 0 is clipping.
  Q_PROPERTY(double levelLeft READ level_left NOTIFY levelsChanged)
  Q_PROPERTY(double levelRight READ level_right NOTIFY levelsChanged)

 public:
  struct DisplayedFrame {
    int64_t clip_id;
    double source_seconds;
    double clock_seconds;
    double wall_seconds;
  };

  explicit Player(QObject* parent = nullptr);

  // Setting up the GPU is slow, so it finishes in parallel with loading the interface.
  void set_gpu(GpuDevice* gpu) { gpu_ = gpu; }
  ~Player() override;

  bool loaded() const;
  bool playing() const { return rate_ != 0; }
  int rate() const { return rate_; }
  double position() const;
  double duration() const;
  double frame_rate() const;
  QString timecode() const;
  QString error() const { return error_; }
  bool showing_timeline() const { return timeline_ != nullptr; }

  void set_editing_copies(DerivedMediaStore* copies);

  // Shows one media file, or follows the timeline until told otherwise.
  Q_INVOKABLE void open(const QString& path);
  Q_INVOKABLE void showTimeline(TimelineModel* timeline);
  Q_INVOKABLE void close();

  Q_INVOKABLE void togglePlay();
  Q_INVOKABLE void pause();
  Q_INVOKABLE void seek(double seconds);
  Q_INVOKABLE void stepFrames(int count);
  Q_INVOKABLE void shuttleForward();
  Q_INVOKABLE void shuttleReverse();

  // Render thread.
  RenderedPicture acquire_picture();
  void note_displayed(int64_t clip_id, double source_seconds);

  // Self-test access.
  bool is_ready_at(double seconds) const;
  bool is_exact_at(double seconds) const;
  void set_rate_for_test(int rate) { set_rate(rate); }
  void start_recording();
  std::vector<DisplayedFrame> stop_recording();
  double clock_now();
  bool audio_active() const { return audio_active_; }
  double level_left() const { return levels_[0]; }
  double level_right() const { return levels_[1]; }

 signals:
  void loadedChanged();
  void playbackChanged();
  void positionChanged();
  void errorChanged();
  void repaintNeeded();
  void levelsChanged();

 private:
  // A decoder, and the clip it is currently positioned for. A clip's background mask
  // is decoded separately, under the clip's id made negative.
  struct Slot {
    std::shared_ptr<ClipDecoder> decoder;
    std::string path;
    int64_t clip_id = 0;
    int64_t last_used = 0;
  };

  // A clip that needs a decoder now, and where that decoder should be.
  struct WantedClip {
    int64_t clip_id;
    std::string path;
    double source_seconds;
    bool current;
  };

  void set_project(timeline::Project project);
  void on_timeline_changed();
  void on_effects_changed();
  void set_rate(int rate);
  void set_error(const QString& message);
  double clock_locked();
  void on_tick();
  void update_levels();
  void prepare_decoders();
  void seek_current_layers();

  int64_t frame_at(double seconds) const;
  std::vector<WantedClip> wanted_clips() const;
  Slot* continuing_slot(int64_t slot_id);
  Slot* slot_for(int64_t clip_id);
  const Slot* slot_for(int64_t clip_id) const;
  std::shared_ptr<ClipDecoder> create_decoder(const std::string& path);

  GpuDevice* gpu_ = nullptr;
  TimelineModel* timeline_ = nullptr;
  DerivedMediaStore* copies_ = nullptr;
  QString pending_open_;
  std::unique_ptr<AudioOutput> audio_;
  QTimer tick_;
  QString error_;
  int rate_ = 0;
  std::array<double, 2> levels_{kSilentLevel, kSilentLevel};

  mutable std::mutex mutex_;
  timeline::Project project_;
  int64_t revision_ = 0;
  std::vector<Slot> slots_;
  int64_t slot_clock_ = 0;
  double duration_ = 0;
  double position_ = 0;
  double timeline_position_ = 0;
  double anchor_seconds_ = 0;
  std::chrono::steady_clock::time_point anchor_time_;
  bool audio_active_ = false;

  std::atomic<bool> recording_{false};
  std::mutex recording_mutex_;
  std::vector<DisplayedFrame> recorded_;
  std::chrono::steady_clock::time_point recording_start_;
};

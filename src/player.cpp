#include <QCoreApplication>
#include "player.h"

extern "C" {
#include <libavformat/avformat.h>
#include <libavutil/frame.h>
}

#include <QDir>
#include <QImageReader>
#include <QMetaObject>
#include <QPointer>

#include <algorithm>
#include <cmath>
#include <stdexcept>

#include "engine/gpu_device.h"
#include "media_probe.h"

namespace {

constexpr int kPositionUpdateMs = 33;
// The meter falls back this fast, like a peak programme meter.
constexpr double kLevelReleaseDbPerSecond = 24;
constexpr int kMaxShuttleRate = 4;
constexpr size_t kMaxIdleDecoders = 2;
// The next clip's decoder is readied this long before the playhead reaches it.
constexpr double kPrepareAheadSeconds = 4.0;

// Editing copies have no sound of their own, so ask the original file.
bool is_audio_free(const std::string& path) {
  AVFormatContext* format = nullptr;
  if (avformat_open_input(&format, path.c_str(), nullptr, nullptr) < 0) return true;
  bool none = true;
  if (avformat_find_stream_info(format, nullptr) >= 0) none = av_find_best_stream(format, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0) < 0;
  avformat_close_input(&format);
  return none;
}

}  // namespace

Player::Player(QObject* parent) : QObject(parent) {
  tick_.setInterval(kPositionUpdateMs);
  connect(&tick_, &QTimer::timeout, this, &Player::on_tick);
  audio_ = std::make_unique<AudioOutput>();
}

Player::~Player() {
  close();
}

bool Player::loaded() const {
  std::lock_guard lock(mutex_);
  return !project_.clips.empty();
}

double Player::position() const {
  std::lock_guard lock(mutex_);
  return position_;
}

double Player::duration() const {
  std::lock_guard lock(mutex_);
  return duration_;
}

double Player::frame_rate() const {
  std::lock_guard lock(mutex_);
  return project_.clips.empty() ? 0 : project_.fps;
}

QString Player::timecode() const {
  const double rate = frame_rate();
  if (rate <= 0) return QStringLiteral("00:00:00:00");
  const double seconds = position();
  const auto whole = static_cast<long long>(std::floor(seconds + 1e-6));
  const auto frames = static_cast<long long>(std::floor((seconds - static_cast<double>(whole)) * rate + 0.5));
  return QStringLiteral("%1:%2:%3:%4")
      .arg(whole / 3600, 2, 10, QChar('0'))
      .arg(whole / 60 % 60, 2, 10, QChar('0'))
      .arg(whole % 60, 2, 10, QChar('0'))
      .arg(std::min(frames, static_cast<long long>(std::ceil(rate)) - 1), 2, 10, QChar('0'));
}

void Player::set_error(const QString& message) {
  if (error_ == message) return;
  error_ = message;
  emit errorChanged();
}

int64_t Player::frame_at(double seconds) const {
  // Half a frame of slack keeps rounding from landing on the wrong side of a cut.
  return static_cast<int64_t>(std::floor(seconds * project_.fps + 0.5));
}

Player::Slot* Player::slot_for(int64_t clip_id) {
  for (Slot& slot : slots_) {
    if (slot.clip_id == clip_id) return &slot;
  }
  return nullptr;
}

const Player::Slot* Player::slot_for(int64_t clip_id) const {
  for (const Slot& slot : slots_) {
    if (slot.clip_id == clip_id) return &slot;
  }
  return nullptr;
}

// After a split with nothing removed, the clip before hands over its decoder.
Player::Slot* Player::continuing_slot(int64_t slot_id) {
  const int64_t clip_id = slot_id < 0 ? -slot_id : slot_id;
  const timeline::Clip* clip = timeline::find(project_, clip_id);
  const timeline::Clip* before = clip ? timeline::continues_from(project_, *clip) : nullptr;
  if (!before) return nullptr;
  Slot* slot = slot_for(slot_id < 0 ? -before->id : before->id);
  if (slot) {
    slot->clip_id = slot_id;
    slot->last_used = ++slot_clock_;
  }
  return slot;
}

std::shared_ptr<ClipDecoder> Player::create_decoder(const std::string& path) {
  QPointer<Player> self(this);
  return std::make_shared<ClipDecoder>(path, gpu_->hw_device(), [self] {
    if (self) QMetaObject::invokeMethod(self.data(), [self] { if (self) emit self->repaintNeeded(); }, Qt::QueuedConnection);
  });
}

// The clips on screen now, plus those coming up in the direction of travel.
std::vector<Player::WantedClip> Player::wanted_clips() const {
  std::vector<WantedClip> wanted;
  const int64_t frame = frame_at(position_);
  for (const timeline::Layer& layer : timeline::layers_at(project_, frame)) {
    if (layer.kind != timeline::ClipKind::Video) continue;
    wanted.push_back({layer.clip_id, layer.path, layer.source_seconds, true});
    if (!layer.mask_path.empty()) wanted.push_back({-layer.clip_id, layer.mask_path, layer.source_seconds, true});
  }

  const auto ahead = static_cast<int64_t>(kPrepareAheadSeconds * project_.fps);
  for (const timeline::Clip& clip : project_.clips) {
    if (clip.kind != timeline::ClipKind::Video) continue;
    const bool on_screen = std::any_of(wanted.begin(), wanted.end(), [&](const WantedClip& item) { return item.clip_id == clip.id; });
    if (on_screen) continue;

    if (rate_ >= 0 && clip.start > frame && clip.start - frame <= ahead) {
      // Across a split with nothing removed, the same decoder simply carries on.
      if (timeline::continues_from(project_, clip)) continue;
      wanted.push_back({clip.id, timeline::picture_file(clip), clip.source_in, false});
      if (clip.effects.remove_background && !clip.mask_path.empty()) wanted.push_back({-clip.id, clip.mask_path, clip.source_in, false});
    } else if (rate_ < 0 && clip.start + clip.duration <= frame && frame - (clip.start + clip.duration) <= ahead) {
      const double last_frame = timeline::source_time(project_, clip, clip.start + clip.duration - 1);
      wanted.push_back({clip.id, timeline::picture_file(clip), last_frame, false});
      if (clip.effects.remove_background && !clip.mask_path.empty()) wanted.push_back({-clip.id, clip.mask_path, last_frame, false});
    }
  }
  return wanted;
}

void Player::prepare_decoders() {
  // Opening a file takes a moment, so do it without the lock the render thread needs.
  for (;;) {
    std::string missing;
    {
      std::lock_guard lock(mutex_);
      const std::vector<WantedClip> wanted = wanted_clips();
      const auto is_wanted = [&](const Slot& slot) {
        return std::any_of(wanted.begin(), wanted.end(), [&](const WantedClip& item) { return item.clip_id == slot.clip_id; });
      };
      // Each wanted clip without a decoder takes a spare showing the same file.
      for (const WantedClip& item : wanted) {
        if (slot_for(item.clip_id)) continue;
        // A continuing clip takes over its predecessor's decoder when it comes on screen.
        if (item.current && continuing_slot(item.clip_id)) continue;
        Slot* spare = nullptr;
        for (Slot& slot : slots_) {
          if (slot.path == item.path && !is_wanted(slot) && (!spare || slot.last_used < spare->last_used)) spare = &slot;
        }
        if (!spare) {
          missing = item.path;
          break;
        }
        spare->clip_id = item.clip_id;
        spare->last_used = ++slot_clock_;
        spare->decoder->set_background(!item.current);
        spare->decoder->seek(item.source_seconds);
      }
      if (missing.empty()) {
        // Keep a couple of idle decoders for quick reuse, but no more: each holds video memory.
        size_t idle = 0;
        for (const Slot& slot : slots_) idle += is_wanted(slot) ? 0 : 1;
        while (idle > kMaxIdleDecoders) {
          auto oldest = slots_.end();
          for (auto slot = slots_.begin(); slot != slots_.end(); ++slot) {
            if (!is_wanted(*slot) && (oldest == slots_.end() || slot->last_used < oldest->last_used)) oldest = slot;
          }
          slots_.erase(oldest);
          --idle;
        }
        return;
      }
    }
    std::shared_ptr<ClipDecoder> decoder;
    try {
      decoder = create_decoder(missing);
    } catch (const std::exception& failure) {
      set_error(QString::fromUtf8(failure.what()));
      return;
    }
    std::lock_guard lock(mutex_);
    slots_.push_back(Slot{std::move(decoder), missing, 0, ++slot_clock_});
  }
}

void Player::seek_current_layers() {
  std::lock_guard lock(mutex_);
  for (const timeline::Layer& layer : timeline::layers_at(project_, frame_at(position_))) {
    if (layer.kind != timeline::ClipKind::Video) continue;
    if (Slot* slot = slot_for(layer.clip_id)) slot->decoder->seek(layer.source_seconds);
    if (Slot* slot = layer.mask_path.empty() ? nullptr : slot_for(-layer.clip_id)) slot->decoder->seek(layer.source_seconds);
  }
}

void Player::set_project(timeline::Project project) {
  set_rate(0);
  {
    std::lock_guard lock(mutex_);
    project_ = std::move(project);
    duration_ = static_cast<double>(timeline::length(project_)) / project_.fps;
    position_ = std::clamp(position_, 0.0, duration_);
    ++revision_;
    // A clip waiting off-screen may have been trimmed, so its decoder must start over.
    const std::vector<timeline::Layer> layers = timeline::layers_at(project_, frame_at(position_));
    for (Slot& slot : slots_) {
      const bool on_screen = std::any_of(layers.begin(), layers.end(), [&](const timeline::Layer& layer) {
        return layer.clip_id == slot.clip_id || (!layer.mask_path.empty() && -layer.clip_id == slot.clip_id);
      });
      if (!on_screen) slot.clip_id = 0;
    }
  }
  prepare_decoders();
  seek_current_layers();
  set_error({});
  if (project_.clips.empty()) tick_.stop();
  else tick_.start();
  emit loadedChanged();
  emit positionChanged();
  emit repaintNeeded();
}

void Player::open(const QString& path) {
  {
    std::lock_guard lock(mutex_);
    if (timeline_) timeline_position_ = position_;
    position_ = 0;
  }
  if (timeline_) disconnect(timeline_, nullptr, this, nullptr);
  timeline_ = nullptr;
  set_rate(0);

  const std::string file = path.toStdString();

  // A photo has no decoder. It previews as a short project holding just that photo.
  if (is_still_image(path)) {
    const QImageReader reader(path);
    timeline::Project project;
    if (reader.size().isValid()) {
      project.width = reader.size().width();
      project.height = reader.size().height();
    }
    timeline::add_image(project, 0, file, static_cast<int64_t>(std::llround(5 * project.fps)), 0);
    {
      std::lock_guard lock(mutex_);
      slots_.clear();
    }
    set_project(std::move(project));
    return;
  }

  // A format the GPU can't play shows its editing copy, and waits for one if need be.
  std::string picture = file;
  pending_open_.clear();
  if (copies_) {
    const DerivedMediaStore::Status copy = copies_->status(path);
    if (copy.state == DerivedMediaStore::State::Ready) {
      picture = QDir::toNativeSeparators(copy.mask_path).toStdString();
    } else if (needs_editing_copy(path)) {
      close();
      pending_open_ = path;
      copies_->request(path);
      if (copies_->status(path).state != DerivedMediaStore::State::Ready) {
        set_error(QCoreApplication::translate("Vidz", "This format needs preparing before it can play. It's being prepared now…"));
      }
      return;
    }
  }

  std::shared_ptr<ClipDecoder> decoder;
  try {
    decoder = create_decoder(picture);
  } catch (const std::exception& failure) {
    close();
    set_error(QString::fromUtf8(failure.what()));
    return;
  }
  // A single file is just a project with one clip in it.
  timeline::Project project;
  project.fps = timeline::standard_frame_rate(decoder->frame_rate());
  project.width = decoder->width();
  project.height = decoder->height();
  const int64_t id = timeline::add_clip(project, 0, file, decoder->duration(), !is_audio_free(file), 0);
  if (picture != file) project.clips.back().playback_path = picture;
  {
    std::lock_guard lock(mutex_);
    slots_.clear();
    slots_.push_back(Slot{std::move(decoder), picture, id, ++slot_clock_});
  }
  set_project(std::move(project));
}

void Player::set_editing_copies(DerivedMediaStore* copies) {
  copies_ = copies;
  connect(copies_, &DerivedMediaStore::maskReady, this, [this] {
    if (pending_open_.isEmpty() || timeline_) return;
    // A copy of the name, since opening clears the original.
    const QString path = pending_open_;
    if (copies_->status(path).state == DerivedMediaStore::State::Ready) open(path);
  });
}

void Player::showTimeline(TimelineModel* timeline) {
  if (timeline_ == timeline) return;
  pending_open_.clear();
  set_rate(0);
  timeline_ = timeline;
  connect(timeline_, &TimelineModel::sequenceChanged, this, &Player::on_timeline_changed);
  connect(timeline_, &TimelineModel::effectsChanged, this, &Player::on_effects_changed);
  {
    std::lock_guard lock(mutex_);
    position_ = timeline_position_;
    slots_.clear();
  }
  on_timeline_changed();
}

void Player::on_timeline_changed() {
  if (timeline_) set_project(timeline_->playable_project());
}

// Looks can change while playing, because nothing about the timing has moved.
void Player::on_effects_changed() {
  if (!timeline_) return;
  {
    std::lock_guard lock(mutex_);
    project_ = timeline_->playable_project();
    ++revision_;
  }
  emit repaintNeeded();
}

void Player::close() {
  tick_.stop();
  if (timeline_) disconnect(timeline_, nullptr, this, nullptr);
  timeline_ = nullptr;
  audio_->stop();
  rate_ = 0;
  std::vector<Slot> old_slots;
  {
    std::lock_guard lock(mutex_);
    old_slots = std::move(slots_);
    slots_.clear();
    project_ = {};
    duration_ = 0;
    position_ = 0;
    audio_active_ = false;
  }
  old_slots.clear();
  set_error({});
  emit loadedChanged();
  emit playbackChanged();
  emit positionChanged();
  emit repaintNeeded();
}

double Player::clock_locked() {
  if (rate_ == 0) return position_;
  double now = 0;
  if (audio_active_) {
    now = audio_->clock();
    if (std::isnan(now)) {
      // The sound finished before the picture, so carry on from the system clock.
      audio_active_ = false;
      anchor_seconds_ = position_;
      anchor_time_ = std::chrono::steady_clock::now();
      now = position_;
    }
  } else {
    const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - anchor_time_).count();
    now = anchor_seconds_ + rate_ * elapsed;
  }
  position_ = std::clamp(now, 0.0, duration_);
  return position_;
}

double Player::clock_now() {
  std::lock_guard lock(mutex_);
  return clock_locked();
}

void Player::set_rate(int rate) {
  if (!loaded()) return;
  const int previous = rate_;
  double now;
  {
    std::lock_guard lock(mutex_);
    now = clock_locked();
    // Pressing play at the end starts again from the beginning.
    if (rate > 0 && now >= duration_ - 1.0 / project_.fps) now = 0;
    position_ = now;
  }
  if (previous == rate) return;

  audio_->stop();
  rate_ = rate;
  std::vector<timeline::AudioClip> sound;
  {
    std::lock_guard lock(mutex_);
    audio_active_ = false;
    anchor_seconds_ = now;
    anchor_time_ = std::chrono::steady_clock::now();
    if (rate == 1) sound = timeline::audio_clips(project_);
  }
  prepare_decoders();
  {
    std::lock_guard lock(mutex_);
    for (const timeline::Layer& layer : timeline::layers_at(project_, frame_at(now))) {
      if (layer.kind != timeline::ClipKind::Video) continue;
      for (Slot* slot : {slot_for(layer.clip_id), layer.mask_path.empty() ? nullptr : slot_for(-layer.clip_id)}) {
        if (!slot) continue;
        // Coming out of reverse, the cache has gaps ahead of the playhead.
        if (previous < 0 && rate >= 0) slot->decoder->seek(layer.source_seconds, true);
        else if (rate > 0 && now == 0) slot->decoder->seek(layer.source_seconds);
        slot->decoder->set_clock(layer.source_seconds, rate);
      }
    }
  }

  if (!sound.empty() && audio_->available()) {
    audio_->start(std::move(sound), now);
    std::lock_guard lock(mutex_);
    audio_active_ = true;
  }
  emit playbackChanged();
  emit positionChanged();
  emit repaintNeeded();
}

void Player::togglePlay() {
  set_rate(rate_ == 0 ? 1 : 0);
}

void Player::pause() {
  set_rate(0);
}

void Player::seek(double seconds) {
  if (!loaded()) return;
  if (rate_ != 0) set_rate(0);
  {
    std::lock_guard lock(mutex_);
    position_ = std::clamp(seconds, 0.0, duration_);
  }
  prepare_decoders();
  seek_current_layers();
  emit positionChanged();
  emit repaintNeeded();
}

void Player::stepFrames(int count) {
  const double rate = frame_rate();
  if (rate <= 0) return;
  const double index = std::round(position() * rate);
  seek(std::max(0.0, (index + count) / rate));
}

void Player::shuttleForward() {
  if (rate_ <= 0) set_rate(1);
  else set_rate(std::min(rate_ * 2, kMaxShuttleRate));
}

void Player::shuttleReverse() {
  if (rate_ >= 0) set_rate(-1);
  else set_rate(std::max(rate_ * 2, -kMaxShuttleRate));
}

void Player::on_tick() {
  if (!loaded()) return;
  prepare_decoders();
  std::string decoder_error;
  {
    std::lock_guard lock(mutex_);
    for (const Slot& slot : slots_) {
      decoder_error = slot.decoder->error();
      if (!decoder_error.empty()) break;
    }
  }
  if (!decoder_error.empty()) {
    set_error(QString::fromStdString(decoder_error));
    if (rate_ != 0) set_rate(0);
    return;
  }
  update_levels();
  if (rate_ == 0) return;
  double now, end;
  {
    std::lock_guard lock(mutex_);
    now = clock_locked();
    end = duration_ - 0.5 / project_.fps;
  }
  emit positionChanged();
  if ((rate_ > 0 && now >= end) || (rate_ < 0 && now <= 0)) set_rate(0);
}

void Player::update_levels() {
  const std::array<float, 2> peaks = audio_->take_peaks();
  const double release = kLevelReleaseDbPerSecond * kPositionUpdateMs / 1000.0;
  bool changed = false;
  for (size_t c = 0; c < levels_.size(); ++c) {
    const double heard = peaks[c] > 0 ? std::max(kSilentLevel, 20 * std::log10(static_cast<double>(peaks[c]))) : kSilentLevel;
    const double next = std::max(heard, std::max(kSilentLevel, levels_[c] - release));
    if (next != levels_[c]) {
      levels_[c] = next;
      changed = true;
    }
  }
  if (changed) emit levelsChanged();
}

RenderedPicture Player::acquire_picture() {
  RenderedPicture picture;
  std::vector<std::shared_ptr<ClipDecoder>> decoders;
  std::vector<std::shared_ptr<ClipDecoder>> mask_decoders;
  int rate;
  {
    std::lock_guard lock(mutex_);
    if (project_.clips.empty()) {
      picture.complete = false;
      return picture;
    }
    const double now = clock_locked();
    rate = rate_;
    picture.revision = revision_;
    for (timeline::Layer& layer : timeline::layers_at(project_, frame_at(now))) {
      std::shared_ptr<ClipDecoder> decoder;
      std::shared_ptr<ClipDecoder> mask_decoder;
      if (layer.kind == timeline::ClipKind::Video) {
        Slot* slot = slot_for(layer.clip_id);
        if (!slot) slot = continuing_slot(layer.clip_id);
        if (!slot) {
          picture.complete = false;
          continue;
        }
        decoder = slot->decoder;
        if (!layer.mask_path.empty()) {
          Slot* mask_slot = slot_for(-layer.clip_id);
          if (!mask_slot) mask_slot = continuing_slot(-layer.clip_id);
          if (!mask_slot) {
            picture.complete = false;
            continue;
          }
          mask_decoder = mask_slot->decoder;
        }
      }
      RenderedLayer rendered;
      rendered.layer = std::move(layer);
      picture.layers.push_back(std::move(rendered));
      decoders.push_back(std::move(decoder));
      mask_decoders.push_back(std::move(mask_decoder));
    }
  }
  for (size_t i = 0; i < picture.layers.size(); ++i) {
    if (!decoders[i]) continue;
    RenderedLayer& rendered = picture.layers[i];
    const double source = rendered.layer.source_seconds;
    decoders[i]->set_background(false);
    decoders[i]->set_clock(source, rate);
    rendered.frame = decoders[i]->acquire(source, &rendered.source_seconds);
    if (!rendered.frame) picture.complete = false;
    if (mask_decoders[i]) {
      mask_decoders[i]->set_background(false);
      mask_decoders[i]->set_clock(source, rate);
      rendered.mask = mask_decoders[i]->acquire(source, nullptr);
      if (!rendered.mask) picture.complete = false;
    }
  }
  return picture;
}

void Player::note_displayed(int64_t clip_id, double source_seconds) {
  if (!recording_) return;
  double clock;
  {
    std::lock_guard lock(mutex_);
    clock = clock_locked();
  }
  const double wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - recording_start_).count();
  std::lock_guard lock(recording_mutex_);
  recorded_.push_back({clip_id, source_seconds, clock, wall});
}

bool Player::is_ready_at(double seconds) const {
  std::lock_guard lock(mutex_);
  for (const timeline::Layer& layer : timeline::layers_at(project_, frame_at(seconds))) {
    if (layer.kind != timeline::ClipKind::Video) continue;
    const Slot* slot = slot_for(layer.clip_id);
    if (!slot || !slot->decoder->is_ready(layer.source_seconds)) return false;
    if (!layer.mask_path.empty()) {
      const Slot* mask_slot = slot_for(-layer.clip_id);
      if (!mask_slot || !mask_slot->decoder->is_ready(layer.source_seconds)) return false;
    }
  }
  return true;
}

// Unlike is_ready_at, checks that every chosen frame is the one at this time.
bool Player::is_exact_at(double seconds) const {
  std::lock_guard lock(mutex_);
  for (const timeline::Layer& layer : timeline::layers_at(project_, frame_at(seconds))) {
    if (layer.kind != timeline::ClipKind::Video) continue;
    const Slot* slot = slot_for(layer.clip_id);
    if (!slot) return false;
    double frame_seconds = 0;
    AVFrame* frame = slot->decoder->acquire(layer.source_seconds, &frame_seconds);
    if (!frame) return false;
    av_frame_free(&frame);
    if (std::abs(frame_seconds - layer.source_seconds) >= slot->decoder->frame_duration() / 2) return false;
  }
  return true;
}

void Player::start_recording() {
  std::lock_guard lock(recording_mutex_);
  recorded_.clear();
  recording_start_ = std::chrono::steady_clock::now();
  recording_ = true;
}

std::vector<Player::DisplayedFrame> Player::stop_recording() {
  recording_ = false;
  std::lock_guard lock(recording_mutex_);
  return std::move(recorded_);
}

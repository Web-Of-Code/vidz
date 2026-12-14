#include "timeline_model.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QMetaObject>
#include <QPointer>
#include <QSaveFile>
#include <QStandardPaths>

#include <QTextStream>

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <set>
#include <cmath>

#include "engine/audio_sequence.h"
#include "engine/beat_detect.h"
#include "engine/mask_generator.h"
#include "engine/proxy_generator.h"
#include "media_bin_model.h"
#include "media_probe.h"
#include "sound_enhancer.h"

namespace {

// Version 12 added caption word times ("words", [start, end] pairs in the text clip's own seconds),
// "textHighlight" and "textHighlightColor". Older files have none and highlight nothing.
// Version 13 added Enhance voice ("enhance", the sound preset's name, "enhanceStrength",
// "enhanceNoise", "enhanceClarity", "enhanceWarmth"). Older files have none and play their own sound.
// Version 11 added each clip's beats ("beats", seconds into the media file) and "tempo". Older files have none.
// Version 10 added each clip's speed ("speed"). Older files have none and play at the clip's own speed.
// Version 9 added keyframes ("keyframes"). Older files have none and nothing is animated.
// Version 8 added each clip's blend mode ("blend"). Older files have none and blend normally.
// Version 7 added each clip's transition id ("transition"). Older files have none and dissolve.
// Version 6 added each clip's effect list ("fx"). Older files have none and load without effects.
constexpr int kFormatVersion = 13;
constexpr size_t kUndoLimit = 200;
constexpr int kAutosaveDelayMs = 2000;
constexpr double kSnapPixels = 8.0;
constexpr double kPhotoSeconds = 5.0;

QString kind_name(timeline::ClipKind kind) {
  switch (kind) {
    case timeline::ClipKind::Text:
      return QStringLiteral("text");
    case timeline::ClipKind::Audio:
      return QStringLiteral("audio");
    case timeline::ClipKind::Image:
      return QStringLiteral("image");
    case timeline::ClipKind::Video:
      break;
  }
  return QStringLiteral("video");
}

// A beats file is "vidz-beats 1", then "tempo <bpm>", then one beat per line in seconds.
bool write_beats_file(const std::string& path, const BeatAnalysis& analysis) {
  QSaveFile file(QString::fromStdString(path));
  if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) return false;
  QTextStream out(&file);
  out << "vidz-beats 1\ntempo " << QString::number(analysis.tempo, 'f', 4) << '\n';
  for (const double beat : analysis.beats) out << QString::number(beat, 'f', 6) << '\n';
  out.flush();
  return file.commit();
}

bool read_beats_file(const QString& path, double& tempo, std::vector<double>& beats) {
  QFile file(path);
  if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) return false;
  QTextStream in(&file);
  if (in.readLine().trimmed() != QStringLiteral("vidz-beats 1")) return false;
  const QString tempo_line = in.readLine().trimmed();
  if (!tempo_line.startsWith(QStringLiteral("tempo "))) return false;
  tempo = tempo_line.mid(6).toDouble();
  if (!std::isfinite(tempo) || tempo < 0) tempo = 0;
  beats.clear();
  while (!in.atEnd()) {
    bool ok = false;
    const double beat = in.readLine().trimmed().toDouble(&ok);
    if (ok) beats.push_back(beat);
  }
  timeline::sanitize_beats(beats);
  return true;
}

bool has_sound(const timeline::Clip& clip) {
  return (clip.kind == timeline::ClipKind::Video && clip.has_audio) || clip.kind == timeline::ClipKind::Audio;
}

bool same_clips(const timeline::Project& a, const timeline::Project& b) {
  return a.clips == b.clips && a.fps == b.fps && a.width == b.width && a.height == b.height &&
         a.aspect_width == b.aspect_width && a.aspect_height == b.aspect_height;
}

}  // namespace

TimelineModel::TimelineModel(MediaBinModel& media_bin, QObject* parent)
    : QAbstractListModel(parent), media_bin_(media_bin) {
  autosave_timer_.setSingleShot(true);
  autosave_timer_.setInterval(kAutosaveDelayMs);
  connect(&autosave_timer_, &QTimer::timeout, this, &TimelineModel::write_autosave);

  data_directory_ = qEnvironmentVariable("VIDZ_DATA_DIR");
  if (data_directory_.isEmpty()) {
    data_directory_ = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
  }
  QDir().mkpath(data_directory_);

  const QString model = QCoreApplication::applicationDirPath() + QStringLiteral("/models/rvm_mobilenetv3_fp32.onnx");
  const std::string model_file = QDir::toNativeSeparators(model).toStdString();
  masks_ = std::make_unique<MaskManager>(data_directory_ + QStringLiteral("/masks"), [model_file](const std::string& source, const std::string& output, const std::atomic<bool>& cancelled, const std::function<void(double)>& on_progress) {
    return MaskGenerator::run(source, output, model_file, cancelled, [&](const MaskGenerator::Progress& progress) {
      if (progress.frames_total > 0 && progress.frames_done % 15 == 0) {
        on_progress(std::min(1.0, static_cast<double>(progress.frames_done) / static_cast<double>(progress.frames_total)));
      }
    });
  });
  copies_ = std::make_unique<DerivedMediaStore>(data_directory_ + QStringLiteral("/copies"), [](const std::string& source, const std::string& output, const std::atomic<bool>& cancelled, const std::function<void(double)>& on_progress) {
    return make_editing_copy(source, output, needs_editing_copy(QString::fromStdString(source)), cancelled, on_progress);
  });
  captions_ = std::make_unique<CaptionGenerator>();
  connect(captions_.get(), &CaptionGenerator::changed, this, [this] {
    // A failed run stops the queue; the error shows where the run was asked for.
    if (captions_->state() == CaptionGenerator::State::Failed && !transcript_queue_.isEmpty()) {
      transcript_queue_.clear();
      caption_clip_ = 0;
    }
    emit captionsChanged();
  });
  connect(captions_.get(), &CaptionGenerator::finished, this, &TimelineModel::on_transcript_finished);
  beats_ = std::make_unique<DerivedMediaStore>(data_directory_ + QStringLiteral("/beats"), [](const std::string& source, const std::string& output, const std::atomic<bool>& cancelled, const std::function<void(double)>& on_progress) {
    BeatDetector detector(kAudioSampleRate);
    double reported = 0;
    const bool read = AudioSequenceReader::read_mono(source, [&](const float* samples, size_t count, double done) {
      detector.add(samples, count);
      if (done - reported >= 0.02) {
        reported = done;
        on_progress(done * 0.95);
      }
      return !cancelled.load();
    });
    if (cancelled) return false;
    if (!read) throw std::runtime_error(QCoreApplication::translate("Vidz", "This file's sound could not be read.").toStdString());
    if (!write_beats_file(output, detector.finish())) throw std::runtime_error(QCoreApplication::translate("Vidz", "The beats could not be saved.").toStdString());
    return true;
  }, QStringLiteral(".beats"));
  connect(beats_.get(), &DerivedMediaStore::statusChanged, this, &TimelineModel::selectedPropertiesChanged);
  connect(beats_.get(), &DerivedMediaStore::statusChanged, this, &TimelineModel::apply_finished_beats);
  const QString sound_directory = data_directory_ + QStringLiteral("/enhanced");
  sounds_ = std::make_unique<DerivedMediaStore>(sound_directory, [sound_directory](const std::string& source, const std::string& output, const std::atomic<bool>& cancelled, const std::function<void(double)>& on_progress) {
    // The key is the media file and the preset's hash; the preset waits in a file named by it.
    QString media;
    QString hash;
    DerivedMediaStore::split_key(QString::fromStdString(source), media, hash);
    return sound::run(QDir::toNativeSeparators(media).toStdString(), output, sound_directory + QLatin1Char('/') + hash + QStringLiteral(".preset.json"),
                      cancelled, on_progress);
  }, QStringLiteral(".wav"));
  for (DerivedMediaStore* store : {masks_.get(), copies_.get(), sounds_.get()}) {
    connect(store, &DerivedMediaStore::statusChanged, this, &TimelineModel::selectedPropertiesChanged);
    // A finished file changes how the clip plays, so the player must pick it up.
    connect(store, &DerivedMediaStore::maskReady, this, &TimelineModel::sequenceChanged);
  }

  // The lock outlives a crash but not a clean exit. So a lock that can be taken
  // over, because its owner has died, means the last session didn't close properly.
  const QString lock_path = data_directory_ + QStringLiteral("/session.lock");
  const bool left_behind = QFile::exists(lock_path);
  auto lock = std::make_unique<QLockFile>(lock_path);
  lock->setStaleLockTime(0);
  if (lock->tryLock(0)) {
    session_lock_ = std::move(lock);
    recovery_available_ = left_behind && QFile::exists(autosave_path());
  }
  load_sound_presets();
}

TimelineModel::~TimelineModel() {
  if (preset_loader_.joinable()) preset_loader_.join();
  // A clean exit leaves nothing to recover. A second running copy owns no autosave.
  if (session_lock_) QFile::remove(autosave_path());
}

QString TimelineModel::autosave_path() const {
  return data_directory_ + QStringLiteral("/autosave.vidz");
}

int TimelineModel::rowCount(const QModelIndex& parent) const {
  return parent.isValid() ? 0 : static_cast<int>(project_.clips.size());
}

QVariant TimelineModel::data(const QModelIndex& index, int role) const {
  if (!index.isValid() || index.row() >= rowCount()) return {};
  const timeline::Clip& clip = project_.clips[static_cast<size_t>(index.row())];
  switch (role) {
    case ClipIdRole:
      return QVariant::fromValue<qint64>(clip.id);
    case TrackRole:
      return clip.track;
    case StartRole:
      return QVariant::fromValue<qint64>(clip.start);
    case DurationRole:
      return QVariant::fromValue<qint64>(clip.duration);
    case NameRole:
      if (clip.kind == timeline::ClipKind::Text) return QString::fromStdString(clip.text.text);
      return QFileInfo(QString::fromStdString(clip.path)).fileName();
    case PathRole:
      return QString::fromStdString(clip.path);
    case OfflineRole:
      return !clip.path.empty() && !QFile::exists(QString::fromStdString(clip.path));
    case KindRole:
      return kind_name(clip.kind);
    case BeatsRole: {
      // Frames from the clip's start, for the marks on the timeline.
      QVariantList offsets;
      for (const int64_t frame : timeline::beat_frames(project_, clip)) offsets.append(static_cast<double>(frame - clip.start));
      return offsets;
    }
    default:
      return {};
  }
}

QHash<int, QByteArray> TimelineModel::roleNames() const {
  return {{ClipIdRole, "clipId"}, {TrackRole, "track"}, {StartRole, "start"},     {DurationRole, "duration"},
          {NameRole, "name"},     {PathRole, "path"},   {OfflineRole, "offline"}, {KindRole, "kind"},
          {BeatsRole, "beats"}};
}

QString TimelineModel::project_name() const {
  return path_.isEmpty() ? QCoreApplication::translate("Vidz", "Untitled project") : QFileInfo(path_).completeBaseName();
}

std::vector<timeline::Segment> TimelineModel::sequence() const {
  return timeline::flatten(playable_project());
}

bool TimelineModel::format_needs_copy(const QString& path) const {
  auto found = format_needs_copy_.find(path);
  if (found == format_needs_copy_.end()) found = format_needs_copy_.insert(path, needs_editing_copy(path));
  return found.value();
}

void TimelineModel::request_needed_copies() {
  for (const timeline::Clip& clip : project_.clips) {
    const QString path = QString::fromStdString(clip.path);
    if (clip.kind == timeline::ClipKind::Video && QFile::exists(path) && format_needs_copy(path)) copies_->request(path);
  }
}

void TimelineModel::makeEditingCopy() {
  const timeline::Clip* clip = timeline::find(project_, selected_);
  if (clip && clip->kind == timeline::ClipKind::Video) copies_->request(QString::fromStdString(clip->path));
}

QString TimelineModel::caption_state() const {
  switch (captions_->state()) {
    case CaptionGenerator::State::Running: return QStringLiteral("running");
    case CaptionGenerator::State::Failed: return QStringLiteral("failed");
    case CaptionGenerator::State::Idle: break;
  }
  return QStringLiteral("idle");
}

void TimelineModel::generateCaptions() {
  const timeline::Clip* clip = timeline::find(project_, selected_);
  if (!clip || captions_->state() == CaptionGenerator::State::Running) return;
  const QString path = QString::fromStdString(clip->path);
  if (!has_sound(*clip) || !QFile::exists(path)) {
    set_error(QCoreApplication::translate("Vidz", "Captions need a clip that has sound and whose file can be found."));
    return;
  }
  // A transcript kept from before makes captions at once.
  if (transcript_for(clip->path)) {
    apply_captions_file(transcript_file(path), clip->id);
    return;
  }
  caption_clip_ = clip->id;
  queue_transcript(path);
}

QString TimelineModel::transcript_file(const QString& media_path) const {
  return DerivedMediaStore::file_for(data_directory_ + QStringLiteral("/transcripts"), media_path, QStringLiteral(".json"));
}

const std::vector<timeline::CaptionWord>* TimelineModel::transcript_for(const std::string& path) const {
  if (const auto found = transcripts_.find(path); found != transcripts_.end()) return &found->second;
  if (no_transcript_.count(path)) return nullptr;
  std::vector<timeline::CaptionWord> words;
  if (!CaptionGenerator::read_words(transcript_file(QString::fromStdString(path)), words)) {
    no_transcript_.insert(path);
    return nullptr;
  }
  return &(transcripts_[path] = std::move(words));
}

timeline::Transcripts TimelineModel::known_transcripts() const {
  timeline::Transcripts known;
  for (const timeline::Clip& clip : project_.clips) {
    if (!has_sound(clip) || known.count(clip.path)) continue;
    if (const auto* words = transcript_for(clip.path)) known[clip.path] = *words;
  }
  return known;
}

const std::vector<timeline::TranscriptWord>& TimelineModel::transcript_words() const {
  if (words_stale_) {
    words_ = timeline::transcript_words(project_, known_transcripts());
    words_stale_ = false;
  }
  return words_;
}

QVariantList TimelineModel::transcript_word_list() const {
  QVariantList list;
  for (const timeline::TranscriptWord& word : transcript_words()) {
    list.append(QVariantMap{{QStringLiteral("text"), QString::fromStdString(word.text)},
                            {QStringLiteral("start"), static_cast<qint64>(word.start)},
                            {QStringLiteral("end"), static_cast<qint64>(word.end)},
                            {QStringLiteral("filler"), timeline::is_filler_word(word.text)}});
  }
  return list;
}

int TimelineModel::transcript_fillers() const {
  const auto& words = transcript_words();
  return static_cast<int>(std::count_if(words.begin(), words.end(), [](const timeline::TranscriptWord& word) { return timeline::is_filler_word(word.text); }));
}

int TimelineModel::transcript_pauses() const {
  return static_cast<int>(shown_pauses_.size());
}

int TimelineModel::transcript_missing() const {
  std::set<std::string> missing;
  for (const timeline::Clip& clip : project_.clips) {
    if (has_sound(clip) && !transcript_for(clip.path) && QFile::exists(QString::fromStdString(clip.path))) missing.insert(clip.path);
  }
  return static_cast<int>(missing.size());
}

int TimelineModel::transcriptWordAt(qint64 frame) const {
  const auto& words = transcript_words();
  // The last word that has started, while it is heard, or through a pause of up to a
  // second until the next word starts.
  const auto after = std::upper_bound(words.begin(), words.end(), frame, [](qint64 at, const timeline::TranscriptWord& word) { return at < word.start; });
  if (after == words.begin()) return -1;
  const auto place = static_cast<int>(after - words.begin()) - 1;
  const timeline::TranscriptWord& word = words[static_cast<size_t>(place)];
  const auto hold = static_cast<qint64>(std::llround(project_.fps));
  return frame < word.end || (after != words.end() && frame < word.end + hold) ? place : -1;
}

void TimelineModel::transcribeAll() {
  for (const timeline::Clip& clip : project_.clips) {
    const QString path = QString::fromStdString(clip.path);
    if (has_sound(clip) && !transcript_for(clip.path) && QFile::exists(path)) queue_transcript(path);
  }
}

void TimelineModel::queue_transcript(const QString& path) {
  if (!transcript_queue_.contains(path)) transcript_queue_.append(path);
  start_next_transcript();
  emit captionsChanged();
}

void TimelineModel::start_next_transcript() {
  if (captions_->state() == CaptionGenerator::State::Running || transcript_queue_.isEmpty()) return;
  const QString path = transcript_queue_.first();
  captions_->start(path, transcript_file(path));
}

void TimelineModel::on_transcript_finished(const QString& json_path) {
  const QString path = captions_->media_path();
  transcript_queue_.removeAll(path);
  std::vector<timeline::CaptionWord> words;
  if (CaptionGenerator::read_words(json_path, words)) {
    no_transcript_.erase(path.toStdString());
    transcripts_[path.toStdString()] = std::move(words);
  }
  words_stale_ = true;
  refresh_transcript();
  const timeline::Clip* waiting = timeline::find(project_, caption_clip_);
  if (waiting && QString::fromStdString(waiting->path) == path) {
    caption_clip_ = 0;
    apply_captions_file(json_path, waiting->id);
  }
  start_next_transcript();
  emit captionsChanged();
}

bool TimelineModel::use_transcript_file(const QString& media_path, const QString& json_path) {
  std::vector<timeline::CaptionWord> words;
  if (!CaptionGenerator::read_words(json_path, words)) return false;
  const QString kept = transcript_file(media_path);
  QDir().mkpath(QFileInfo(kept).absolutePath());
  QFile::remove(kept);
  if (!QFile::copy(json_path, kept)) return false;
  no_transcript_.erase(media_path.toStdString());
  transcripts_[media_path.toStdString()] = std::move(words);
  words_stale_ = true;
  refresh_transcript();
  return true;
}

qint64 TimelineModel::cut_time(const std::vector<timeline::FrameRange>& ranges) {
  if (ranges.empty() || in_gesture_ || in_effect_edit_) return 0;
  const timeline::Project before = project_;
  const qint64 removed = timeline::remove_time(project_, ranges);
  if (removed > 0) commit(before);
  return removed;
}

qint64 TimelineModel::removeTranscriptWords(const QVariantList& places) {
  std::vector<size_t> chosen;
  for (const QVariant& place : places) {
    const int value = place.toInt();
    if (value >= 0) chosen.push_back(static_cast<size_t>(value));
  }
  return cut_time(timeline::word_cuts(project_, transcript_words(), chosen));
}

qint64 TimelineModel::removeFillerWords() {
  const auto& words = transcript_words();
  std::vector<size_t> chosen;
  for (size_t i = 0; i < words.size(); ++i) {
    if (timeline::is_filler_word(words[i].text)) chosen.push_back(i);
  }
  return cut_time(timeline::word_cuts(project_, words, chosen));
}

qint64 TimelineModel::shortenPauses() {
  return cut_time(timeline::pause_cuts(project_, transcript_words()));
}

void TimelineModel::findBeats() {
  const timeline::Clip* clip = timeline::find(project_, selected_);
  if (!clip) return;
  const QString path = QString::fromStdString(clip->path);
  if (!has_sound(*clip) || !QFile::exists(path)) {
    set_error(QCoreApplication::translate("Vidz", "Beats can only be found in a clip that has sound and whose file can be found."));
    return;
  }
  beat_requests_.insert(path);
  // A result kept from before applies at once.
  if (beats_->status(path).state == DerivedMediaStore::State::Ready) apply_finished_beats();
  else beats_->request(path);
}

void TimelineModel::apply_finished_beats() {
  // A drag or slider in progress owns the project until it ends.
  if (beat_requests_.isEmpty() || in_gesture_ || in_effect_edit_) return;
  const timeline::Project before = project_;
  bool none_found = false;
  bool applied = false;
  for (const QString& path : QSet<QString>(beat_requests_)) {
    const DerivedMediaStore::Status status = beats_->status(path);
    if (status.state == DerivedMediaStore::State::Failed) {
      beat_requests_.remove(path);
      set_error(status.error);
      continue;
    }
    if (status.state != DerivedMediaStore::State::Ready) continue;
    beat_requests_.remove(path);
    double tempo = 0;
    std::vector<double> beats;
    if (!read_beats_file(status.mask_path, tempo, beats)) {
      QFile::remove(status.mask_path);
      set_error(QCoreApplication::translate("Vidz", "The beats could not be read. Try again."));
      continue;
    }
    none_found = none_found || beats.empty();
    applied = true;
    const std::string file = path.toStdString();
    for (timeline::Clip& clip : project_.clips) {
      if (clip.path != file || !has_sound(clip)) continue;
      clip.beats = beats;
      clip.tempo = tempo;
    }
  }
  if (!applied) return;
  if (none_found) set_error(QCoreApplication::translate("Vidz", "No steady beat was found in this clip."));
  commit(before, true);
}

void TimelineModel::clearBeats() {
  const timeline::Clip* clip = timeline::find(project_, selected_);
  if (!clip || clip->beats.empty()) return;
  const timeline::Project before = project_;
  for (timeline::Clip& each : project_.clips) {
    if (each.path == clip->path) {
      each.beats.clear();
      each.tempo = 0;
    }
  }
  commit(before, true);
}

int TimelineModel::cutToBeats(int every) {
  const timeline::Clip* clip = timeline::find(project_, selected_);
  if (!clip || clip->beats.empty()) return 0;
  std::vector<int64_t> targets;
  for (const int64_t id : selection_) {
    if (id != selected_) targets.push_back(id);
  }
  const timeline::Project before = project_;
  const int cuts = timeline::cut_to_beats(project_, selected_, targets, every);
  if (cuts == 0) {
    set_error(QCoreApplication::translate("Vidz", "Nothing was cut. Put video over this clip, or select the clips to cut along with it."));
    return 0;
  }
  commit(before);
  return cuts;
}

qint64 TimelineModel::snapPlayhead(qint64 frame, double pixels_per_frame) const {
  if (!snapping_ || pixels_per_frame <= 0) return frame;
  const auto threshold = static_cast<int64_t>(std::ceil(kSnapPixels / pixels_per_frame));
  return timeline::snap(project_, frame, -1, 0, threshold);
}

void TimelineModel::cancelCaptions() {
  transcript_queue_.clear();
  caption_clip_ = 0;
  captions_->cancel();
  emit captionsChanged();
}

int TimelineModel::apply_captions_file(const QString& json_path, qint64 clip_id) {
  std::vector<timeline::CaptionWord> words;
  if (!timeline::find(project_, clip_id) || !CaptionGenerator::read_words(json_path, words)) {
    set_error(QCoreApplication::translate("Vidz", "The captions could not be added, because the clip is gone or the words file is unreadable."));
    return 0;
  }
  const timeline::Project before = project_;
  const int added = timeline::add_captions(project_, clip_id, timeline::group_captions(words));
  if (added == 0) {
    set_error(words.empty() ? QCoreApplication::translate("Vidz", "No speech was found in this clip.")
                            : QCoreApplication::translate("Vidz", "No video track has room for captions over this clip. Free the top track and try again."));
    return 0;
  }
  commit(before);
  return added;
}

bool TimelineModel::relinkSelected(const QUrl& url) {
  const timeline::Clip* clip = timeline::find(project_, selected_);
  const QFileInfo file(url.toLocalFile());
  if (!clip || !file.isFile()) return false;
  const std::string old_path = clip->path;
  const std::string new_path = QDir::toNativeSeparators(file.absoluteFilePath()).toStdString();
  const timeline::Project before = project_;
  for (timeline::Clip& each : project_.clips) {
    if (each.path == old_path) each.path = new_path;
  }
  media_bin_.addPath(file.absoluteFilePath());
  commit(before);
  request_needed_copies();
  request_needed_masks();
  return true;
}

timeline::Project TimelineModel::playable_project(bool for_export) const {
  // Missing media shows as a gap instead of stopping the whole edit from playing.
  timeline::Project available = project_;
  std::erase_if(available.clips, [](const timeline::Clip& clip) {
    return !clip.path.empty() && !QFile::exists(QString::fromStdString(clip.path));
  });
  std::erase_if(available.clips, [&](timeline::Clip& clip) {
    if (clip.kind != timeline::ClipKind::Video) return false;
    const QString path = QString::fromStdString(clip.path);
    const bool required = format_needs_copy(path);
    const MaskManager::Status copy = copies_->status(path);
    const bool ready = copy.state == MaskManager::State::Ready;
    if (ready && (required || !for_export)) clip.playback_path = QDir::toNativeSeparators(copy.mask_path).toStdString();
    // Until its copy exists, a clip the GPU can't decode has nothing it can show.
    return required && !ready;
  });
  // An enhanced clip plays its own sound until the cleaned sound has finished.
  for (timeline::Clip& clip : available.clips) {
    if (clip.effects.enhance.empty()) continue;
    const QString key = sound_key(clip);
    if (key.isEmpty()) continue;
    const MaskManager::Status status = sounds_->status(key);
    if (status.state != MaskManager::State::Ready) continue;
    auto gain = original_gains_.find(status.mask_path);
    if (gain == original_gains_.end()) gain = original_gains_.insert(status.mask_path, sound::original_gain(status.mask_path));
    clip.original_gain = gain.value();
    if (hear_original_ && !for_export) {
      // Both halves of any blend are then the original, at the cleaned sound's loudness.
      clip.sound_path = clip.path;
      clip.sound_gain = clip.original_gain;
    } else {
      clip.sound_path = QDir::toNativeSeparators(status.mask_path).toStdString();
    }
  }
  // A clip shows its normal picture until its background mask has finished.
  for (timeline::Clip& clip : available.clips) {
    if (!clip.effects.remove_background) continue;
    const MaskManager::Status status = masks_->status(QString::fromStdString(clip.path));
    if (status.state == MaskManager::State::Ready) clip.mask_path = QDir::toNativeSeparators(status.mask_path).toStdString();
  }
  return available;
}

bool TimelineModel::masks_pending() const {
  for (const timeline::Clip& clip : project_.clips) {
    if (!clip.effects.remove_background) continue;
    const MaskManager::State state = masks_->status(QString::fromStdString(clip.path)).state;
    if (state == MaskManager::State::Waiting || state == MaskManager::State::Processing) return true;
  }
  return false;
}

void TimelineModel::request_needed_masks() {
  for (const timeline::Clip& clip : project_.clips) {
    if (clip.effects.remove_background && !clip.path.empty() && QFile::exists(QString::fromStdString(clip.path))) {
      masks_->request(QString::fromStdString(clip.path));
    }
  }
}

QJsonObject TimelineModel::sound_preset(const QString& name) const {
  for (const QJsonValue& value : sound_presets_) {
    const QJsonObject preset = value.toObject();
    if (preset.value(QStringLiteral("name")).toString() == name) return preset;
  }
  return {};
}

QJsonObject TimelineModel::clip_sound_preset(const timeline::Clip& clip) const {
  if (clip.effects.enhance.empty()) return {};
  const QJsonObject base = sound_preset(QString::fromStdString(clip.effects.enhance));
  if (base.isEmpty()) return {};
  return sound::adjusted_preset(base, clip.effects.enhance_noise, clip.effects.enhance_clarity, clip.effects.enhance_warmth);
}

QString TimelineModel::sound_key(const timeline::Clip& clip) const {
  if (!has_sound(clip) || clip.path.empty()) return {};
  const QJsonObject preset = clip_sound_preset(clip);
  if (preset.isEmpty()) return {};
  return DerivedMediaStore::variant_key(QString::fromStdString(clip.path), sound::preset_hash(preset));
}

void TimelineModel::request_needed_sounds() {
  if (!sounds_) return;
  QSet<QString> needed;
  for (const timeline::Clip& clip : project_.clips) {
    const QString key = sound_key(clip);
    if (key.isEmpty() || !QFile::exists(QString::fromStdString(clip.path))) continue;
    needed.insert(key);
    if (sound_requests_.contains(key) && sounds_->status(key).state != MaskManager::State::None) continue;
    // The job reads the preset from a file named by its hash.
    QString media;
    QString hash;
    DerivedMediaStore::split_key(key, media, hash);
    const QString preset_file = data_directory_ + QStringLiteral("/enhanced/") + hash + QStringLiteral(".preset.json");
    if (!QFile::exists(preset_file)) {
      QSaveFile file(preset_file);
      if (!file.open(QIODevice::WriteOnly)) continue;
      file.write(QJsonDocument(clip_sound_preset(clip)).toJson());
      if (!file.commit()) continue;
    }
    sound_requests_.insert(key);
    sounds_->request(key);
  }
  // Work nobody needs any more, such as a preset clicked past, stops.
  for (auto it = sound_requests_.begin(); it != sound_requests_.end();) {
    if (needed.contains(*it)) {
      ++it;
      continue;
    }
    const MaskManager::State state = sounds_->status(*it).state;
    if (state == MaskManager::State::Waiting || state == MaskManager::State::Processing) sounds_->cancel(*it);
    it = sound_requests_.erase(it);
  }
}

void TimelineModel::load_sound_presets() {
  if (preset_loader_.joinable()) return;
  const QString directory = data_directory_ + QStringLiteral("/sound_presets");
  QPointer<TimelineModel> self(this);
  preset_loader_ = std::thread([this, self, directory] {
    QJsonArray presets;
    QString error;
    try {
      presets = sound::list_presets(directory);
    } catch (const std::exception& failure) {
      error = QString::fromUtf8(failure.what());
    }
    QMetaObject::invokeMethod(this, [this, self, presets, error] {
      if (!self) return;
      if (sound_presets_loaded_) return;  // Tests may have set presets already.
      sound_presets_ = presets;
      sound_preset_error_ = error;
      sound_presets_loaded_ = error.isEmpty();
      emit soundPresetsChanged();
      emit selectedPropertiesChanged();
      request_needed_sounds();
      emit sequenceChanged();
    }, Qt::QueuedConnection);
  });
}

void TimelineModel::use_sound_presets(const QJsonArray& presets) {
  sound_presets_ = presets;
  sound_preset_error_.clear();
  sound_presets_loaded_ = true;
  emit soundPresetsChanged();
  emit selectedPropertiesChanged();
  request_needed_sounds();
}

QVariantList TimelineModel::sound_preset_list() const {
  QVariantList list;
  for (const QJsonValue& value : sound_presets_) {
    const QJsonObject preset = value.toObject();
    list.append(QVariantMap{{QStringLiteral("name"), preset.value(QStringLiteral("name")).toString()},
                            {QStringLiteral("builtIn"), preset.value(QStringLiteral("built_in")).toBool()}});
  }
  return list;
}

void TimelineModel::set_hear_original(bool enabled) {
  if (hear_original_ == enabled) return;
  hear_original_ = enabled;
  emit optionsChanged();
  emit sequenceChanged();
}

QString TimelineModel::saveSoundPreset(const QString& name) {
  auto found = std::find_if(project_.clips.begin(), project_.clips.end(), [&](const timeline::Clip& clip) { return clip.id == selected_; });
  if (found == project_.clips.end()) return {};
  const QJsonObject preset = clip_sound_preset(*found);
  if (preset.isEmpty()) return QCoreApplication::translate("Vidz", "Choose a preset first.");
  const QString trimmed = name.trimmed();
  const QJsonObject existing = sound_preset(trimmed);
  if (!existing.isEmpty() && existing.value(QStringLiteral("built_in")).toBool()) {
    return QCoreApplication::translate("Vidz", "A built-in preset already has that name. Choose another.");
  }
  const QString error = sound::save_preset(data_directory_ + QStringLiteral("/sound_presets"), trimmed, preset);
  if (!error.isEmpty()) return error;
  QJsonObject saved = preset;
  saved.insert(QStringLiteral("name"), trimmed);
  saved.insert(QStringLiteral("built_in"), false);
  bool replaced = false;
  for (qsizetype i = 0; i < sound_presets_.size(); ++i) {
    if (sound_presets_.at(i).toObject().value(QStringLiteral("name")).toString() == trimmed) {
      sound_presets_.replace(i, saved);
      replaced = true;
    }
  }
  if (!replaced) sound_presets_.append(saved);
  emit soundPresetsChanged();
  const timeline::Project before = project_;
  found->effects.enhance = trimmed.toStdString();
  found->effects.enhance_noise = -1;
  found->effects.enhance_clarity = 0;
  found->effects.enhance_warmth = 0;
  commit(before);
  return {};
}

void TimelineModel::cancel_unneeded_mask(const QString& path) {
  const bool still_needed = std::any_of(project_.clips.begin(), project_.clips.end(), [&](const timeline::Clip& clip) {
    return clip.effects.remove_background && QString::fromStdString(clip.path) == path;
  });
  if (!still_needed) masks_->cancel(path);
}

QVariantMap TimelineModel::selected_properties() const {
  const timeline::Clip* clip = timeline::find(project_, selected_);
  if (!clip) return {};
  // Animated properties show their value at the playhead.
  const int64_t offset = keyframe_offset(*clip);
  const timeline::Effects effects = timeline::effects_at(clip->effects, offset);
  const auto seconds = [&](int64_t frames) { return static_cast<double>(frames) / project_.fps; };
  QVariantMap map{{QStringLiteral("kind"), kind_name(clip->kind)},
                  {QStringLiteral("hasAudio"), clip->has_audio},
                  {QStringLiteral("x"), effects.x},
                  {QStringLiteral("y"), effects.y},
                  {QStringLiteral("scale"), effects.scale},
                  {QStringLiteral("rotation"), effects.rotation},
                  {QStringLiteral("opacity"), effects.opacity},
                  {QStringLiteral("speed"), effects.speed},
                  {QStringLiteral("canChangeSpeed"), clip->kind == timeline::ClipKind::Video || clip->kind == timeline::ClipKind::Audio},
                  {QStringLiteral("brightness"), effects.brightness},
                  {QStringLiteral("contrast"), effects.contrast},
                  {QStringLiteral("saturation"), effects.saturation},
                  {QStringLiteral("temperature"), effects.temperature},
                  {QStringLiteral("volume"), effects.volume},
                  {QStringLiteral("fadeIn"), seconds(effects.fade_in)},
                  {QStringLiteral("fadeOut"), seconds(effects.fade_out)},
                  {QStringLiteral("dissolveIn"), seconds(effects.dissolve_in)},
                  {QStringLiteral("transition"), QString::fromStdString(timeline::transition_catalogue()[static_cast<size_t>(timeline::transition_index(effects.transition))].id)},
                  {QStringLiteral("blend"), QString::fromStdString(timeline::blend_catalogue()[static_cast<size_t>(timeline::blend_index(effects.blend))].id)},
                  {QStringLiteral("clipSeconds"), seconds(clip->duration)},
                  {QStringLiteral("canDissolve"), timeline::dissolve_source(project_, *clip) != nullptr},
                  {QStringLiteral("text"), QString::fromStdString(clip->text.text)},
                  {QStringLiteral("textSize"), clip->text.size},
                  {QStringLiteral("textColor"), QString::fromStdString(clip->text.color)},
                  {QStringLiteral("textCaption"), clip->text.caption},
                  {QStringLiteral("textHasWords"), !clip->text.words.empty()},
                  {QStringLiteral("textWordsMatch"), clip->text.words.size() == timeline::count_words(clip->text.text)},
                  {QStringLiteral("textHighlight"), clip->text.highlight},
                  {QStringLiteral("textHighlightColor"), QString::fromStdString(clip->text.highlight_color)},
                  {QStringLiteral("removeBackground"), effects.remove_background},
                  {QStringLiteral("edgeTighten"), effects.edge_tighten},
                  {QStringLiteral("backgroundColor"), QString::fromStdString(effects.background_color)}};
  QVariantList stack;
  for (const timeline::Effect& effect : effects.fx) {
    const timeline::EffectInfo* info = timeline::effect_info(effect.id);
    if (!info) continue;
    QVariantList params;
    for (const timeline::EffectParam& param : info->params) {
      params.append(QVariantMap{{QStringLiteral("name"), QString::fromLatin1(param.name)},
                                {QStringLiteral("label"), QCoreApplication::translate("Vidz", param.label)},
                                {QStringLiteral("min"), param.min},
                                {QStringLiteral("max"), param.max},
                                {QStringLiteral("def"), param.def},
                                {QStringLiteral("value"), timeline::effect_value(effect, param.name)}});
    }
    stack.append(QVariantMap{{QStringLiteral("id"), QString::fromLatin1(info->id)},
                             {QStringLiteral("label"), QCoreApplication::translate("Vidz", info->label)},
                             {QStringLiteral("params"), params}});
  }
  map.insert(QStringLiteral("fx"), stack);
  // Which properties are animated, whether each has a keyframe at the playhead, the
  // easing that applies there, and every keyframe frame inside the clip for the timeline.
  QVariantMap animated;
  QVariantMap keyed;
  QString easing;
  std::set<int64_t> marks;
  for (const auto& [property, keys] : clip->effects.keyframes) {
    const QString name = QString::fromStdString(property);
    animated.insert(name, true);
    bool on_key = false;
    const timeline::Keyframe* governing = nullptr;
    for (const timeline::Keyframe& key : keys) {
      if (key.frame <= offset) governing = &key;
      if (key.frame == offset) on_key = true;
      if (key.frame >= 0 && key.frame < clip->duration) marks.insert(key.frame);
    }
    keyed.insert(name, on_key);
    if (governing && (easing.isEmpty() || on_key)) easing = QString::fromLatin1(timeline::easing_name(governing->easing));
  }
  QVariantList mark_list;
  for (const int64_t mark : marks) mark_list.append(static_cast<double>(mark));
  map.insert(QStringLiteral("animated"), animated);
  map.insert(QStringLiteral("keyed"), keyed);
  map.insert(QStringLiteral("easing"), easing);
  map.insert(QStringLiteral("keyframeFrames"), mark_list);
  map.insert(QStringLiteral("hasPreviousKeyframe"), timeline::adjacent_keyframe(project_, clip->id, clip->start + offset, false) >= 0);
  map.insert(QStringLiteral("hasNextKeyframe"), timeline::adjacent_keyframe(project_, clip->id, clip->start + offset, true) >= 0);
  const QSizeF box = box_size(*clip);
  map.insert(QStringLiteral("boxWidth"), box.width());
  map.insert(QStringLiteral("boxHeight"), box.height());
  map.insert(QStringLiteral("fillScale"), fill_scale(*clip));
  map.insert(QStringLiteral("startFrame"), static_cast<double>(clip->start));
  map.insert(QStringLiteral("durationFrames"), static_cast<double>(clip->duration));
  const MaskManager::Status mask = masks_->status(QString::fromStdString(clip->path));
  const auto state_name = [&] {
    switch (mask.state) {
      case MaskManager::State::Waiting:
        return QStringLiteral("waiting");
      case MaskManager::State::Processing:
        return QStringLiteral("processing");
      case MaskManager::State::Ready:
        return QStringLiteral("ready");
      case MaskManager::State::Failed:
        return QStringLiteral("failed");
      case MaskManager::State::None:
        break;
    }
    return QStringLiteral("none");
  };
  map.insert(QStringLiteral("maskState"), state_name());
  map.insert(QStringLiteral("maskProgress"), mask.progress);
  map.insert(QStringLiteral("maskSecondsLeft"), mask.seconds_left);
  map.insert(QStringLiteral("maskError"), mask.error);
  const MaskManager::Status copy = copies_->status(QString::fromStdString(clip->path));
  map.insert(QStringLiteral("copyState"), copy.state == MaskManager::State::Ready        ? QStringLiteral("ready")
                                          : copy.state == MaskManager::State::Failed     ? QStringLiteral("failed")
                                          : copy.state == MaskManager::State::Processing ? QStringLiteral("processing")
                                          : copy.state == MaskManager::State::Waiting    ? QStringLiteral("waiting")
                                                                                         : QStringLiteral("none"));
  map.insert(QStringLiteral("copyProgress"), copy.progress);
  map.insert(QStringLiteral("copyError"), copy.error);
  map.insert(QStringLiteral("offline"), !clip->path.empty() && !QFile::exists(QString::fromStdString(clip->path)));
  // Beats: whether they can be found, how the search is going, and what was found. The
  // tempo shown is as heard, so it follows the clip's speed at the playhead.
  const MaskManager::Status beat_search = beats_->status(QString::fromStdString(clip->path));
  const bool searching = beat_requests_.contains(QString::fromStdString(clip->path));
  map.insert(QStringLiteral("canFindBeats"), has_sound(*clip));
  map.insert(QStringLiteral("beatState"), !searching                                                    ? QStringLiteral("none")
                                          : beat_search.state == MaskManager::State::Processing ? QStringLiteral("processing")
                                          : beat_search.state == MaskManager::State::Waiting    ? QStringLiteral("waiting")
                                                                                                : QStringLiteral("none"));
  map.insert(QStringLiteral("beatProgress"), beat_search.progress);
  map.insert(QStringLiteral("hasBeats"), !clip->beats.empty());
  map.insert(QStringLiteral("beatCount"), static_cast<int>(timeline::beat_frames(project_, *clip).size()));
  map.insert(QStringLiteral("tempo"), clip->tempo * effects.speed);
  map.insert(QStringLiteral("beatCutTargets"), static_cast<int>(selection_.size()) - (isSelected(clip->id) ? 1 : 0));
  // Enhance voice: the preset, its adjustments as the sliders show them, and the cleaned
  // sound's progress. "missing" means the preset no longer exists (or presets are not read yet).
  const QString preset_name = QString::fromStdString(clip->effects.enhance);
  const QJsonObject base = sound_preset(preset_name);
  map.insert(QStringLiteral("canEnhance"), has_sound(*clip));
  map.insert(QStringLiteral("enhance"), preset_name);
  map.insert(QStringLiteral("enhanceStrength"), clip->effects.enhance_strength);
  map.insert(QStringLiteral("enhanceNoise"), clip->effects.enhance_noise >= 0 ? clip->effects.enhance_noise : sound::preset_noise(base));
  map.insert(QStringLiteral("enhanceClarity"), clip->effects.enhance_clarity);
  map.insert(QStringLiteral("enhanceWarmth"), clip->effects.enhance_warmth);
  map.insert(QStringLiteral("enhanceAdjusted"), clip->effects.enhance_noise >= 0 || clip->effects.enhance_clarity != 0 || clip->effects.enhance_warmth != 0);
  QString enhance_state = QStringLiteral("none");
  MaskManager::Status sound_status;
  if (!preset_name.isEmpty()) {
    const QString key = sound_key(*clip);
    if (key.isEmpty()) enhance_state = QStringLiteral("missing");
    else {
      sound_status = sounds_->status(key);
      switch (sound_status.state) {
        case MaskManager::State::Waiting: enhance_state = QStringLiteral("waiting"); break;
        case MaskManager::State::Processing: enhance_state = QStringLiteral("processing"); break;
        case MaskManager::State::Ready: enhance_state = QStringLiteral("ready"); break;
        case MaskManager::State::Failed: enhance_state = QStringLiteral("failed"); break;
        case MaskManager::State::None: enhance_state = QStringLiteral("waiting"); break;
      }
    }
  }
  map.insert(QStringLiteral("enhanceState"), enhance_state);
  map.insert(QStringLiteral("enhanceProgress"), sound_status.progress);
  map.insert(QStringLiteral("enhanceSecondsLeft"), sound_status.seconds_left);
  map.insert(QStringLiteral("enhanceError"), sound_status.error);
  return map;
}

bool TimelineModel::addText(qint64 at_frame) {
  const timeline::Project before = project_;
  timeline::TextStyle style;
  style.text = "Your text";
  const auto duration = static_cast<int64_t>(std::llround(5 * project_.fps));
  // On the highest track with room at the playhead, so text sits above the video
  // and appears right where it was asked for.
  int track = project_.video_tracks - 1;
  for (int candidate = project_.video_tracks - 1; candidate >= 0; --candidate) {
    const bool occupied = std::any_of(project_.clips.begin(), project_.clips.end(), [&](const timeline::Clip& clip) {
      return clip.track == candidate && clip.start <= at_frame && at_frame < clip.start + clip.duration;
    });
    if (!occupied) {
      track = candidate;
      break;
    }
  }
  const int64_t id = timeline::add_text(project_, track, style, duration, at_frame);
  if (id == 0) return false;
  commit(before);
  select(id);
  return true;
}

void TimelineModel::beginEffectEdit() {
  effect_base_ = project_;
  in_effect_edit_ = true;
  effect_edit_is_timing_ = false;
}

void TimelineModel::setSelectedProperty(const QString& name, const QVariant& value) {
  auto found = std::find_if(project_.clips.begin(), project_.clips.end(), [&](const timeline::Clip& clip) { return clip.id == selected_; });
  if (found == project_.clips.end()) return;
  const timeline::Project before = project_;
  timeline::Effects& effects = found->effects;
  const double number = value.toDouble();
  const auto to_frames = [&](double seconds) {
    return std::clamp<int64_t>(std::llround(seconds * project_.fps), 0, found->duration);
  };
  if (name == QStringLiteral("speed")) {
    if (found->kind != timeline::ClipKind::Video && found->kind != timeline::ClipKind::Audio) return;
    const int64_t id = found->id;
    set_look_value(*found, "speed", number);
    // A drag keeps the stretch of source the clip had when it began.
    refit_to_source(id, in_effect_edit_ ? effect_base_ : before);
  } else if (timeline::property_field(effects, name.toStdString())) set_look_value(*found, name.toStdString(), number);
  else if (name == QStringLiteral("brightness")) effects.brightness = number;
  else if (name == QStringLiteral("contrast")) effects.contrast = number;
  else if (name == QStringLiteral("saturation")) effects.saturation = number;
  else if (name == QStringLiteral("temperature")) effects.temperature = number;
  else if (name == QStringLiteral("volume")) effects.volume = number;
  else if (name == QStringLiteral("fadeIn")) effects.fade_in = to_frames(number);
  else if (name == QStringLiteral("fadeOut")) effects.fade_out = to_frames(number);
  else if (name == QStringLiteral("dissolveIn")) effects.dissolve_in = to_frames(number);
  else if (name == QStringLiteral("transition")) effects.transition = timeline::normalized_transition(value.toString().toStdString());
  else if (name == QStringLiteral("blend")) effects.blend = timeline::normalized_blend(value.toString().toStdString());
  else if (name == QStringLiteral("text")) found->text.text = value.toString().toStdString();
  else if (name == QStringLiteral("textSize")) found->text.size = number;
  else if (name == QStringLiteral("textColor")) found->text.color = value.toString().toStdString();
  else if (name == QStringLiteral("textHighlight")) found->text.highlight = value.toBool();
  else if (name == QStringLiteral("textHighlightColor")) found->text.highlight_color = value.toString().toStdString();
  else if (name == QStringLiteral("edgeTighten")) effects.edge_tighten = number;
  else if (name == QStringLiteral("backgroundColor")) effects.background_color = value.toString().toStdString();
  else if (name == QStringLiteral("enhance")) {
    effects.enhance = value.toString().toStdString();
    // Choosing a preset again retries it if it failed before.
    const QString key = sound_key(*found);
    if (!key.isEmpty() && sounds_->status(key).state == MaskManager::State::Failed) sound_requests_.remove(key);
  } else if (name == QStringLiteral("enhanceStrength")) effects.enhance_strength = std::clamp(number, 0.0, 1.0);
  else if (name == QStringLiteral("enhanceNoise")) effects.enhance_noise = number < 0 ? -1 : std::clamp(number, 0.0, 1.0);
  else if (name == QStringLiteral("enhanceClarity")) effects.enhance_clarity = std::clamp(number, -12.0, 12.0);
  else if (name == QStringLiteral("enhanceWarmth")) effects.enhance_warmth = std::clamp(number, -12.0, 12.0);
  else if (name == QStringLiteral("removeBackground")) {
    effects.remove_background = value.toBool();
    const QString path = QString::fromStdString(found->path);
    if (effects.remove_background) masks_->request(path);
    else cancel_unneeded_mask(path);
  } else return;

  // Changes to sound or to which clips show at a time need the player to resync.
  const bool timing = name == QStringLiteral("volume") || name == QStringLiteral("dissolveIn") ||
                      name == QStringLiteral("fadeIn") || name == QStringLiteral("fadeOut") ||
                      name == QStringLiteral("removeBackground") || name == QStringLiteral("speed") ||
                      name.startsWith(QStringLiteral("enhance"));
  if (in_effect_edit_) {
    effect_edit_is_timing_ = effect_edit_is_timing_ || timing;
    emit dataChanged(index(0), index(rowCount() - 1), {NameRole, BeatsRole});
    emit selectedPropertiesChanged();
    emit effectsChanged();
    return;
  }
  commit(before, !timing);
}

void TimelineModel::endEffectEdit() {
  if (!in_effect_edit_) return;
  in_effect_edit_ = false;
  commit(effect_base_, !effect_edit_is_timing_);
  apply_finished_beats();
}

void TimelineModel::resetSelectedLook() {
  auto found = std::find_if(project_.clips.begin(), project_.clips.end(), [&](const timeline::Clip& clip) { return clip.id == selected_; });
  if (found == project_.clips.end()) return;
  const timeline::Project before = project_;
  found->effects = {};
  commit(before);
}

void TimelineModel::finish_look_change(const timeline::Project& before) {
  if (in_effect_edit_) {
    emit dataChanged(index(0), index(rowCount() - 1), {NameRole});
    emit selectedPropertiesChanged();
    emit effectsChanged();
    return;
  }
  commit(before, true);
}

void TimelineModel::addEffect(const QString& effect_id) {
  const timeline::Project before = project_;
  if (timeline::add_effect(project_, selected_, effect_id.toStdString())) finish_look_change(before);
}

void TimelineModel::removeEffect(int index) {
  if (index < 0) return;
  const timeline::Project before = project_;
  if (timeline::remove_effect(project_, selected_, static_cast<size_t>(index))) finish_look_change(before);
}

void TimelineModel::moveEffect(int index, int delta) {
  if (index < 0) return;
  const timeline::Project before = project_;
  if (timeline::move_effect(project_, selected_, static_cast<size_t>(index), delta)) finish_look_change(before);
}

void TimelineModel::setEffectParam(int index, const QString& name, double value) {
  if (index < 0) return;
  const timeline::Project before = project_;
  if (timeline::set_effect_param(project_, selected_, static_cast<size_t>(index), name.toStdString(), value)) {
    finish_look_change(before);
  }
}

QVariantList TimelineModel::transitionCatalogue() const {
  QVariantList list;
  for (const timeline::TransitionInfo& info : timeline::transition_catalogue()) {
    list.append(QVariantMap{{QStringLiteral("id"), QString::fromLatin1(info.id)}, {QStringLiteral("label"), QCoreApplication::translate("Vidz", info.label)}});
  }
  return list;
}

QVariantList TimelineModel::blendCatalogue() const {
  QVariantList list;
  for (const timeline::BlendInfo& info : timeline::blend_catalogue()) {
    list.append(QVariantMap{{QStringLiteral("id"), QString::fromLatin1(info.id)}, {QStringLiteral("label"), QCoreApplication::translate("Vidz", info.label)}});
  }
  return list;
}

QVariantList TimelineModel::effectCatalogue() const {
  QVariantList list;
  for (const timeline::EffectInfo& info : timeline::effect_catalogue()) {
    QVariantList params;
    for (const timeline::EffectParam& param : info.params) {
      params.append(QVariantMap{{QStringLiteral("name"), QString::fromLatin1(param.name)},
                                {QStringLiteral("label"), QCoreApplication::translate("Vidz", param.label)},
                                {QStringLiteral("min"), param.min},
                                {QStringLiteral("max"), param.max},
                                {QStringLiteral("def"), param.def}});
    }
    list.append(QVariantMap{{QStringLiteral("id"), QString::fromLatin1(info.id)},
                            {QStringLiteral("label"), QCoreApplication::translate("Vidz", info.label)},
                            {QStringLiteral("params"), params}});
  }
  return list;
}

void TimelineModel::select(qint64 id) {
  const bool only_this = id == 0 ? selection_.empty() : selection_.size() == 1 && selection_.front() == id;
  if (selected_ == id && only_this) return;
  selected_ = id;
  selection_.clear();
  if (id != 0) selection_.push_back(id);
  ++selection_revision_;
  emit selectionChanged();
  emit selectedPropertiesChanged();
}

bool TimelineModel::isSelected(qint64 id) const {
  return std::find(selection_.begin(), selection_.end(), id) != selection_.end();
}

void TimelineModel::toggleSelected(qint64 id) {
  auto found = std::find(selection_.begin(), selection_.end(), id);
  if (found != selection_.end()) {
    selection_.erase(found);
    if (selected_ == id) selected_ = selection_.empty() ? 0 : selection_.back();
  } else {
    selection_.push_back(id);
    selected_ = id;
  }
  ++selection_revision_;
  emit selectionChanged();
  emit selectedPropertiesChanged();
}

void TimelineModel::focusSelected(qint64 id) {
  if (selected_ == id) return;
  selected_ = id;
  ++selection_revision_;
  emit selectionChanged();
  emit selectedPropertiesChanged();
}

void TimelineModel::selectInArea(qint64 first_frame, qint64 last_frame, const QVariantList& tracks, bool add) {
  if (!add) selection_.clear();
  for (const timeline::Clip& clip : project_.clips) {
    if (!tracks.contains(clip.track) || clip.start > last_frame || clip.start + clip.duration <= first_frame) continue;
    if (std::find(selection_.begin(), selection_.end(), clip.id) == selection_.end()) selection_.push_back(clip.id);
  }
  selected_ = selection_.empty() ? 0 : selection_.back();
  ++selection_revision_;
  emit selectionChanged();
  emit selectedPropertiesChanged();
}

void TimelineModel::setAspectRatio(int width_part, int height_part) {
  const timeline::Project before = project_;
  timeline::set_aspect(project_, width_part, height_part);
  if (project_.width == before.width && project_.height == before.height &&
      project_.aspect_width == before.aspect_width && project_.aspect_height == before.aspect_height) {
    return;
  }
  commit(before);
}

QSizeF TimelineModel::box_size(const timeline::Clip& clip) const {
  if (clip.kind == timeline::ClipKind::Text) {
    // Text is drawn centred on the whole picture, so estimate the space its words take.
    const double wide = static_cast<double>(clip.text.text.size()) * clip.text.size * 0.55 * project_.height / project_.width;
    return QSizeF(std::clamp(wide, 0.02, 1.0), std::clamp(clip.text.size * 1.4, 0.02, 1.0));
  }
  const QSize media = media_bin_.sizeFor(QString::fromStdString(clip.path));
  if (media.isEmpty()) return QSizeF(1, 1);
  const double fit = std::min(static_cast<double>(project_.width) / media.width(), static_cast<double>(project_.height) / media.height());
  return QSizeF(media.width() * fit / project_.width, media.height() * fit / project_.height);
}

qint64 TimelineModel::clipAtPoint(qint64 frame, double x, double y) const {
  const auto contains = [&](const timeline::Clip& clip) {
    const timeline::Effects effects = timeline::effects_at(clip.effects, frame - clip.start);
    const double across = (x - 0.5 - effects.x) * project_.width;
    const double down = (y - 0.5 - effects.y) * project_.height;
    // Turn the point back by the clip's rotation, so the box can be treated as upright.
    const double angle = -effects.rotation * 3.14159265358979323846 / 180.0;
    const double along_width = across * std::cos(angle) - down * std::sin(angle);
    const double along_height = across * std::sin(angle) + down * std::cos(angle);
    const QSizeF box = box_size(clip);
    return std::abs(along_width) <= box.width() * effects.scale * project_.width / 2 &&
           std::abs(along_height) <= box.height() * effects.scale * project_.height / 2;
  };
  const std::vector<timeline::Layer> layers = timeline::layers_at(project_, frame);
  for (const timeline::Layer& layer : layers) {
    if (layer.clip_id == selected_ && contains(*timeline::find(project_, layer.clip_id))) return selected_;
  }
  for (auto layer = layers.rbegin(); layer != layers.rend(); ++layer) {
    if (contains(*timeline::find(project_, layer->clip_id))) return layer->clip_id;
  }
  return 0;
}

double TimelineModel::fill_scale(const timeline::Clip& clip) const {
  // A tilted picture has no single size that covers the frame exactly.
  if (timeline::effects_at(clip.effects, keyframe_offset(clip)).rotation != 0 || clip.path.empty() || clip.kind == timeline::ClipKind::Audio) return 0;
  const QSize media = media_bin_.sizeFor(QString::fromStdString(clip.path));
  if (media.isEmpty()) return 0;
  const double across = static_cast<double>(project_.width) / media.width();
  const double down = static_cast<double>(project_.height) / media.height();
  // Clips are normally fitted inside the picture, so scale is relative to that.
  return std::max(across, down) / std::min(across, down);
}

double TimelineModel::magneticScale(double requested) const {
  const timeline::Clip* clip = timeline::find(project_, selected_);
  return clip ? timeline::magnetic_scale(requested, fill_scale(*clip)) : requested;
}

void TimelineModel::fillSelected() {
  auto found = std::find_if(project_.clips.begin(), project_.clips.end(), [&](const timeline::Clip& clip) { return clip.id == selected_; });
  if (found == project_.clips.end()) return;
  // Fill frame also straightens the clip, since it can't cover exactly when tilted.
  timeline::Clip straight = *found;
  straight.effects.keyframes.clear();
  straight.effects.rotation = 0;
  const double fill = fill_scale(straight);
  if (fill <= 0) return;
  const timeline::Project before = project_;
  set_look_value(*found, "rotation", 0);
  set_look_value(*found, "scale", fill);
  set_look_value(*found, "x", 0);
  set_look_value(*found, "y", 0);
  commit(before, true);
}

int64_t TimelineModel::keyframe_offset(const timeline::Clip& clip) const {
  return std::clamp<int64_t>(playhead_hint_ - clip.start, 0, std::max<int64_t>(0, clip.duration - 1));
}

void TimelineModel::set_look_value(timeline::Clip& clip, const std::string& property, double value) {
  // An animated property takes the change as a keyframe at the playhead.
  if (clip.effects.keyframes.count(property)) {
    timeline::set_keyframe(project_, clip.id, property, clip.start + keyframe_offset(clip), value);
  } else if (double* field = timeline::property_field(clip.effects, property)) {
    *field = timeline::clamp_property(property, value);
  }
}

void TimelineModel::refit_to_source(int64_t clip_id, const timeline::Project& base) {
  const timeline::Clip* original = timeline::find(base, clip_id);
  if (original) timeline::fit_to_source(project_, clip_id, timeline::source_span(base, *original), ripple_);
}

void TimelineModel::setPlayheadHint(qint64 frame) {
  if (frame == playhead_hint_) return;
  playhead_hint_ = frame;
  // Animated values and keyframe buttons follow the playhead.
  const timeline::Clip* clip = timeline::find(project_, selected_);
  if (clip && !clip->effects.keyframes.empty()) emit selectedPropertiesChanged();
}

void TimelineModel::toggleKeyframe(const QString& name) {
  const timeline::Clip* clip = timeline::find(project_, selected_);
  const std::string property = name.toStdString();
  if (!clip || !timeline::property_field(clip->effects, property)) return;
  const timeline::Project before = project_;
  const int64_t offset = keyframe_offset(*clip);
  const int64_t frame = clip->start + offset;
  if (!timeline::remove_keyframe(project_, clip->id, property, frame)) {
    const double value = *timeline::property_field(timeline::effects_at(clip->effects, offset), property);
    timeline::set_keyframe(project_, selected_, property, frame, value);
  }
  // Speed keyframes change how long the clip takes to play its source.
  const bool speed = property == "speed";
  if (speed) refit_to_source(selected_, before);
  commit(before, !speed);
}

void TimelineModel::setKeyframeEasing(const QString& easing_name) {
  const timeline::Clip* clip = timeline::find(project_, selected_);
  if (!clip) return;
  const timeline::Project before = project_;
  const timeline::Easing easing = timeline::easing_from_name(easing_name.toStdString());
  const int64_t frame = clip->start + keyframe_offset(*clip);
  bool changed = false;
  for (const std::string& property : timeline::keyframe_properties()) {
    changed = timeline::set_keyframe_easing(project_, selected_, property, frame, easing) || changed;
  }
  if (!changed || project_.clips == before.clips) return;
  const auto speed_keys = [this](const timeline::Project& project) {
    const timeline::Clip* found = timeline::find(project, selected_);
    const auto keys = found ? found->effects.keyframes.find("speed") : timeline::KeyframeMap::const_iterator{};
    return found && keys != found->effects.keyframes.end() ? keys->second : std::vector<timeline::Keyframe>{};
  };
  const bool speed = speed_keys(before) != speed_keys(project_);
  if (speed) refit_to_source(selected_, before);
  commit(before, !speed);
}

qint64 TimelineModel::adjacentKeyframe(bool forward) const {
  const timeline::Clip* clip = timeline::find(project_, selected_);
  if (!clip) return -1;
  return timeline::adjacent_keyframe(project_, selected_, clip->start + keyframe_offset(*clip), forward);
}

void TimelineModel::set_ripple(bool enabled) {
  if (ripple_ == enabled) return;
  ripple_ = enabled;
  emit optionsChanged();
}

void TimelineModel::set_snapping(bool enabled) {
  if (snapping_ == enabled) return;
  snapping_ = enabled;
  emit optionsChanged();
}

void TimelineModel::set_snap_line(qint64 frame) {
  if (snap_line_ == frame) return;
  snap_line_ = frame;
  emit snapLineChanged();
}

void TimelineModel::set_error(const QString& message) {
  last_error_ = message;
  emit lastErrorChanged();
}

// Tells the views what changed. Rows are updated in place when the same clips
// remain, so a clip being dragged keeps its delegate and its mouse grab.
void TimelineModel::publish() {
  request_needed_sounds();
  std::vector<int64_t> ids;
  ids.reserve(project_.clips.size());
  for (const timeline::Clip& clip : project_.clips) ids.push_back(clip.id);
  if (ids == visible_ids_) {
    if (!ids.empty()) emit dataChanged(index(0), index(rowCount() - 1));
  } else {
    beginResetModel();
    visible_ids_ = std::move(ids);
    endResetModel();
  }
  const size_t selected_before = selection_.size();
  std::erase_if(selection_, [&](int64_t id) { return !timeline::find(project_, id); });
  if (selection_.size() != selected_before) {
    if (!timeline::find(project_, selected_)) selected_ = selection_.empty() ? 0 : selection_.back();
    ++selection_revision_;
    emit selectionChanged();
  }
  if (selected_ != 0 && !timeline::find(project_, selected_)) select(0);
  emit projectChanged();
  emit selectedPropertiesChanged();
  refresh_transcript();
}

void TimelineModel::refresh_transcript() {
  const std::vector<timeline::TranscriptWord> before = words_stale_ ? std::vector<timeline::TranscriptWord>{} : words_;
  const bool had_words = !words_stale_;
  words_stale_ = true;
  std::set<std::string> paths;
  for (const timeline::Clip& clip : project_.clips) {
    if (has_sound(clip)) paths.insert(clip.path);
  }
  std::vector<timeline::FrameRange> pauses = timeline::pause_cuts(project_, transcript_words());
  if (had_words && before == words_ && pauses == shown_pauses_ && paths == shown_paths_) return;
  shown_pauses_ = std::move(pauses);
  shown_paths_ = std::move(paths);
  emit transcriptChanged();
}

void TimelineModel::commit(const timeline::Project& before, bool looks_only) {
  if (same_clips(before, project_)) {
    publish();
    return;
  }
  undo_.push_back(before);
  if (undo_.size() > kUndoLimit) undo_.erase(undo_.begin());
  redo_.clear();
  dirty_ = true;
  publish();
  if (looks_only) emit effectsChanged();
  else emit sequenceChanged();
  if (session_lock_) autosave_timer_.start();
}

bool TimelineModel::addFromMediaBin(int bin_index, int track, qint64 at_frame) {
  return add_media(media_bin_.get(bin_index), track, at_frame);
}

bool TimelineModel::addFromLibrary(int library_index, int track, qint64 at_frame) {
  if (!library_) return false;
  return add_media(library_->get(library_index), track, at_frame);
}

bool TimelineModel::add_media(const QVariantMap& media, int track, qint64 at_frame) {
  const bool is_image = media.value(QStringLiteral("isImage")).toBool();
  const double seconds = media.value(QStringLiteral("durationSeconds")).toDouble();
  if (seconds <= 0 && !is_image) return false;
  const bool has_picture = !media.value(QStringLiteral("resolution")).isNull();
  const bool has_audio = media.value(QStringLiteral("hasAudio")).toBool();
  if (!has_picture && !has_audio) return false;

  const timeline::Project before = project_;
  // The first picture decides the project's size, and the first video its frame rate.
  const auto none_of_kind = [&](auto... kinds) {
    return std::none_of(project_.clips.begin(), project_.clips.end(), [&](const timeline::Clip& clip) {
      return ((clip.kind == kinds) || ...);
    });
  };
  if (has_picture && none_of_kind(timeline::ClipKind::Video, timeline::ClipKind::Image)) {
    project_.width = media.value(QStringLiteral("widthValue")).toInt();
    project_.height = media.value(QStringLiteral("heightValue")).toInt();
    // A shape chosen before any clip arrived still stands.
    timeline::set_aspect(project_, project_.aspect_width, project_.aspect_height);
  }
  if (has_picture && !is_image && none_of_kind(timeline::ClipKind::Video)) {
    timeline::change_frame_rate(project_,
                                timeline::standard_frame_rate(media.value(QStringLiteral("frameRateValue")).toDouble()));
  }
  // Each kind of media goes to the nearest track that can hold it.
  int target = track;
  if (has_picture) target = std::min(track, project_.video_tracks - 1);
  else target = std::max(track, project_.video_tracks);
  const int64_t at = at_frame >= 0 ? at_frame : timeline::track_end(project_, target);
  const std::string path = QDir::toNativeSeparators(media.value(QStringLiteral("path")).toString()).toStdString();
  int64_t id = 0;
  if (is_image) id = timeline::add_image(project_, target, path, std::llround(kPhotoSeconds * project_.fps), at);
  else if (has_picture) id = timeline::add_clip(project_, target, path, seconds, has_audio, at);
  else id = timeline::add_audio_clip(project_, target, path, seconds, at);
  if (id == 0) {
    project_ = before;
    return false;
  }
  request_needed_copies();
  commit(before);
  select(id);
  return true;
}

bool TimelineModel::splitAt(qint64 frame) {
  // The selected clip if the playhead is over it, otherwise whatever is on top.
  int64_t target = 0;
  if (const timeline::Clip* clip = timeline::find(project_, selected_)) {
    if (frame > clip->start && frame < clip->start + clip->duration) target = clip->id;
  }
  if (target == 0) {
    int top_track = -1;
    for (const timeline::Clip& clip : project_.clips) {
      if (frame > clip.start && frame < clip.start + clip.duration && clip.track > top_track) {
        top_track = clip.track;
        target = clip.id;
      }
    }
  }
  if (target == 0) return false;
  const timeline::Project before = project_;
  if (timeline::split(project_, target, frame) == 0) return false;
  commit(before);
  return true;
}

bool TimelineModel::removeSelected(bool ripple) {
  if (selection_.empty()) return false;
  const timeline::Project before = project_;
  // Latest first, so that closing one gap can't shift a clip still waiting its turn.
  std::vector<int64_t> ordered = selection_;
  std::sort(ordered.begin(), ordered.end(), [&](int64_t a, int64_t b) {
    return timeline::find(project_, a)->start > timeline::find(project_, b)->start;
  });
  for (const int64_t id : ordered) timeline::remove(project_, id, ripple);
  commit(before);
  return true;
}

void TimelineModel::undo() {
  if (undo_.empty()) return;
  redo_.push_back(project_);
  project_ = std::move(undo_.back());
  undo_.pop_back();
  dirty_ = true;
  publish();
  emit sequenceChanged();
  if (session_lock_) autosave_timer_.start();
}

void TimelineModel::redo() {
  if (redo_.empty()) return;
  undo_.push_back(project_);
  project_ = std::move(redo_.back());
  redo_.pop_back();
  dirty_ = true;
  publish();
  emit sequenceChanged();
  if (session_lock_) autosave_timer_.start();
}

void TimelineModel::beginGesture() {
  gesture_base_ = project_;
  in_gesture_ = true;
  // Clips moving together shouldn't snap to where one another started.
  snap_base_ = project_;
  if (selection_.size() > 1) {
    std::erase_if(snap_base_.clips, [&](const timeline::Clip& clip) { return isSelected(clip.id); });
  }
}

int64_t TimelineModel::snapped(int64_t frame, int64_t ignore_id, double pixels_per_frame) {
  if (!snapping_) return frame;
  const auto threshold = static_cast<int64_t>(std::ceil(kSnapPixels / pixels_per_frame));
  return timeline::snap(snap_base_, frame, playhead_hint_, ignore_id, threshold);
}

void TimelineModel::moveClip(qint64 id, int track, qint64 start, double pixels_per_frame) {
  if (!in_gesture_) return;
  const timeline::Clip* clip = timeline::find(gesture_base_, id);
  if (!clip) return;

  // Either end of the clip can snap, whichever is closer.
  int64_t target = start;
  set_snap_line(-1);
  if (snapping_) {
    const int64_t from_start = snapped(start, id, pixels_per_frame);
    const int64_t from_end = snapped(start + clip->duration, id, pixels_per_frame) - clip->duration;
    const bool start_closer = std::llabs(from_start - start) != 0 &&
                              (from_end == start || std::llabs(from_start - start) <= std::llabs(from_end - start));
    if (start_closer) {
      target = from_start;
      set_snap_line(target);
    } else if (from_end != start) {
      target = from_end;
      set_snap_line(target + clip->duration);
    }
  }

  // A group keeps its tracks and only moves along them. If it would collide, it waits
  // at its last good position.
  if (selection_.size() > 1 && isSelected(id)) {
    timeline::Project moved = gesture_base_;
    if (timeline::move_group(moved, selection_, target - clip->start)) project_ = std::move(moved);
    publish();
    return;
  }
  project_ = gesture_base_;
  timeline::move(project_, id, track, target);
  publish();
}

void TimelineModel::trimClipStart(qint64 id, qint64 frame, double pixels_per_frame) {
  if (!in_gesture_) return;
  const int64_t target = snapped(frame, id, pixels_per_frame);
  set_snap_line(target != frame ? target : -1);
  project_ = gesture_base_;
  timeline::trim_start(project_, id, target, ripple_);
  publish();
}

void TimelineModel::trimClipEnd(qint64 id, qint64 frame, double pixels_per_frame) {
  if (!in_gesture_) return;
  const int64_t target = snapped(frame, id, pixels_per_frame);
  set_snap_line(target != frame ? target : -1);
  project_ = gesture_base_;
  timeline::trim_end(project_, id, target, ripple_);
  publish();
}

void TimelineModel::endGesture() {
  if (!in_gesture_) return;
  in_gesture_ = false;
  set_snap_line(-1);
  commit(gesture_base_);
  apply_finished_beats();
}

void TimelineModel::replace_project(timeline::Project project) {
  project_ = std::move(project);
  undo_.clear();
  redo_.clear();
  select(0);
  // Clips reference media, so bring anything missing into the bin.
  for (const timeline::Clip& clip : project_.clips) {
    if (!clip.path.empty()) media_bin_.addPath(QString::fromStdString(clip.path));
  }
  request_needed_masks();
  request_needed_copies();
  publish();
  emit sequenceChanged();
}

void TimelineModel::newProject() {
  path_.clear();
  dirty_ = false;
  replace_project({});
}

bool TimelineModel::write_file(const QString& path) const {
  QJsonArray clips;
  for (const timeline::Clip& clip : project_.clips) {
    QJsonArray fx;
    for (const timeline::Effect& effect : clip.effects.fx) {
      QJsonObject params;
      for (const auto& [name, value] : effect.params) params.insert(QString::fromStdString(name), value);
      fx.append(QJsonObject{{QStringLiteral("id"), QString::fromStdString(effect.id)}, {QStringLiteral("params"), params}});
    }
    QJsonObject keyframes;
    for (const auto& [property, keys] : clip.effects.keyframes) {
      QJsonArray list;
      for (const timeline::Keyframe& key : keys) {
        list.append(QJsonObject{{QStringLiteral("frame"), static_cast<double>(key.frame)},
                                {QStringLiteral("value"), key.value},
                                {QStringLiteral("easing"), QString::fromLatin1(timeline::easing_name(key.easing))}});
      }
      keyframes.insert(QString::fromStdString(property), list);
    }
    QJsonArray beats;
    for (const double beat : clip.beats) beats.append(beat);
    QJsonArray words;
    for (const timeline::WordTime& word : clip.text.words) words.append(QJsonArray{word.start, word.end});
    clips.append(QJsonObject{
                             {QStringLiteral("fx"), fx},
                             {QStringLiteral("keyframes"), keyframes},
                             {QStringLiteral("beats"), beats},
                             {QStringLiteral("tempo"), clip.tempo},
                             {QStringLiteral("id"), static_cast<double>(clip.id)},
                             {QStringLiteral("track"), clip.track},
                             {QStringLiteral("start"), static_cast<double>(clip.start)},
                             {QStringLiteral("duration"), static_cast<double>(clip.duration)},
                             {QStringLiteral("path"), QString::fromStdString(clip.path)},
                             {QStringLiteral("sourceIn"), clip.source_in},
                             {QStringLiteral("sourceDuration"), clip.source_duration},
                             {QStringLiteral("hasAudio"), clip.has_audio},
                             {QStringLiteral("kind"), static_cast<int>(clip.kind)},
                             {QStringLiteral("text"), QString::fromStdString(clip.text.text)},
                             {QStringLiteral("textSize"), clip.text.size},
                             {QStringLiteral("textColor"), QString::fromStdString(clip.text.color)},
                             {QStringLiteral("textCaption"), clip.text.caption},
                             {QStringLiteral("words"), words},
                             {QStringLiteral("textHighlight"), clip.text.highlight},
                             {QStringLiteral("textHighlightColor"), QString::fromStdString(clip.text.highlight_color)},
                             {QStringLiteral("x"), clip.effects.x},
                             {QStringLiteral("y"), clip.effects.y},
                             {QStringLiteral("scale"), clip.effects.scale},
                             {QStringLiteral("rotation"), clip.effects.rotation},
                             {QStringLiteral("opacity"), clip.effects.opacity},
                             {QStringLiteral("speed"), clip.effects.speed},
                             {QStringLiteral("brightness"), clip.effects.brightness},
                             {QStringLiteral("contrast"), clip.effects.contrast},
                             {QStringLiteral("saturation"), clip.effects.saturation},
                             {QStringLiteral("temperature"), clip.effects.temperature},
                             {QStringLiteral("volume"), clip.effects.volume},
                             {QStringLiteral("fadeIn"), static_cast<double>(clip.effects.fade_in)},
                             {QStringLiteral("fadeOut"), static_cast<double>(clip.effects.fade_out)},
                             {QStringLiteral("dissolveIn"), static_cast<double>(clip.effects.dissolve_in)},
                             {QStringLiteral("transition"), QString::fromStdString(clip.effects.transition)},
                             {QStringLiteral("blend"), QString::fromStdString(clip.effects.blend)},
                             {QStringLiteral("removeBackground"), clip.effects.remove_background},
                             {QStringLiteral("edgeTighten"), clip.effects.edge_tighten},
                             {QStringLiteral("backgroundColor"), QString::fromStdString(clip.effects.background_color)},
                             {QStringLiteral("enhance"), QString::fromStdString(clip.effects.enhance)},
                             {QStringLiteral("enhanceStrength"), clip.effects.enhance_strength},
                             {QStringLiteral("enhanceNoise"), clip.effects.enhance_noise},
                             {QStringLiteral("enhanceClarity"), clip.effects.enhance_clarity},
                             {QStringLiteral("enhanceWarmth"), clip.effects.enhance_warmth}});
  }
  const QJsonObject root{{QStringLiteral("format"), QStringLiteral("vidz-project")},
                         {QStringLiteral("version"), kFormatVersion},
                         {QStringLiteral("fps"), project_.fps},
                         {QStringLiteral("width"), project_.width},
                         {QStringLiteral("height"), project_.height},
                         {QStringLiteral("aspectWidth"), project_.aspect_width},
                         {QStringLiteral("aspectHeight"), project_.aspect_height},
                         {QStringLiteral("nextId"), static_cast<double>(project_.next_id)},
                         {QStringLiteral("clips"), clips}};
  // QSaveFile only replaces the old file once the new one is safely written.
  QSaveFile file(path);
  if (!file.open(QIODevice::WriteOnly)) return false;
  file.write(QJsonDocument(root).toJson());
  return file.commit();
}

bool TimelineModel::read_file(const QString& path, timeline::Project& project) const {
  QFile file(path);
  if (!file.open(QIODevice::ReadOnly)) return false;
  const QJsonObject root = QJsonDocument::fromJson(file.readAll()).object();
  if (root.value(QStringLiteral("format")).toString() != QStringLiteral("vidz-project")) return false;
  if (root.value(QStringLiteral("version")).toInt() > kFormatVersion) return false;

  project = {};
  project.fps = root.value(QStringLiteral("fps")).toDouble(60);
  // Projects saved before pictures had a set size fall back to the default.
  project.width = root.value(QStringLiteral("width")).toInt(project.width);
  project.height = root.value(QStringLiteral("height")).toInt(project.height);
  project.aspect_width = root.value(QStringLiteral("aspectWidth")).toInt();
  project.aspect_height = root.value(QStringLiteral("aspectHeight")).toInt();
  project.next_id = static_cast<int64_t>(root.value(QStringLiteral("nextId")).toDouble(1));
  if (project.fps <= 0) return false;
  for (const QJsonValue& value : root.value(QStringLiteral("clips")).toArray()) {
    const QJsonObject object = value.toObject();
    timeline::Clip clip;
    clip.id = static_cast<int64_t>(object.value(QStringLiteral("id")).toDouble());
    clip.track = object.value(QStringLiteral("track")).toInt();
    clip.start = static_cast<int64_t>(object.value(QStringLiteral("start")).toDouble());
    clip.duration = static_cast<int64_t>(object.value(QStringLiteral("duration")).toDouble());
    clip.path = object.value(QStringLiteral("path")).toString().toStdString();
    clip.source_in = object.value(QStringLiteral("sourceIn")).toDouble();
    clip.source_duration = object.value(QStringLiteral("sourceDuration")).toDouble();
    clip.has_audio = object.value(QStringLiteral("hasAudio")).toBool();
    // Older projects have none of these, and their defaults mean "no effect".
    clip.kind = static_cast<timeline::ClipKind>(std::clamp(object.value(QStringLiteral("kind")).toInt(), 0, 3));
    clip.text.text = object.value(QStringLiteral("text")).toString().toStdString();
    clip.text.size = object.value(QStringLiteral("textSize")).toDouble(clip.text.size);
    clip.text.color = object.value(QStringLiteral("textColor")).toString(QStringLiteral("#FFFFFF")).toStdString();
    clip.text.caption = object.value(QStringLiteral("textCaption")).toBool(false);
    // Files from before version 12 have no word times, so nothing is highlighted.
    for (const QJsonValue& pair : object.value(QStringLiteral("words")).toArray()) {
      const QJsonArray times = pair.toArray();
      clip.text.words.push_back({times.at(0).toDouble(), times.at(1).toDouble()});
    }
    timeline::sanitize_words(clip.text.words);
    clip.text.highlight = object.value(QStringLiteral("textHighlight")).toBool(false) && !clip.text.words.empty();
    clip.text.highlight_color = object.value(QStringLiteral("textHighlightColor")).toString(QStringLiteral("#FFD400")).toStdString();
    timeline::Effects& effects = clip.effects;
    effects.x = object.value(QStringLiteral("x")).toDouble(effects.x);
    effects.y = object.value(QStringLiteral("y")).toDouble(effects.y);
    effects.scale = object.value(QStringLiteral("scale")).toDouble(effects.scale);
    effects.rotation = object.value(QStringLiteral("rotation")).toDouble(effects.rotation);
    effects.opacity = object.value(QStringLiteral("opacity")).toDouble(effects.opacity);
    // Files from before version 10 have no "speed", which means the clip's own speed.
    const double speed = object.value(QStringLiteral("speed")).toDouble(1);
    effects.speed = std::isfinite(speed) ? timeline::clamp_property("speed", speed) : 1;
    effects.brightness = object.value(QStringLiteral("brightness")).toDouble(effects.brightness);
    effects.contrast = object.value(QStringLiteral("contrast")).toDouble(effects.contrast);
    effects.saturation = object.value(QStringLiteral("saturation")).toDouble(effects.saturation);
    effects.temperature = object.value(QStringLiteral("temperature")).toDouble(effects.temperature);
    effects.volume = object.value(QStringLiteral("volume")).toDouble(effects.volume);
    effects.fade_in = static_cast<int64_t>(object.value(QStringLiteral("fadeIn")).toDouble());
    effects.fade_out = static_cast<int64_t>(object.value(QStringLiteral("fadeOut")).toDouble());
    effects.dissolve_in = static_cast<int64_t>(object.value(QStringLiteral("dissolveIn")).toDouble());
    // Files from before version 7 have no "transition", which means a plain dissolve.
    effects.transition = timeline::normalized_transition(object.value(QStringLiteral("transition")).toString().toStdString());
    // Files from before version 8 have no "blend", which means normal.
    effects.blend = timeline::normalized_blend(object.value(QStringLiteral("blend")).toString().toStdString());
    effects.remove_background = object.value(QStringLiteral("removeBackground")).toBool();
    effects.edge_tighten = object.value(QStringLiteral("edgeTighten")).toDouble();
    effects.background_color = object.value(QStringLiteral("backgroundColor")).toString().toStdString();
    // Files from before version 13 have no "enhance", which means the clip's own sound.
    const auto finite_or = [](double value, double fallback) { return std::isfinite(value) ? value : fallback; };
    effects.enhance = object.value(QStringLiteral("enhance")).toString().toStdString();
    effects.enhance_strength = std::clamp(finite_or(object.value(QStringLiteral("enhanceStrength")).toDouble(1), 1), 0.0, 1.0);
    const double noise = finite_or(object.value(QStringLiteral("enhanceNoise")).toDouble(-1), -1);
    effects.enhance_noise = noise < 0 ? -1 : std::min(noise, 1.0);
    effects.enhance_clarity = std::clamp(finite_or(object.value(QStringLiteral("enhanceClarity")).toDouble(), 0), -12.0, 12.0);
    effects.enhance_warmth = std::clamp(finite_or(object.value(QStringLiteral("enhanceWarmth")).toDouble(), 0), -12.0, 12.0);
    // Files from before version 6 have no "fx", which means no effects.
    for (const QJsonValue& fx_value : object.value(QStringLiteral("fx")).toArray()) {
      const QJsonObject fx_object = fx_value.toObject();
      timeline::Effect effect;
      effect.id = fx_object.value(QStringLiteral("id")).toString().toStdString();
      const QJsonObject params = fx_object.value(QStringLiteral("params")).toObject();
      for (auto it = params.begin(); it != params.end(); ++it) effect.params.emplace_back(it.key().toStdString(), it.value().toDouble());
      effects.fx.push_back(std::move(effect));
    }
    timeline::sanitize_effects(effects.fx);
    // Files from before version 9 have no "keyframes", which means nothing is animated.
    const QJsonObject keyframes = object.value(QStringLiteral("keyframes")).toObject();
    for (auto it = keyframes.begin(); it != keyframes.end(); ++it) {
      std::vector<timeline::Keyframe>& keys = effects.keyframes[it.key().toStdString()];
      for (const QJsonValue& key_value : it.value().toArray()) {
        const QJsonObject key_object = key_value.toObject();
        timeline::Keyframe key;
        key.frame = static_cast<int64_t>(std::llround(key_object.value(QStringLiteral("frame")).toDouble()));
        key.value = key_object.value(QStringLiteral("value")).toDouble(std::numeric_limits<double>::quiet_NaN());
        key.easing = timeline::easing_from_name(key_object.value(QStringLiteral("easing")).toString().toStdString());
        keys.push_back(key);
      }
    }
    timeline::sanitize_keyframes(effects.keyframes);
    // Files from before version 11 have no "beats", which means none have been found.
    for (const QJsonValue& beat : object.value(QStringLiteral("beats")).toArray()) clip.beats.push_back(beat.toDouble(-1));
    timeline::sanitize_beats(clip.beats);
    const double tempo = object.value(QStringLiteral("tempo")).toDouble();
    clip.tempo = std::isfinite(tempo) && tempo > 0 && !clip.beats.empty() ? tempo : 0;
    if (clip.duration < 1 || clip.start < 0 || clip.track < 0 || clip.track >= project.track_count()) return false;
    if ((clip.kind == timeline::ClipKind::Audio) != timeline::is_audio_track(project, clip.track)) return false;
    project.next_id = std::max(project.next_id, clip.id + 1);
    project.clips.push_back(std::move(clip));
  }
  // Projects saved before rates were rounded may carry a phone's average rate, such as 29.736.
  const double standard = timeline::standard_frame_rate(project.fps);
  if (standard != project.fps) timeline::change_frame_rate(project, standard);
  return true;
}

bool TimelineModel::save() {
  if (path_.isEmpty()) return false;
  if (!write_file(path_)) {
    set_error(QCoreApplication::translate("Vidz", "Could not save %1").arg(QDir::toNativeSeparators(path_)));
    return false;
  }
  dirty_ = false;
  emit projectChanged();
  return true;
}

bool TimelineModel::saveAs(const QUrl& url) {
  path_ = url.toLocalFile();
  return save();
}

bool TimelineModel::open(const QUrl& url) {
  return open_path(url.toLocalFile());
}

bool TimelineModel::open_path(const QString& path) {
  timeline::Project loaded;
  if (!read_file(path, loaded)) {
    set_error(QCoreApplication::translate("Vidz", "Could not open %1").arg(QDir::toNativeSeparators(path)));
    return false;
  }
  path_ = path;
  dirty_ = false;
  replace_project(std::move(loaded));
  return true;
}

void TimelineModel::write_autosave() {
  if (dirty_ && session_lock_) write_file(autosave_path());
}

void TimelineModel::restoreRecovery() {
  timeline::Project loaded;
  recovery_available_ = false;
  emit recoveryChanged();
  if (!read_file(autosave_path(), loaded)) {
    set_error(QCoreApplication::translate("Vidz", "The recovered project could not be read"));
    return;
  }
  path_.clear();
  dirty_ = true;
  replace_project(std::move(loaded));
}

void TimelineModel::discardRecovery() {
  recovery_available_ = false;
  QFile::remove(autosave_path());
  emit recoveryChanged();
}

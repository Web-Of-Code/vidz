#pragma once

#include <QAbstractListModel>
#include <QJsonObject>
#include <QLockFile>
#include <QSet>
#include <QTimer>
#include <QUrl>
#include <QtQml/qqmlregistration.h>

#include <QJsonArray>

#include <memory>
#include <set>
#include <thread>
#include <vector>

#include "caption_generator.h"
#include "mask_manager.h"
#include "timeline/project.h"

class MediaBinModel;

// The project as the interface sees it: the clips, edit commands, undo history,
// saving, and recovery after a crash.
class TimelineModel : public QAbstractListModel {
  Q_OBJECT
  QML_ELEMENT
  QML_UNCREATABLE("Created by the application")
  Q_PROPERTY(double fps READ fps NOTIFY projectChanged)
  Q_PROPERTY(int canvasWidth READ canvas_width NOTIFY projectChanged)
  Q_PROPERTY(int canvasHeight READ canvas_height NOTIFY projectChanged)
  Q_PROPERTY(int videoTracks READ video_tracks CONSTANT)
  Q_PROPERTY(int audioTracks READ audio_tracks CONSTANT)
  Q_PROPERTY(QVariantMap selectedProperties READ selected_properties NOTIFY selectedPropertiesChanged)
  Q_PROPERTY(bool masksPending READ masks_pending NOTIFY selectedPropertiesChanged)
  Q_PROPERTY(bool copiesPending READ copies_pending NOTIFY selectedPropertiesChanged)
  Q_PROPERTY(qint64 lengthFrames READ length_frames NOTIFY projectChanged)
  Q_PROPERTY(qint64 selectedClip READ selected_clip WRITE select NOTIFY selectionChanged)
  Q_PROPERTY(int selectionRevision READ selection_revision NOTIFY selectionChanged)
  Q_PROPERTY(int selectedCount READ selected_count NOTIFY selectionChanged)
  Q_PROPERTY(bool canUndo READ can_undo NOTIFY projectChanged)
  Q_PROPERTY(bool canRedo READ can_redo NOTIFY projectChanged)
  Q_PROPERTY(bool dirty READ dirty NOTIFY projectChanged)
  Q_PROPERTY(QString projectName READ project_name NOTIFY projectChanged)
  Q_PROPERTY(bool hasPath READ has_path NOTIFY projectChanged)
  Q_PROPERTY(bool ripple READ ripple WRITE set_ripple NOTIFY optionsChanged)
  Q_PROPERTY(bool snapping READ snapping WRITE set_snapping NOTIFY optionsChanged)
  Q_PROPERTY(qint64 snapLine READ snap_line NOTIFY snapLineChanged)
  Q_PROPERTY(bool recoveryAvailable READ recovery_available NOTIFY recoveryChanged)
  Q_PROPERTY(QString lastError READ last_error NOTIFY lastErrorChanged)
  Q_PROPERTY(QString captionState READ caption_state NOTIFY captionsChanged)
  Q_PROPERTY(double captionProgress READ caption_progress NOTIFY captionsChanged)
  Q_PROPERTY(QString captionStatus READ caption_status NOTIFY captionsChanged)
  Q_PROPERTY(QString captionError READ caption_error NOTIFY captionsChanged)
  // The transcript panel: the words heard on the timeline, as {text, start, end, filler},
  // with start and end in timeline frames.
  Q_PROPERTY(QVariantList transcriptWords READ transcript_word_list NOTIFY transcriptChanged)
  Q_PROPERTY(int transcriptFillers READ transcript_fillers NOTIFY transcriptChanged)
  Q_PROPERTY(int transcriptPauses READ transcript_pauses NOTIFY transcriptChanged)
  // Files on the timeline with sound and no transcript yet, and files waiting to be transcribed.
  Q_PROPERTY(int transcriptMissing READ transcript_missing NOTIFY transcriptChanged)
  Q_PROPERTY(int transcriptQueued READ transcript_queued NOTIFY captionsChanged)
  // Enhance voice: the sound presets as {name, builtIn}, built-in ones first, and why they
  // could not be read, if they could not.
  Q_PROPERTY(QVariantList soundPresets READ sound_preset_list NOTIFY soundPresetsChanged)
  Q_PROPERTY(QString soundPresetError READ sound_preset_error NOTIFY soundPresetsChanged)
  // Preview only: enhanced clips play their original sound, at the cleaned sound's
  // loudness, for a fair comparison. Exports always use the cleaned sound.
  Q_PROPERTY(bool hearOriginal READ hear_original WRITE set_hear_original NOTIFY optionsChanged)

 public:
  enum Role { ClipIdRole = Qt::UserRole + 1, TrackRole, StartRole, DurationRole, NameRole, PathRole, OfflineRole, KindRole, BeatsRole };

  explicit TimelineModel(MediaBinModel& media_bin, QObject* parent = nullptr);
  ~TimelineModel() override;

  int rowCount(const QModelIndex& parent = {}) const override;
  QVariant data(const QModelIndex& index, int role) const override;
  QHash<int, QByteArray> roleNames() const override;

  double fps() const { return project_.fps; }
  int canvas_width() const { return project_.width; }
  int canvas_height() const { return project_.height; }
  int video_tracks() const { return project_.video_tracks; }
  int audio_tracks() const { return project_.audio_tracks; }
  QVariantMap selected_properties() const;
  bool masks_pending() const;
  MaskManager& masks() { return *masks_; }
  bool copies_pending() const { return copies_->any_pending(); }
  DerivedMediaStore& copies() { return *copies_; }
  qint64 length_frames() const { return timeline::length(project_); }
  qint64 selected_clip() const { return selected_; }
  int selection_revision() const { return selection_revision_; }
  int selected_count() const { return static_cast<int>(selection_.size()); }
  bool can_undo() const { return !undo_.empty(); }
  bool can_redo() const { return !redo_.empty(); }
  bool dirty() const { return dirty_; }
  QString project_name() const;
  bool has_path() const { return !path_.isEmpty(); }
  bool ripple() const { return ripple_; }
  bool snapping() const { return snapping_; }
  qint64 snap_line() const { return snap_line_; }
  bool recovery_available() const { return recovery_available_; }
  QString last_error() const { return last_error_; }
  const timeline::Project& project() const { return project_; }
  QString caption_state() const;
  double caption_progress() const { return captions_->progress(); }
  QString caption_status() const { return captions_->status(); }
  QString caption_error() const { return captions_->error(); }
  QVariantList transcript_word_list() const;
  int transcript_fillers() const;
  int transcript_pauses() const;
  int transcript_missing() const;
  int transcript_queued() const { return static_cast<int>(transcript_queue_.size()); }
  // The words heard on the timeline, in order.
  const std::vector<timeline::TranscriptWord>& transcript_words() const;
  // Where a file's transcript is kept, whether or not it exists yet.
  QString transcript_file(const QString& media_path) const;

  std::vector<timeline::Segment> sequence() const;

  // The project with any clips whose media is missing left out, so the rest can play.
  // Exports read original files wherever the GPU can, for the best quality, and only
  // use an editing copy for a format that needs one.
  timeline::Project playable_project(bool for_export = false) const;

  QVariantList sound_preset_list() const;
  QString sound_preset_error() const { return sound_preset_error_; }
  bool hear_original() const { return hear_original_; }
  void set_hear_original(bool enabled);
  DerivedMediaStore& sounds() { return *sounds_; }
  // Where the cleaned sound for a clip is kept, given its preset and adjustments, or an
  // empty string if the clip has no sound, no preset, or a preset that does not exist.
  QString sound_key(const timeline::Clip& clip) const;
  // For tests: uses these presets instead of the ones the script lists.
  void use_sound_presets(const QJsonArray& presets);

  void select(qint64 id);
  void set_ripple(bool enabled);
  void set_snapping(bool enabled);

  // Several clips can be selected. One of them, the selectedClip, shows in Properties.
  Q_INVOKABLE bool isSelected(qint64 id) const;
  Q_INVOKABLE void toggleSelected(qint64 id);
  Q_INVOKABLE void focusSelected(qint64 id);
  // Selects everything overlapping a box drawn on the timeline.
  Q_INVOKABLE void selectInArea(qint64 first_frame, qint64 last_frame, const QVariantList& tracks, bool add);

  // Picture shape, as parts such as 9 and 16.
  Q_INVOKABLE void setAspectRatio(int width_part, int height_part);
  // The clip showing at a point in the picture, given as fractions of its width and
  // height. The selected clip wins if it's there, and otherwise the top one. 0 if none.
  Q_INVOKABLE qint64 clipAtPoint(qint64 frame, double x, double y) const;
  // Applies the edge-to-edge lock to a size asked for by a resize of the selected clip.
  Q_INVOKABLE double magneticScale(double requested) const;
  // Makes a copy of the selected clip that seeks and scrubs quickly.
  Q_INVOKABLE void makeEditingCopy();
  // Points every clip using the selected clip's file at a new file, after it moved.
  Q_INVOKABLE bool relinkSelected(const QUrl& url);
  // Runs WhisperX on the selected clip's file in the background, unless its transcript is
  // kept from before. Then each short line of speech in the clip becomes a text clip on a
  // free video track, which can be edited.
  Q_INVOKABLE void generateCaptions();
  Q_INVOKABLE void cancelCaptions();
  // Turns a words file, as WhisperX wrote it, into caption clips on a clip, as one undo
  // step. Returns how many were added.
  int apply_captions_file(const QString& json_path, qint64 clip_id);
  // Finds the beats in the selected clip's sound in the background. When done, every clip
  // of that file gets them, as one undo step. Results are kept, so a second time is instant.
  Q_INVOKABLE void findBeats();
  Q_INVOKABLE void clearBeats();
  // Cuts at every first, second or fourth beat of the selected clip: the other selected
  // clips, or if none, the video and photos over it. One undo step. Returns the cuts made.
  Q_INVOKABLE int cutToBeats(int every);
  // Where the playhead lands when scrubbed to this frame: on a nearby clip edge or beat
  // when snapping is on.
  Q_INVOKABLE qint64 snapPlayhead(qint64 frame, double pixels_per_frame) const;
  DerivedMediaStore& beats() { return *beats_; }
  // Transcribes, one after another, every file on the timeline with sound and no transcript.
  Q_INVOKABLE void transcribeAll();
  // Removes the time of these words (places in transcriptWords) from every track, as one
  // undo step. Returns the frames removed.
  Q_INVOKABLE qint64 removeTranscriptWords(const QVariantList& places);
  Q_INVOKABLE qint64 removeFillerWords();
  // Shortens every pause longer than 0.75 s to 0.25 s, as one undo step.
  Q_INVOKABLE qint64 shortenPauses();
  // The place in transcriptWords of the word heard at this frame, or -1.
  Q_INVOKABLE int transcriptWordAt(qint64 frame) const;
  // Uses a words file as a media file's transcript, as if WhisperX had made it.
  bool use_transcript_file(const QString& media_path, const QString& json_path);
  // Saves the selected clip's preset with its adjustments as a new user preset, and switches
  // the clip to it with the adjustments cleared (one undo step). Returns an error message,
  // or an empty string.
  Q_INVOKABLE QString saveSoundPreset(const QString& name);
  // Zooms the selected clip until it covers the whole picture.
  Q_INVOKABLE void fillSelected();

  // Editing. Each is one step in the undo history.
  Q_INVOKABLE bool addFromMediaBin(int bin_index, int track, qint64 at_frame);
  // Adds an item of the overlay library, the second media list, the same way.
  Q_INVOKABLE bool addFromLibrary(int library_index, int track, qint64 at_frame);
  void setLibrary(MediaBinModel* library) { library_ = library; }
  MediaBinModel* library() const { return library_; }
  Q_INVOKABLE bool addText(qint64 at_frame);
  Q_INVOKABLE bool splitAt(qint64 frame);

  // Looks. A slider drag sits between beginEffectEdit and endEffectEdit, as one undo
  // step. Called alone, a change is its own step.
  Q_INVOKABLE void beginEffectEdit();
  Q_INVOKABLE void setSelectedProperty(const QString& name, const QVariant& value);
  Q_INVOKABLE void endEffectEdit();
  Q_INVOKABLE void resetSelectedLook();
  // Keyframes of the selected clip, at the playhead. Position, scale, rotation and opacity
  // can be animated. Once a property has a keyframe, changing it sets one at the playhead.
  // Each call is one undo step.
  Q_INVOKABLE void toggleKeyframe(const QString& name);
  // "linear" or "ease", for the keyframes at the playhead, or else the stretch it is in.
  Q_INVOKABLE void setKeyframeEasing(const QString& easing);
  // The timeline frame of the selected clip's next (or previous) keyframe, or -1.
  Q_INVOKABLE qint64 adjacentKeyframe(bool forward) const;
  // The selected clip's effect stack. Tuning a parameter follows the same rules as a slider.
  Q_INVOKABLE void addEffect(const QString& effect_id);
  Q_INVOKABLE void removeEffect(int index);
  Q_INVOKABLE void moveEffect(int index, int delta);
  Q_INVOKABLE void setEffectParam(int index, const QString& name, double value);
  // Name, label and parameter ranges of every effect that can be added.
  Q_INVOKABLE QVariantList effectCatalogue() const;
  Q_INVOKABLE QVariantList transitionCatalogue() const;
  Q_INVOKABLE QVariantList blendCatalogue() const;
  Q_INVOKABLE bool removeSelected(bool ripple);
  Q_INVOKABLE void undo();
  Q_INVOKABLE void redo();

  // A drag is one gesture: updates apply from where it began, and it ends as one
  // undo step. pixels_per_frame sets how close counts as near enough to snap.
  Q_INVOKABLE void beginGesture();
  Q_INVOKABLE void moveClip(qint64 id, int track, qint64 start, double pixels_per_frame);
  Q_INVOKABLE void trimClipStart(qint64 id, qint64 frame, double pixels_per_frame);
  Q_INVOKABLE void trimClipEnd(qint64 id, qint64 frame, double pixels_per_frame);
  Q_INVOKABLE void endGesture();

  // Files.
  Q_INVOKABLE void newProject();
  Q_INVOKABLE bool save();
  Q_INVOKABLE bool saveAs(const QUrl& url);
  Q_INVOKABLE bool open(const QUrl& url);
  Q_INVOKABLE void restoreRecovery();
  Q_INVOKABLE void discardRecovery();
  bool open_path(const QString& path);

 signals:
  void projectChanged();
  void sequenceChanged();
  void effectsChanged();
  void selectedPropertiesChanged();
  void selectionChanged();
  void optionsChanged();
  void snapLineChanged();
  void recoveryChanged();
  void lastErrorChanged();
  void captionsChanged();
  void transcriptChanged();
  void soundPresetsChanged();

 private:
  // Changes that move no clip and alter no sound can apply while playback carries on.
  void commit(const timeline::Project& before, bool looks_only = false);
  // Ends a look change: part of a running slider drag, or an undo step of its own.
  void finish_look_change(const timeline::Project& before);
  // The size a clip's picture takes at scale 1, as fractions of the whole picture.
  QSizeF box_size(const timeline::Clip& clip) const;
  // The size at which a clip exactly covers the picture, or 0 if that doesn't apply.
  double fill_scale(const timeline::Clip& clip) const;
  // The playhead's frame within a clip, kept inside it.
  int64_t keyframe_offset(const timeline::Clip& clip) const;
  // Sets x, y, scale, rotation or opacity: a keyframe at the playhead if it is animated.
  void set_look_value(timeline::Clip& clip, const std::string& property, double value);
  // After a speed change, fits the clip's length to the stretch of source it played in base.
  void refit_to_source(int64_t clip_id, const timeline::Project& base);
  void publish();
  void set_snap_line(qint64 frame);
  void set_error(const QString& message);
  int64_t snapped(int64_t frame, int64_t ignore_id, double pixels_per_frame);
  void replace_project(timeline::Project project);
  bool write_file(const QString& path) const;
  bool read_file(const QString& path, timeline::Project& project) const;
  void write_autosave();
  QString autosave_path() const;
  void request_needed_masks();
  // Starts the cleaned sound of every enhanced clip that lacks one, and stops work no clip needs.
  void request_needed_sounds();
  void load_sound_presets();
  // The preset of this name, or an empty object.
  QJsonObject sound_preset(const QString& name) const;
  // The preset an enhanced clip runs: its preset with its adjustments. Empty if unknown.
  QJsonObject clip_sound_preset(const timeline::Clip& clip) const;
  void request_needed_copies();
  bool format_needs_copy(const QString& path) const;
  void cancel_unneeded_mask(const QString& path);
  bool add_media(const QVariantMap& media, int track, qint64 at_frame);
  // Gives finished beat results to the clips that asked for them, and reports failures.
  void apply_finished_beats();
  // A file's transcript, read from the kept file the first time, or nullptr if there is none.
  const std::vector<timeline::CaptionWord>* transcript_for(const std::string& path) const;
  // The transcripts of the files on the timeline that have one.
  timeline::Transcripts known_transcripts() const;
  void queue_transcript(const QString& path);
  void start_next_transcript();
  void on_transcript_finished(const QString& json_path);
  qint64 cut_time(const std::vector<timeline::FrameRange>& ranges);
  // Works the transcript out again after a change, and tells the panel if what it shows changed.
  void refresh_transcript();

  MediaBinModel& media_bin_;
  MediaBinModel* library_ = nullptr;
  timeline::Project project_;
  timeline::Project gesture_base_;
  std::vector<int64_t> visible_ids_;
  std::vector<timeline::Project> undo_;
  std::vector<timeline::Project> redo_;
  qint64 selected_ = 0;
  std::vector<int64_t> selection_;
  int selection_revision_ = 0;
  timeline::Project snap_base_;
  qint64 playhead_hint_ = 0;
  bool in_gesture_ = false;
  bool in_effect_edit_ = false;
  bool effect_edit_is_timing_ = false;
  timeline::Project effect_base_;
  bool dirty_ = false;
  bool ripple_ = false;
  bool snapping_ = true;
  qint64 snap_line_ = -1;
  QString path_;
  QString last_error_;

  QString data_directory_;
  std::unique_ptr<QLockFile> session_lock_;
  bool recovery_available_ = false;
  QTimer autosave_timer_;
  std::unique_ptr<MaskManager> masks_;
  std::unique_ptr<DerivedMediaStore> copies_;
  std::unique_ptr<DerivedMediaStore> beats_;
  std::unique_ptr<DerivedMediaStore> sounds_;
  QSet<QString> sound_requests_;  // Cleaned sounds asked for, by store key.
  QJsonArray sound_presets_;
  QString sound_preset_error_;
  bool sound_presets_loaded_ = false;
  std::thread preset_loader_;
  bool hear_original_ = false;
  mutable QHash<QString, double> original_gains_;  // By cleaned file.
  QSet<QString> beat_requests_;  // Files whose beats were asked for and are not applied yet.
  std::unique_ptr<CaptionGenerator> captions_;
  qint64 caption_clip_ = 0;  // The clip waiting for captions once its file is transcribed, or 0.
  QStringList transcript_queue_;  // Files to transcribe; the first is running.
  mutable timeline::Transcripts transcripts_;  // Read so far, by media path.
  mutable std::set<std::string> no_transcript_;  // Files known to have none yet.
  mutable std::vector<timeline::TranscriptWord> words_;
  mutable bool words_stale_ = true;
  // What the transcript panel last showed: the words, the pauses and the files with sound.
  std::vector<timeline::FrameRange> shown_pauses_;
  std::set<std::string> shown_paths_;
  mutable QHash<QString, bool> format_needs_copy_;

 public:
  // Lets snapping include the playhead without the model knowing about the player.
  // Animated properties show and take their value at this frame too.
  Q_INVOKABLE void setPlayheadHint(qint64 frame);
};

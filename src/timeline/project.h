#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

// The edit itself, free of any UI or playback code. Timeline positions are whole
// frames at the project's rate, so that cuts are always exact.
namespace timeline {

enum class ClipKind { Video, Audio, Text, Image };

// One stackable picture effect on a clip. Parameters not listed here use the default
// from the effect catalogue, so a new parameter never breaks an older project.
struct Effect {
  std::string id;  // One of the ids in effect_catalogue().
  std::vector<std::pair<std::string, double>> params;

  bool operator==(const Effect&) const = default;
};

struct EffectParam {
  const char* name;
  const char* label;
  double min;
  double max;
  double def;
};

// A way of changing from one clip to the next. The first, "dissolve", is the default.
struct TransitionInfo {
  const char* id;
  const char* label;
};
const std::vector<TransitionInfo>& transition_catalogue();
// The catalogue position of an id, which is also the shader mode. Unknown or empty ids give 0 (dissolve).
int transition_index(const std::string& id);
// The id to store: empty for a dissolve, and for unknown ids.
std::string normalized_transition(const std::string& id);

// How a clip's picture combines with what is below it. The first, "normal", is the default.
struct BlendInfo {
  const char* id;
  const char* label;
};
const std::vector<BlendInfo>& blend_catalogue();
// The catalogue position of an id, which is also the compositor's blend mode. Unknown or empty ids give 0 (normal).
int blend_index(const std::string& id);
// The id to store: empty for normal, and for unknown ids.
std::string normalized_blend(const std::string& id);

struct EffectInfo {
  const char* id;
  const char* label;
  std::vector<EffectParam> params;  // At most 8. The compositor reads them in this order.
};

// Every effect that can be added, in menu order.
const std::vector<EffectInfo>& effect_catalogue();
const EffectInfo* effect_info(const std::string& id);
// The value of a parameter: the stored one, or the catalogue default. Zero if unknown.
double effect_value(const Effect& effect, const std::string& name);
// Stores a value, clamped to the parameter's range. False if the effect has no such parameter.
bool set_effect_value(Effect& effect, const std::string& name, double value);

// How a value moves from one keyframe to the next. The easing belongs to the keyframe
// that starts the stretch.
enum class Easing { Linear, EaseInOut };

// A value a property takes at one moment of a clip.
struct Keyframe {
  // Frames from the clip's start. Trimming the start keeps keyframes on the same source
  // frame, so they can lie before the start or past the end, where they still shape the curve.
  int64_t frame = 0;
  double value = 0;
  Easing easing = Easing::Linear;

  bool operator==(const Keyframe&) const = default;
};

// Keyframes by property name, each list sorted by frame with no two on one frame. A
// property with no keyframes keeps its plain value.
using KeyframeMap = std::map<std::string, std::vector<Keyframe>>;

struct Effects {
  std::vector<Effect> fx;  // Applied in order to the clip's picture, after its look and placement.
  double x = 0;        // Offset from the centre, as a fraction of the picture's size.
  double y = 0;
  double scale = 1;
  double rotation = 0;  // Degrees.
  double opacity = 1;
  // How fast the source plays: 0.5 is half speed and 2 is double. Keyframes on "speed"
  // make a ramp. Changing it keeps the clip on the same stretch of its source.
  double speed = 1;
  double brightness = 0;
  double contrast = 1;
  double saturation = 1;
  double temperature = 0;
  double volume = 1;
  int64_t fade_in = 0;  // Frames.
  int64_t fade_out = 0;
  int64_t dissolve_in = 0;  // Frames of transition from the clip right before this one.
  std::string transition;   // How it changes over: a transition_catalogue() id. Empty means a plain dissolve.
  std::string blend;        // How the picture combines with lower tracks: a blend_catalogue() id. Empty means normal.
  bool remove_background = false;
  double edge_tighten = 0;           // 0 keeps the mask as it is, and 1 cuts in hardest.
  std::string background_color;      // Fills behind the subject. Empty shows lower tracks.
  // Enhance voice: the sound preset's name, empty when off. The cleaned sound is made from
  // the preset with the three adjustments below, and blended with the original by strength.
  std::string enhance;
  double enhance_strength = 1;  // 0 is the original (at the cleaned sound's loudness), 1 fully cleaned.
  double enhance_noise = -1;    // Noise removal from 0 (none) to 1 (strongest). Below 0: the preset's own.
  double enhance_clarity = 0;   // dB added around 3.5 kHz.
  double enhance_warmth = 0;    // dB added below 150 Hz.
  KeyframeMap keyframes;             // Animated properties, from keyframe_properties().

  bool operator==(const Effects&) const = default;
};

// The properties that can be keyframed, in Inspector order.
const std::vector<std::string>& keyframe_properties();
// The plain value of a keyframeable property, or nullptr for any other name.
double* property_field(Effects& effects, const std::string& property);
const double* property_field(const Effects& effects, const std::string& property);
// Easing names as stored in files and used by the interface: "linear" and "ease".
const char* easing_name(Easing easing);
Easing easing_from_name(const std::string& name);

struct Clip;
struct Project;

// Speed limits. Keyframed and plain speeds are kept inside them.
constexpr double kMinSpeed = 0.25;
constexpr double kMaxSpeed = 4;
// Keeps a value inside what its property allows. Only speed has limits.
double clamp_property(const std::string& property, double value);

// How fast a clip plays its source over time, measured from the clip's start. One curve
// drives both picture and sound, so they stay together through ramps.
struct SpeedCurve {
  double speed = 1;            // Used when there are no keyframes.
  std::vector<Keyframe> keys;  // Frames from the clip's start, as stored on the clip.
  double fps = 60;

  // True when the source plays at its own speed, so nothing needs stretching.
  bool is_normal() const;
  // The speed at this many seconds from the clip's start.
  double at(double seconds) const;
  // Seconds of source played between two moments, in seconds from the clip's start.
  // Negative when to is before from.
  double source_seconds(double from, double to) const;
  // The moment, in seconds from the clip's start, when this many seconds of source have
  // played since from. Negative amounts go back in time.
  double time_for_source(double from, double source) const;
};
SpeedCurve speed_curve(const Project& project, const Clip& clip);
// The source time, in seconds into the media file, shown at a timeline frame.
double source_time(const Project& project, const Clip& clip, int64_t frame);
// How many seconds of source the clip plays from start to end.
double source_span(const Project& project, const Clip& clip);

// The value at a frame offset from the clip's start. Before the first keyframe it holds
// the first value, after the last it holds the last, and with no keyframes it is fallback.
double keyframe_value(const std::vector<Keyframe>& keys, int64_t frame, double fallback);
// A clip's look at a timeline frame, with every keyframed property worked out. The result
// has no keyframes of its own.
Effects effects_at(const Effects& effects, int64_t offset);
// Sorts each list, keeps the last of any keyframes on the same frame, and drops unknown
// properties, empty lists and values that are not finite, as when loading a file.
void sanitize_keyframes(KeyframeMap& keyframes);

// When one word of a caption is spoken, in seconds of the text clip's own time (the
// clock that source_in counts on), so the times follow trims, splits and moves.
struct WordTime {
  double start = 0;
  double end = 0;

  bool operator==(const WordTime&) const = default;
};

struct TextStyle {
  std::string text;
  double size = 0.08;  // As a fraction of the picture's height.
  std::string color = "#FFFFFF";
  // A caption sits near the bottom of the picture, in a bold face with an outline.
  bool caption = false;
  // One time per word of text, for captions made from speech. Empty for typed text.
  std::vector<WordTime> words;
  // Whether a caption shows the word being spoken in highlight_color.
  bool highlight = false;
  std::string highlight_color = "#FFD400";

  bool operator==(const TextStyle&) const = default;
};

struct Clip {
  int64_t id = 0;
  int track = 0;  // Video tracks come first, and higher ones cover lower ones.
  int64_t start = 0;
  int64_t duration = 0;
  std::string path;
  double source_in = 0;        // Seconds into the media file.
  double source_duration = 0;  // Length of the whole media file, in seconds.
  bool has_audio = false;
  ClipKind kind = ClipKind::Video;
  Effects effects;
  TextStyle text;
  std::string mask_path;  // The finished background mask, once there is one.
  std::string playback_path;  // A file to decode the picture from instead of path.
  // Enhance voice, filled in for playback and export once the cleaned sound exists: the
  // cleaned file, lined up sample for sample with path's sound, and the gains that put each
  // at the same loudness. Not saved; worked out again from the cache.
  std::string sound_path;
  double sound_gain = 1;     // Applied to sound_path.
  double original_gain = 1;  // Applied to path's own sound when blended with sound_path.
  // Beats found in the clip's sound, in seconds into the media file, sorted. Being in
  // source time, they follow trims, splits, speed and frame rate changes with no upkeep.
  std::vector<double> beats;
  double tempo = 0;  // The source's beats per minute, or 0 if not known.

  bool operator==(const Clip&) const = default;
};

struct Project {
  double fps = 60;
  // The picture's size, taken from the first clip. Other clips are fitted inside it.
  int width = 1920;
  int height = 1080;
  // A shape the user chose, such as 9 by 16. Zero means follow the first clip.
  int aspect_width = 0;
  int aspect_height = 0;
  int video_tracks = 3;
  int audio_tracks = 2;
  std::vector<Clip> clips;
  int64_t next_id = 1;

  int track_count() const { return video_tracks + audio_tracks; }
};

// A stretch of the finished edit: one clip, or the visible part of one.
struct Segment {
  int64_t clip_id = 0;
  std::string path;
  double source_in = 0;
  int64_t start = 0;
  int64_t duration = 0;
  bool has_audio = false;
};

// One thing to draw in a frame, already resolved to its source time and opacity.
struct Layer {
  int64_t clip_id = 0;
  ClipKind kind = ClipKind::Video;
  std::string path;
  int64_t frame = 0;  // The timeline frame, which seeds noise-based effects.
  double source_seconds = 0;
  double opacity = 1;
  Effects effects;
  TextStyle text;
  std::string mask_path;
  // During a shader transition the outgoing layer (role 1) is followed directly by the
  // incoming one (role 2), and the compositor mixes the two pictures. Role 0 is an ordinary layer.
  int transition_role = 0;
  int transition_mode = 0;     // transition_index of the transition.
  int active_word = -1;  // The caption word to highlight, or -1 for none.
  double transition_progress = 0;  // 0 at the start, towards 1 at the end.
};

// One clip's sound, in seconds, with fades already worked out.
struct AudioClip {
  std::string path;
  double source_in = 0;
  // A second file, lined up sample for sample with path, mixed in before any speed change
  // (so a pitch-kept stretch treats the blend as one sound): path * mix + blend_path * blend_mix.
  double mix = 1;
  std::string blend_path;
  double blend_mix = 0;
  SpeedCurve speed;  // Sound keeps its pitch at any speed.
  double start = 0;
  double duration = 0;
  double volume = 1;
  double fade_in = 0;
  double fade_out = 0;
};

const Clip* find(const Project& project, int64_t id);
// The file a clip's picture is decoded from.
const std::string& picture_file(const Clip& clip);
int64_t length(const Project& project);
int64_t track_end(const Project& project, int track);
bool is_audio_track(const Project& project, int track);

// Adds a clip at the first free place at or after this frame. Returns its id, or 0.
int64_t add_clip(Project& project, int track, const std::string& path, double source_duration, bool has_audio, int64_t at);
int64_t add_audio_clip(Project& project, int track, const std::string& path, double source_duration, int64_t at);
int64_t add_text(Project& project, int track, const TextStyle& style, int64_t duration, int64_t at);
int64_t add_image(Project& project, int track, const std::string& path, int64_t duration, int64_t at);

// Keeps every clip at the same time on screen after the project's frame rate changes.
void change_frame_rate(Project& project, double fps);
// The nearest standard rate (23.976, 24, 25, 29.97, 30, 48, 50, 59.94, 60, 100,
// 119.88, 120) within 3%. Phones record a variable rate, and its average, such as
// 29.736, would otherwise become the project's rate. Other rates come back unchanged.
double standard_frame_rate(double fps);

// One spoken word, with its start and end in seconds in the media file.
struct CaptionWord {
  std::string word;
  double start = 0;
  double end = 0;
};

// A short line of captions, in seconds in the media file, with its words.
struct CaptionLine {
  std::string text;
  double start = 0;
  double end = 0;
  std::vector<CaptionWord> words;
};

// Groups words into lines of at most max_words, breaking early after a pause of this
// many seconds or more, and after a sentence ends once a line has a few words.
std::vector<CaptionLine> group_captions(const std::vector<CaptionWord>& words, int max_words = 7, double pause = 0.6);

// The number of words in text, split at spaces, tabs and line breaks, as captions are drawn.
size_t count_words(const std::string& text);
// Makes loaded word times usable: a start that is not finite becomes the one before it (or
// 0), each end is at least its start, and starts never go back.
void sanitize_words(std::vector<WordTime>& words);
// The word of a caption to highlight at this moment of its clip's own time: the last one
// that has started. -1 before the first word, when highlighting is off, or when the text
// no longer has one word per time (it was edited into different words).
int active_word(const TextStyle& style, double seconds);

// Adds one caption text clip per line on the highest video track that is free for the
// whole span, timed against this clip's picture. Lines outside the clip's visible part
// are left out, and the rest are trimmed to it and never overlap. Returns how many were
// added, or 0 (changing nothing) if there is no room. Each caption keeps its words'
// times and highlights the spoken word.
int add_captions(Project& project, int64_t clip_id, const std::vector<CaptionLine>& lines);

// Effect list edits. Each returns false, changing nothing, if the clip, effect id,
// index or parameter does not exist.
bool add_effect(Project& project, int64_t clip_id, const std::string& effect_id);
bool remove_effect(Project& project, int64_t clip_id, size_t index);
// Moves the effect at index by delta places, stopping at the ends of the list.
bool move_effect(Project& project, int64_t clip_id, size_t index, int delta);
bool set_effect_param(Project& project, int64_t clip_id, size_t index, const std::string& name, double value);
// Drops effects with unknown ids and clamps stored values, as when loading a file.
void sanitize_effects(std::vector<Effect>& fx);

// Keyframe edits. Frames here are timeline frames, and each edit returns false, changing
// nothing, if the clip or property does not exist (or, for removal, there is no keyframe).
// Setting a keyframe on a frame that has one changes its value and keeps its easing.
bool set_keyframe(Project& project, int64_t clip_id, const std::string& property, int64_t frame, double value);
bool remove_keyframe(Project& project, int64_t clip_id, const std::string& property, int64_t frame);
// Sets the easing of the keyframe on this frame, or, if there is none, of the keyframe
// that starts the stretch the frame lies in.
bool set_keyframe_easing(Project& project, int64_t clip_id, const std::string& property, int64_t frame, Easing easing);
// The nearest keyframe of any property strictly after (or before) this timeline frame,
// within the clip's visible part, as a timeline frame. -1 if there is none.
int64_t adjacent_keyframe(const Project& project, int64_t clip_id, int64_t frame, bool forward);

// Sets a video or sound clip's plain speed, clamped to the limits, and changes its
// length so it still plays the same stretch of source. Without ripple a longer clip stops
// at the next one; with ripple later clips on the track follow the change.
bool set_speed(Project& project, int64_t clip_id, double speed, bool ripple);
// Fits the clip's length to play this many seconds of source at its current speed, as
// after its speed keyframes changed. The same neighbour and ripple rules apply.
bool fit_to_source(Project& project, int64_t clip_id, double source_seconds, bool ripple);

// Cuts a clip in two at this frame. Returns the id of the new right-hand clip, or 0.
int64_t split(Project& project, int64_t id, int64_t frame);

// With ripple, later clips on the track close up the gap left behind.
bool remove(Project& project, int64_t id, bool ripple);

// Moves a clip, taking the free position nearest the one requested.
bool move(Project& project, int64_t id, int track, int64_t start);

// Shifts several clips together along their tracks. Nothing moves if any of them would
// land on another clip, and the shift stops at the start of the timeline.
bool move_group(Project& project, const std::vector<int64_t>& ids, int64_t delta);

// Changes the picture's shape, keeping its shorter side, so 2720x1530 at 9:16 becomes
// 1530x2720. Sizes stay even, as encoders need.
void set_aspect(Project& project, int width_part, int height_part);

// Resizing locks at fill, the size that exactly covers the picture. Pulling a little way
// past it changes nothing, and only pulling further carries on, with no sudden jump.
double magnetic_scale(double requested, double fill);

// Drag a clip's edge to this frame. Trims are limited by the media's length and
// by neighbouring clips. With ripple, later clips shift to follow the change.
bool trim_start(Project& project, int64_t id, int64_t frame, bool ripple);
bool trim_end(Project& project, int64_t id, int64_t frame, bool ripple);

// Returns the nearest clip edge, beat or playhead within threshold, or frame if none is.
// The clip ignore_id adds neither edges nor beats. A negative playhead is left out.
int64_t snap(const Project& project, int64_t frame, int64_t playhead, int64_t ignore_id, int64_t threshold);

// Sorts beats and drops values that are negative or not finite, and any closer than a
// millisecond to the one before, as when loading a file.
void sanitize_beats(std::vector<double>& beats);
// The timeline frame showing this moment of the clip's source, or -1 if that moment lies
// outside the clip's visible part.
int64_t frame_for_source(const Project& project, const Clip& clip, double source_seconds);
// The timeline frames of a clip's beats inside its visible part, in order, with none
// repeated where speed packs two into one frame.
std::vector<int64_t> beat_frames(const Project& project, const Clip& clip);
// Cuts clips at every first, second or fourth beat of the clip beat_clip_id, counting from
// its first visible beat. The targets are the given clips, or, if there are none, every
// video and photo clip that overlaps the beat clip (text such as captions is left alone). The beat clip itself is never cut.
// Returns how many cuts were made.
int cut_to_beats(Project& project, int64_t beat_clip_id, const std::vector<int64_t>& targets, int every);

// Transcripts by media path: every word of the file, in seconds into it, in spoken order.
using Transcripts = std::map<std::string, std::vector<CaptionWord>>;

// One spoken word as it is heard on the timeline.
struct TranscriptWord {
  int64_t clip_id = 0;
  size_t index = 0;  // The word's place in its file's transcript.
  std::string text;
  int64_t start = 0;   // Timeline frames, kept inside the clip.
  int64_t end = 0;     // Exclusive, and at least start + 1.
  int64_t middle = 0;  // The frame holding the middle of the word, which decides whether it is heard.

  bool operator==(const TranscriptWord&) const = default;
};

// A stretch of timeline frames, from start up to but not including end.
struct FrameRange {
  int64_t start = 0;
  int64_t end = 0;

  bool operator==(const FrameRange&) const = default;
};

// The words heard on the timeline, in timeline order: from every clip with sound whose file
// has a transcript, the words whose middle lies in the clip's visible part. A word of one
// file that two tracks play at the same moment is listed once.
std::vector<TranscriptWord> transcript_words(const Project& project, const Transcripts& transcripts);
// True for um, uh, erm, er, ah, hmm, mhm and euh, ignoring case and punctuation.
bool is_filler_word(const std::string& word);
// Clips with words that follow each other with no gap on one track, such as the pieces of
// a clip after cuts, count as one stretch of speech below.
// The time to remove so the chosen words (places in words) are no longer heard. Each run of
// chosen words in a stretch goes from its first word's start to just past its last word,
// taking the pause after it as well, up to 0.25 s. About 50 ms is kept next to the words
// either side that stay.
std::vector<FrameRange> word_cuts(const Project& project, const std::vector<TranscriptWord>& words, const std::vector<size_t>& chosen);
// The time to remove so every pause longer than longer_than seconds lasts keep seconds,
// measured between the words of each stretch and from its edges to its first and last
// word. Clips with no words heard are left alone, and no word of any clip is cut into.
std::vector<FrameRange> pause_cuts(const Project& project, const std::vector<TranscriptWord>& words, double longer_than = 0.75, double keep = 0.25);
// Removes these stretches of time from every track: clips across an edge are cut there, the
// parts inside are removed, and everything later moves up to close the gap. Overlapping
// ranges are merged. Returns how many frames were removed.
int64_t remove_time(Project& project, std::vector<FrameRange> ranges);

// The clip this one dissolves from: right before it on the track, or nullptr.
const Clip* dissolve_source(const Project& project, const Clip& clip);

// True if this clip simply carries on from the one before, as after a plain split.
const Clip* continues_from(const Project& project, const Clip& clip);

// Resolves the tracks into what is on top: at each moment, the highest clip wins.
std::vector<Segment> flatten(const Project& project);

// Everything to draw at this frame, from the bottom layer up.
std::vector<Layer> layers_at(const Project& project, int64_t frame);

// The sound of every clip, to be mixed together.
std::vector<AudioClip> audio_clips(const Project& project);

}  // namespace timeline

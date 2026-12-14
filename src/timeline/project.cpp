#include "timeline/project.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <limits>
#include <set>
#include <tuple>

// Marks labels for the translation tools without needing Qt here.
#ifndef QT_TRANSLATE_NOOP
#define QT_TRANSLATE_NOOP(scope, text) text
#endif

namespace timeline {

namespace {

constexpr double kTextSourceSeconds = 86400;
// How far either side of edge-to-edge the size stays locked. Further on the way out,
// because going past it should take intent.
constexpr double kLockBelow = 0.96;
constexpr double kLockAbove = 1.15;
constexpr double kEaseBelow = 0.86;
constexpr double kEaseAbove = 1.45;

Clip* find_mutable(Project& project, int64_t id) {
  for (Clip& clip : project.clips) {
    if (clip.id == id) return &clip;
  }
  return nullptr;
}

int64_t media_frames(const Project& project, double seconds) {
  // Container durations round slightly, so a small slack avoids losing a frame.
  return static_cast<int64_t>(std::floor(seconds * project.fps + 0.01));
}

bool is_free(const Project& project, int track, int64_t start, int64_t duration, int64_t ignore_id) {
  for (const Clip& clip : project.clips) {
    if (clip.id == ignore_id || clip.track != track) continue;
    if (start < clip.start + clip.duration && clip.start < start + duration) return false;
  }
  return true;
}

int64_t previous_end(const Project& project, const Clip& target) {
  int64_t end = 0;
  for (const Clip& clip : project.clips) {
    if (clip.id != target.id && clip.track == target.track && clip.start < target.start) {
      end = std::max(end, clip.start + clip.duration);
    }
  }
  return end;
}

int64_t next_start(const Project& project, const Clip& target) {
  int64_t start = std::numeric_limits<int64_t>::max();
  for (const Clip& clip : project.clips) {
    if (clip.id != target.id && clip.track == target.track && clip.start > target.start) {
      start = std::min(start, clip.start);
    }
  }
  return start;
}

void shift_later(Project& project, int track, int64_t after, int64_t delta) {
  for (Clip& clip : project.clips) {
    if (clip.track == track && clip.start >= after) clip.start += delta;
  }
}

int64_t first_free_start(const Project& project, int track, int64_t at, int64_t duration) {
  int64_t start = std::max<int64_t>(0, at);
  // Clips are checked in timeline order, so each conflict can only push later.
  std::vector<const Clip*> on_track;
  for (const Clip& clip : project.clips) {
    if (clip.track == track) on_track.push_back(&clip);
  }
  std::sort(on_track.begin(), on_track.end(), [](const Clip* a, const Clip* b) { return a->start < b->start; });
  for (const Clip* clip : on_track) {
    if (start < clip->start + clip->duration && clip->start < start + duration) start = clip->start + clip->duration;
  }
  return start;
}

bool track_accepts(const Project& project, ClipKind kind, int track) {
  if (track < 0 || track >= project.track_count()) return false;
  return (kind == ClipKind::Audio) == is_audio_track(project, track);
}

int64_t insert_clip(Project& project, Clip clip, int64_t at) {
  clip.id = project.next_id++;
  clip.start = first_free_start(project, clip.track, at, clip.duration);
  project.clips.push_back(std::move(clip));
  return project.clips.back().id;
}

// How far through a fade this frame is, from 0 to 1. The first frame isn't fully
// transparent and the last isn't fully opaque, so a fade of n frames has n steps.
double fade_amount(int64_t position, int64_t length) {
  if (length <= 0 || position >= length) return 1;
  return static_cast<double>(position + 1) / static_cast<double>(length + 1);
}

Layer make_layer(const Project& project, const Clip& clip, int64_t frame, double opacity) {
  Layer layer;
  layer.clip_id = clip.id;
  layer.kind = clip.kind;
  layer.path = picture_file(clip);
  layer.frame = frame;
  const double last_frame = std::max(0.0, clip.source_duration - 1.0 / project.fps);
  layer.source_seconds = std::min(source_time(project, clip, frame), last_frame);
  layer.opacity = opacity;
  layer.effects = effects_at(clip.effects, frame - clip.start);
  layer.text = clip.text;
  if (clip.kind == ClipKind::Text) layer.active_word = active_word(clip.text, source_time(project, clip, frame));
  if (clip.effects.remove_background) layer.mask_path = clip.mask_path;
  return layer;
}

// Keyframes kept after a clip's start moves by this many frames on its source.
void shift_keyframes(Effects& effects, int64_t delta) {
  if (delta == 0) return;
  for (auto& [property, keys] : effects.keyframes) {
    for (Keyframe& key : keys) key.frame += delta;
  }
}

std::vector<Keyframe>::iterator key_on(std::vector<Keyframe>& keys, int64_t frame) {
  return std::find_if(keys.begin(), keys.end(), [frame](const Keyframe& key) { return key.frame == frame; });
}

// The first keyframe strictly after this frame.
std::vector<Keyframe>::const_iterator key_after(const std::vector<Keyframe>& keys, int64_t frame) {
  return std::upper_bound(keys.begin(), keys.end(), frame, [](int64_t f, const Keyframe& key) { return f < key.frame; });
}

// The clip's opacity at this timeline frame, before fades.
double opacity_at(const Clip& clip, int64_t frame) {
  const auto found = clip.effects.keyframes.find("opacity");
  if (found == clip.effects.keyframes.end()) return clip.effects.opacity;
  return keyframe_value(found->second, frame - clip.start, clip.effects.opacity);
}

}  // namespace

const std::vector<std::string>& keyframe_properties() {
  static const std::vector<std::string> properties = {"x", "y", "scale", "rotation", "opacity", "speed"};
  return properties;
}

const double* property_field(const Effects& effects, const std::string& property) {
  if (property == "x") return &effects.x;
  if (property == "y") return &effects.y;
  if (property == "scale") return &effects.scale;
  if (property == "rotation") return &effects.rotation;
  if (property == "opacity") return &effects.opacity;
  if (property == "speed") return &effects.speed;
  return nullptr;
}

double* property_field(Effects& effects, const std::string& property) {
  return const_cast<double*>(property_field(static_cast<const Effects&>(effects), property));
}

double clamp_property(const std::string& property, double value) {
  return property == "speed" ? std::clamp(value, kMinSpeed, kMaxSpeed) : value;
}

bool SpeedCurve::is_normal() const {
  return keys.empty() && speed == 1;
}

double SpeedCurve::at(double seconds) const {
  if (keys.empty()) return speed;
  const double frame = seconds * fps;
  if (frame <= static_cast<double>(keys.front().frame)) return keys.front().value;
  if (frame >= static_cast<double>(keys.back().frame)) return keys.back().value;
  const auto after = std::upper_bound(keys.begin(), keys.end(), frame, [](double f, const Keyframe& key) { return f < static_cast<double>(key.frame); });
  const Keyframe& from = *std::prev(after);
  double t = (frame - static_cast<double>(from.frame)) / static_cast<double>(after->frame - from.frame);
  if (from.easing == Easing::EaseInOut) t = t * t * (3 - 2 * t);
  return from.value + (after->value - from.value) * t;
}

namespace {

// The integral of speed over frames, from the first keyframe up to this frame (negative
// before it). Speeds between keyframes follow a straight line or a smoothstep, both of
// which integrate exactly, so long clips gather no rounding drift.
double speed_primitive(const std::vector<Keyframe>& keys, double frame) {
  const double first = static_cast<double>(keys.front().frame);
  if (frame <= first) return keys.front().value * (frame - first);
  double total = 0;
  for (size_t i = 0; i + 1 < keys.size(); ++i) {
    const double a = static_cast<double>(keys[i].frame);
    const double b = static_cast<double>(keys[i + 1].frame);
    const double length = b - a;
    const double u = std::min(frame, b) - a;
    const double t = u / length;
    const double change = keys[i + 1].value - keys[i].value;
    const double shape = keys[i].easing == Easing::EaseInOut ? t * t * t - t * t * t * t / 2 : t * t / 2;
    total += length * (keys[i].value * t + change * shape);
    if (frame <= b) return total;
  }
  return total + keys.back().value * (frame - static_cast<double>(keys.back().frame));
}

}  // namespace

double SpeedCurve::source_seconds(double from, double to) const {
  if (keys.empty()) return speed * (to - from);
  return (speed_primitive(keys, to * fps) - speed_primitive(keys, from * fps)) / fps;
}

double SpeedCurve::time_for_source(double from, double source) const {
  if (keys.empty()) return from + source / speed;
  // Speed stays within its limits, so the answer lies within these bounds.
  double low = from + std::min(source / kMinSpeed, source / kMaxSpeed);
  double high = from + std::max(source / kMinSpeed, source / kMaxSpeed);
  for (int i = 0; i < 80; ++i) {
    const double middle = (low + high) / 2;
    if (source_seconds(from, middle) < source) low = middle;
    else high = middle;
  }
  return (low + high) / 2;
}

SpeedCurve speed_curve(const Project& project, const Clip& clip) {
  SpeedCurve curve;
  curve.speed = clip.effects.speed;
  curve.fps = project.fps;
  if (const auto found = clip.effects.keyframes.find("speed"); found != clip.effects.keyframes.end()) curve.keys = found->second;
  return curve;
}

double source_time(const Project& project, const Clip& clip, int64_t frame) {
  const double offset = static_cast<double>(frame - clip.start) / project.fps;
  if (clip.effects.speed == 1 && !clip.effects.keyframes.count("speed")) return clip.source_in + offset;
  return clip.source_in + speed_curve(project, clip).source_seconds(0, offset);
}

double source_span(const Project& project, const Clip& clip) {
  return source_time(project, clip, clip.start + clip.duration) - clip.source_in;
}

const char* easing_name(Easing easing) {
  return easing == Easing::EaseInOut ? "ease" : "linear";
}

Easing easing_from_name(const std::string& name) {
  return name == "ease" ? Easing::EaseInOut : Easing::Linear;
}

double keyframe_value(const std::vector<Keyframe>& keys, int64_t frame, double fallback) {
  if (keys.empty()) return fallback;
  if (frame <= keys.front().frame) return keys.front().value;
  if (frame >= keys.back().frame) return keys.back().value;
  const auto after = key_after(keys, frame);
  const Keyframe& from = *std::prev(after);
  const Keyframe& to = *after;
  double t = static_cast<double>(frame - from.frame) / static_cast<double>(to.frame - from.frame);
  // Smoothstep: starts and ends at rest, fastest in the middle.
  if (from.easing == Easing::EaseInOut) t = t * t * (3 - 2 * t);
  return from.value + (to.value - from.value) * t;
}

Effects effects_at(const Effects& effects, int64_t offset) {
  Effects result = effects;
  result.keyframes.clear();
  for (const auto& [property, keys] : effects.keyframes) {
    if (double* field = property_field(result, property)) *field = keyframe_value(keys, offset, *field);
  }
  return result;
}

void sanitize_keyframes(KeyframeMap& keyframes) {
  const auto& known = keyframe_properties();
  for (auto it = keyframes.begin(); it != keyframes.end();) {
    auto& keys = it->second;
    std::erase_if(keys, [](const Keyframe& key) { return !std::isfinite(key.value); });
    for (Keyframe& key : keys) key.value = clamp_property(it->first, key.value);
    // A stable sort keeps file order among equal frames, so the last one written wins.
    std::stable_sort(keys.begin(), keys.end(), [](const Keyframe& a, const Keyframe& b) { return a.frame < b.frame; });
    std::vector<Keyframe> unique;
    for (const Keyframe& key : keys) {
      if (!unique.empty() && unique.back().frame == key.frame) unique.back() = key;
      else unique.push_back(key);
    }
    keys = std::move(unique);
    if (std::find(known.begin(), known.end(), it->first) == known.end() || keys.empty()) it = keyframes.erase(it);
    else ++it;
  }
}

bool set_keyframe(Project& project, int64_t clip_id, const std::string& property, int64_t frame, double value) {
  Clip* clip = find_mutable(project, clip_id);
  if (!clip || !property_field(clip->effects, property) || !std::isfinite(value)) return false;
  value = clamp_property(property, value);
  auto& keys = clip->effects.keyframes[property];
  const int64_t offset = frame - clip->start;
  if (auto found = key_on(keys, offset); found != keys.end()) {
    found->value = value;
    return true;
  }
  Keyframe key;
  key.frame = offset;
  key.value = value;
  const auto after = key_after(keys, offset);
  // A new keyframe inside a stretch carries on that stretch's easing.
  if (after != keys.begin()) key.easing = std::prev(after)->easing;
  keys.insert(after, key);
  return true;
}

bool remove_keyframe(Project& project, int64_t clip_id, const std::string& property, int64_t frame) {
  Clip* clip = find_mutable(project, clip_id);
  if (!clip) return false;
  const auto list = clip->effects.keyframes.find(property);
  if (list == clip->effects.keyframes.end()) return false;
  auto& keys = list->second;
  const auto found = key_on(keys, frame - clip->start);
  if (found == keys.end()) return false;
  // The last keyframe's value becomes the plain value, so the picture doesn't jump.
  if (keys.size() == 1) {
    *property_field(clip->effects, property) = found->value;
    clip->effects.keyframes.erase(list);
    return true;
  }
  keys.erase(found);
  return true;
}

bool set_keyframe_easing(Project& project, int64_t clip_id, const std::string& property, int64_t frame, Easing easing) {
  Clip* clip = find_mutable(project, clip_id);
  if (!clip) return false;
  const auto list = clip->effects.keyframes.find(property);
  if (list == clip->effects.keyframes.end()) return false;
  auto& keys = list->second;
  const int64_t offset = frame - clip->start;
  auto after = std::upper_bound(keys.begin(), keys.end(), offset, [](int64_t f, const Keyframe& k) { return f < k.frame; });
  if (after == keys.begin()) return false;
  std::prev(after)->easing = easing;
  return true;
}

int64_t adjacent_keyframe(const Project& project, int64_t clip_id, int64_t frame, bool forward) {
  const Clip* clip = find(project, clip_id);
  if (!clip) return -1;
  int64_t best = -1;
  for (const auto& [property, keys] : clip->effects.keyframes) {
    for (const Keyframe& key : keys) {
      if (key.frame < 0 || key.frame >= clip->duration) continue;
      const int64_t at = clip->start + key.frame;
      if (forward ? at <= frame : at >= frame) continue;
      if (best < 0 || (forward ? at < best : at > best)) best = at;
    }
  }
  return best;
}

// Sizes are fractions of the picture's height unless a label says otherwise.
const std::vector<TransitionInfo>& transition_catalogue() {
  static const std::vector<TransitionInfo> catalogue = {
      {"dissolve", QT_TRANSLATE_NOOP("Vidz", "Dissolve")}, {"wipe", QT_TRANSLATE_NOOP("Vidz", "Wipe")}, {"slide", QT_TRANSLATE_NOOP("Vidz", "Slide")}, {"zoom", QT_TRANSLATE_NOOP("Vidz", "Zoom")},
      {"blur", QT_TRANSLATE_NOOP("Vidz", "Blur")},         {"glitch", QT_TRANSLATE_NOOP("Vidz", "Glitch")}, {"flash", QT_TRANSLATE_NOOP("Vidz", "Flash")},
  };
  return catalogue;
}

int transition_index(const std::string& id) {
  const auto& catalogue = transition_catalogue();
  for (size_t i = 0; i < catalogue.size(); ++i) {
    if (id == catalogue[i].id) return static_cast<int>(i);
  }
  return 0;
}

std::string normalized_transition(const std::string& id) {
  const int index = transition_index(id);
  return index == 0 ? std::string() : std::string(transition_catalogue()[static_cast<size_t>(index)].id);
}

const std::vector<BlendInfo>& blend_catalogue() {
  static const std::vector<BlendInfo> catalogue = {
      {"normal", QT_TRANSLATE_NOOP("Vidz", "Normal")}, {"screen", QT_TRANSLATE_NOOP("Vidz", "Screen")}, {"add", QT_TRANSLATE_NOOP("Vidz", "Add")}, {"multiply", QT_TRANSLATE_NOOP("Vidz", "Multiply")},
  };
  return catalogue;
}

int blend_index(const std::string& id) {
  const auto& catalogue = blend_catalogue();
  for (size_t i = 0; i < catalogue.size(); ++i) {
    if (id == catalogue[i].id) return static_cast<int>(i);
  }
  return 0;
}

std::string normalized_blend(const std::string& id) {
  const int index = blend_index(id);
  return index == 0 ? std::string() : std::string(blend_catalogue()[static_cast<size_t>(index)].id);
}

const std::vector<EffectInfo>& effect_catalogue() {
  static const std::vector<EffectInfo> catalogue = {
      {"blur", QT_TRANSLATE_NOOP("Vidz", "Blur"), {{"radius", QT_TRANSLATE_NOOP("Vidz", "Radius"), 0, 0.03, 0.008}}},
      {"glow",
       "Glow",
       {{"intensity", QT_TRANSLATE_NOOP("Vidz", "Intensity"), 0, 2, 0.8}, {"radius", QT_TRANSLATE_NOOP("Vidz", "Radius"), 0.002, 0.04, 0.016}, {"threshold", QT_TRANSLATE_NOOP("Vidz", "Threshold"), 0, 1, 0.55}}},
      {"rgb_split", QT_TRANSLATE_NOOP("Vidz", "RGB split"), {{"amount", QT_TRANSLATE_NOOP("Vidz", "Amount"), 0, 0.03, 0.006}, {"angle", QT_TRANSLATE_NOOP("Vidz", "Angle"), 0, 360, 0}}},
      {"glitch", QT_TRANSLATE_NOOP("Vidz", "Glitch"), {{"intensity", QT_TRANSLATE_NOOP("Vidz", "Intensity"), 0, 1, 0.3}, {"block", QT_TRANSLATE_NOOP("Vidz", "Block size"), 0.01, 0.2, 0.06}}},
      {"vignette", QT_TRANSLATE_NOOP("Vidz", "Vignette"), {{"amount", QT_TRANSLATE_NOOP("Vidz", "Amount"), 0, 1, 0.5}, {"softness", QT_TRANSLATE_NOOP("Vidz", "Softness"), 0, 1, 0.5}}},
      {"grain", QT_TRANSLATE_NOOP("Vidz", "Film grain"), {{"amount", QT_TRANSLATE_NOOP("Vidz", "Amount"), 0, 1, 0.25}, {"size", QT_TRANSLATE_NOOP("Vidz", "Size"), 1, 4, 1.5}}},
  };
  return catalogue;
}

const EffectInfo* effect_info(const std::string& id) {
  for (const EffectInfo& info : effect_catalogue()) {
    if (id == info.id) return &info;
  }
  return nullptr;
}

double effect_value(const Effect& effect, const std::string& name) {
  for (const auto& [stored_name, value] : effect.params) {
    if (stored_name == name) return value;
  }
  if (const EffectInfo* info = effect_info(effect.id)) {
    for (const EffectParam& param : info->params) {
      if (name == param.name) return param.def;
    }
  }
  return 0;
}

bool set_effect_value(Effect& effect, const std::string& name, double value) {
  const EffectInfo* info = effect_info(effect.id);
  if (!info) return false;
  for (const EffectParam& param : info->params) {
    if (name != param.name) continue;
    if (!std::isfinite(value)) return false;
    value = std::clamp(value, param.min, param.max);
    for (auto& [stored_name, stored] : effect.params) {
      if (stored_name == name) {
        stored = value;
        return true;
      }
    }
    effect.params.emplace_back(name, value);
    return true;
  }
  return false;
}

bool add_effect(Project& project, int64_t clip_id, const std::string& effect_id) {
  Clip* clip = find_mutable(project, clip_id);
  if (!clip || !effect_info(effect_id) || clip->kind == ClipKind::Audio) return false;
  Effect effect;
  effect.id = effect_id;
  clip->effects.fx.push_back(std::move(effect));
  return true;
}

bool remove_effect(Project& project, int64_t clip_id, size_t index) {
  Clip* clip = find_mutable(project, clip_id);
  if (!clip || index >= clip->effects.fx.size()) return false;
  clip->effects.fx.erase(clip->effects.fx.begin() + static_cast<std::ptrdiff_t>(index));
  return true;
}

bool move_effect(Project& project, int64_t clip_id, size_t index, int delta) {
  Clip* clip = find_mutable(project, clip_id);
  if (!clip || index >= clip->effects.fx.size()) return false;
  const int64_t last = static_cast<int64_t>(clip->effects.fx.size()) - 1;
  const int64_t target = std::clamp<int64_t>(static_cast<int64_t>(index) + delta, 0, last);
  if (target == static_cast<int64_t>(index)) return false;
  auto& fx = clip->effects.fx;
  Effect moved = std::move(fx[index]);
  fx.erase(fx.begin() + static_cast<std::ptrdiff_t>(index));
  fx.insert(fx.begin() + static_cast<std::ptrdiff_t>(target), std::move(moved));
  return true;
}

bool set_effect_param(Project& project, int64_t clip_id, size_t index, const std::string& name, double value) {
  Clip* clip = find_mutable(project, clip_id);
  if (!clip || index >= clip->effects.fx.size()) return false;
  return set_effect_value(clip->effects.fx[index], name, value);
}

void sanitize_effects(std::vector<Effect>& fx) {
  std::erase_if(fx, [](const Effect& effect) { return effect_info(effect.id) == nullptr; });
  for (Effect& effect : fx) {
    std::vector<std::pair<std::string, double>> stored;
    stored.swap(effect.params);
    for (const auto& [name, value] : stored) set_effect_value(effect, name, value);
  }
}

const Clip* find(const Project& project, int64_t id) {
  for (const Clip& clip : project.clips) {
    if (clip.id == id) return &clip;
  }
  return nullptr;
}

const std::string& picture_file(const Clip& clip) {
  return clip.playback_path.empty() ? clip.path : clip.playback_path;
}

bool is_audio_track(const Project& project, int track) {
  return track >= project.video_tracks;
}

int64_t track_end(const Project& project, int track) {
  int64_t end = 0;
  for (const Clip& clip : project.clips) {
    if (clip.track == track) end = std::max(end, clip.start + clip.duration);
  }
  return end;
}

int64_t length(const Project& project) {
  int64_t end = 0;
  for (const Clip& clip : project.clips) end = std::max(end, clip.start + clip.duration);
  return end;
}

int64_t add_clip(Project& project, int track, const std::string& path, double source_duration, bool has_audio, int64_t at) {
  if (!track_accepts(project, ClipKind::Video, track)) return 0;
  const int64_t duration = media_frames(project, source_duration);
  if (duration < 1) return 0;
  Clip clip;
  clip.track = track;
  clip.duration = duration;
  clip.path = path;
  clip.source_duration = source_duration;
  clip.has_audio = has_audio;
  return insert_clip(project, std::move(clip), at);
}

int64_t add_audio_clip(Project& project, int track, const std::string& path, double source_duration, int64_t at) {
  if (!track_accepts(project, ClipKind::Audio, track)) return 0;
  const int64_t duration = media_frames(project, source_duration);
  if (duration < 1) return 0;
  Clip clip;
  clip.kind = ClipKind::Audio;
  clip.track = track;
  clip.duration = duration;
  clip.path = path;
  clip.source_duration = source_duration;
  clip.has_audio = true;
  return insert_clip(project, std::move(clip), at);
}

int64_t add_text(Project& project, int track, const TextStyle& style, int64_t duration, int64_t at) {
  if (!track_accepts(project, ClipKind::Text, track) || duration < 1) return 0;
  Clip clip;
  clip.kind = ClipKind::Text;
  clip.track = track;
  clip.duration = duration;
  clip.source_duration = kTextSourceSeconds;
  clip.text = style;
  return insert_clip(project, std::move(clip), at);
}

std::vector<CaptionLine> group_captions(const std::vector<CaptionWord>& words, int max_words, double pause) {
  std::vector<CaptionLine> lines;
  int count = 0;
  const auto ends_sentence = [](const std::string& word) {
    return !word.empty() && (word.back() == '.' || word.back() == '?' || word.back() == '!');
  };
  for (size_t i = 0; i < words.size(); ++i) {
    const CaptionWord& word = words[i];
    if (word.word.empty()) continue;
    if (count == 0) {
      lines.push_back({word.word, word.start, std::max(word.end, word.start), {}});
    } else {
      lines.back().text += ' ' + word.word;
      lines.back().end = std::max(word.end, lines.back().end);
    }
    lines.back().words.push_back(word);
    ++count;
    const bool last = i + 1 == words.size();
    const bool paused = !last && words[i + 1].start - word.end >= pause;
    if (last || paused || count >= max_words || (count >= 4 && ends_sentence(word.word))) count = 0;
  }
  return lines;
}

size_t count_words(const std::string& text) {
  size_t count = 0;
  bool in_word = false;
  for (const char c : text) {
    const bool space = c == ' ' || c == '\t' || c == '\n' || c == '\r';
    if (!space && !in_word) ++count;
    in_word = !space;
  }
  return count;
}

void sanitize_words(std::vector<WordTime>& words) {
  // A word may start before its clip (a caption trimmed to its video), so starts can be negative.
  double previous = -std::numeric_limits<double>::infinity();
  for (WordTime& word : words) {
    if (!std::isfinite(word.start)) word.start = std::isfinite(previous) ? previous : 0;
    word.start = std::max(word.start, previous);
    if (!std::isfinite(word.end) || word.end < word.start) word.end = word.start;
    previous = word.start;
  }
}

int active_word(const TextStyle& style, double seconds) {
  if (!style.caption || !style.highlight || style.words.empty() || style.words.size() != count_words(style.text)) return -1;
  // A word counts as started from the frame it begins in.
  const auto after = std::upper_bound(style.words.begin(), style.words.end(), seconds + 1e-6,
                                      [](double at, const WordTime& word) { return at < word.start; });
  return static_cast<int>(after - style.words.begin()) - 1;
}

int add_captions(Project& project, int64_t clip_id, const std::vector<CaptionLine>& lines) {
  const Clip* source = find(project, clip_id);
  if (!source) return 0;
  const int64_t clip_start = source->start;
  const int64_t clip_end = source->start + source->duration;
  const double source_in = source->source_in;
  const SpeedCurve curve = speed_curve(project, *source);

  struct Span {
    const CaptionLine* line;
    int64_t start;
    int64_t end;
  };
  std::vector<Span> spans;
  for (const CaptionLine& line : lines) {
    const int64_t start = clip_start + static_cast<int64_t>(std::llround(curve.time_for_source(0, line.start - source_in) * project.fps));
    const int64_t end = clip_start + static_cast<int64_t>(std::llround(curve.time_for_source(0, line.end - source_in) * project.fps));
    if (end <= clip_start || start >= clip_end) continue;
    spans.push_back({&line, std::max(start, clip_start), std::min(std::max(end, start + 1), clip_end)});
  }
  if (spans.empty()) return 0;
  // A line ends when the next begins, if it would run over.
  for (size_t i = 0; i + 1 < spans.size(); ++i) spans[i].end = std::min(spans[i].end, spans[i + 1].start);
  std::erase_if(spans, [](const Span& span) { return span.end <= span.start; });
  if (spans.empty()) return 0;

  const int64_t first = spans.front().start;
  const int64_t last = spans.back().end;
  int track = -1;
  for (int candidate = project.video_tracks - 1; candidate >= 0 && track < 0; --candidate) {
    const bool free = std::none_of(project.clips.begin(), project.clips.end(), [&](const Clip& clip) {
      return clip.track == candidate && clip.start < last && first < clip.start + clip.duration;
    });
    if (free) track = candidate;
  }
  if (track < 0) return 0;

  TextStyle style;
  style.caption = true;
  style.size = 0.06;
  // Where a moment of the source lands, in seconds of the timeline.
  const auto timeline_seconds = [&](double source_seconds) {
    return static_cast<double>(clip_start) / project.fps + curve.time_for_source(0, source_seconds - source_in);
  };
  for (const Span& span : spans) {
    style.text = span.line->text;
    style.words.clear();
    style.highlight = false;
    // Words are kept only when there is one per word of text, in order.
    if (!span.line->words.empty() && span.line->words.size() == count_words(style.text)) {
      const double clip_seconds = static_cast<double>(span.start) / project.fps;  // A new text clip's source_in is 0.
      for (const CaptionWord& word : span.line->words) {
        const double start = timeline_seconds(word.start) - clip_seconds;
        style.words.push_back({start, std::max(start, timeline_seconds(word.end) - clip_seconds)});
      }
      // Speech times can go back a little; highlighting needs them in order.
      for (size_t i = 1; i < style.words.size(); ++i) style.words[i].start = std::max(style.words[i].start, style.words[i - 1].start);
      style.highlight = true;
    }
    add_text(project, track, style, span.end - span.start, span.start);
  }
  return static_cast<int>(spans.size());
}

int64_t add_image(Project& project, int track, const std::string& path, int64_t duration, int64_t at) {
  if (!track_accepts(project, ClipKind::Image, track) || duration < 1) return 0;
  Clip clip;
  clip.kind = ClipKind::Image;
  clip.track = track;
  clip.duration = duration;
  clip.path = path;
  // A photo has no length of its own, so it can be stretched as far as anyone likes.
  clip.source_duration = kTextSourceSeconds;
  return insert_clip(project, std::move(clip), at);
}

void change_frame_rate(Project& project, double fps) {
  const double ratio = fps / project.fps;
  const auto convert = [ratio](int64_t frames) { return std::llround(static_cast<double>(frames) * ratio); };
  for (Clip& clip : project.clips) {
    const int64_t end = convert(clip.start + clip.duration);
    const int64_t old_start = clip.start;
    clip.start = convert(clip.start);
    // Keyframes stay at the same moment. Converting their timeline frames rounds them
    // the same way as the clip's new start.
    for (auto& [property, keys] : clip.effects.keyframes) {
      for (Keyframe& key : keys) key.frame = convert(old_start + key.frame) - clip.start;
    }
    sanitize_keyframes(clip.effects.keyframes);
    clip.duration = std::max<int64_t>(1, end - clip.start);
    clip.effects.fade_in = convert(clip.effects.fade_in);
    clip.effects.fade_out = convert(clip.effects.fade_out);
    clip.effects.dissolve_in = convert(clip.effects.dissolve_in);
  }
  project.fps = fps;
}

double standard_frame_rate(double fps) {
  static const double kRates[] = {24000.0 / 1001, 24,  25,  30000.0 / 1001, 30,  48,
                                  50,             60000.0 / 1001, 60, 100, 120000.0 / 1001, 120};
  constexpr double kTolerance = 0.03;
  if (!(fps > 0)) return fps;
  double best = fps;
  double best_error = kTolerance;
  for (const double rate : kRates) {
    const double error = std::abs(fps - rate) / rate;
    if (error < best_error) {
      best = rate;
      best_error = error;
    }
  }
  return best;
}

bool fit_to_source(Project& project, int64_t clip_id, double source_seconds, bool ripple) {
  Clip* clip = find_mutable(project, clip_id);
  if (!clip || clip->kind == ClipKind::Text || clip->kind == ClipKind::Image) return false;
  const SpeedCurve curve = speed_curve(project, *clip);
  const double available = std::max(0.0, clip->source_duration - clip->source_in);
  const double wanted = std::min(source_seconds, available);
  int64_t duration = std::max<int64_t>(1, static_cast<int64_t>(std::floor(curve.time_for_source(0, wanted) * project.fps + 0.01)));
  const int64_t old_end = clip->start + clip->duration;
  if (!ripple) duration = std::min(duration, next_start(project, *clip) - clip->start);
  const int64_t change = duration - clip->duration;
  clip->duration = duration;
  if (ripple && change != 0) shift_later(project, clip->track, old_end, change);
  return true;
}

bool set_speed(Project& project, int64_t clip_id, double speed, bool ripple) {
  Clip* clip = find_mutable(project, clip_id);
  if (!clip || clip->kind == ClipKind::Text || clip->kind == ClipKind::Image || !std::isfinite(speed)) return false;
  const double span = source_span(project, *clip);
  clip->effects.speed = clamp_property("speed", speed);
  return fit_to_source(project, clip_id, span, ripple);
}

int64_t split(Project& project, int64_t id, int64_t frame) {
  Clip* clip = find_mutable(project, id);
  if (!clip || frame <= clip->start || frame >= clip->start + clip->duration) return 0;
  Clip right = *clip;
  const int64_t left_frames = frame - clip->start;
  right.id = project.next_id++;
  right.start = frame;
  right.duration = clip->duration - left_frames;
  right.source_in = source_time(project, *clip, frame);
  // The clip's start and end effects stay at its start and end.
  right.effects.fade_in = 0;
  right.effects.dissolve_in = 0;
  right.effects.transition.clear();
  clip->effects.fade_out = 0;
  // Each half keeps the keyframes on its side. Where the cut falls inside a stretch,
  // both halves get a keyframe at the cut with the value there, so the motion carries on.
  right.effects.keyframes.clear();
  for (auto& [property, keys] : clip->effects.keyframes) {
    const double at_cut = keyframe_value(keys, left_frames, 0);
    const bool on_cut = key_on(keys, left_frames) != keys.end();
    const bool any_before = keys.front().frame < left_frames;
    const bool any_after = keys.back().frame > left_frames;
    std::vector<Keyframe> left_keys;
    std::vector<Keyframe> right_keys;
    Easing cut_easing = Easing::Linear;
    for (const Keyframe& key : keys) {
      if (key.frame < left_frames) cut_easing = key.easing;
      if (key.frame <= left_frames) left_keys.push_back(key);
      if (key.frame >= left_frames) right_keys.push_back({key.frame - left_frames, key.value, key.easing});
    }
    if (!on_cut && any_after) left_keys.push_back({left_frames, at_cut, cut_easing});
    if (!on_cut && any_before) right_keys.insert(right_keys.begin(), Keyframe{0, at_cut, cut_easing});
    keys = std::move(left_keys);
    right.effects.keyframes[property] = std::move(right_keys);
  }
  project.clips.push_back(std::move(right));
  // The push may have moved the clips, so find the left half again.
  find_mutable(project, id)->duration = left_frames;
  return project.clips.back().id;
}

bool remove(Project& project, int64_t id, bool ripple) {
  const Clip* clip = find(project, id);
  if (!clip) return false;
  const int track = clip->track;
  const int64_t end = clip->start + clip->duration;
  const int64_t duration = clip->duration;
  project.clips.erase(project.clips.begin() + (clip - project.clips.data()));
  if (ripple) shift_later(project, track, end, -duration);
  return true;
}

bool move(Project& project, int64_t id, int track, int64_t start) {
  Clip* clip = find_mutable(project, id);
  if (!clip || !track_accepts(project, clip->kind, track)) return false;
  const int64_t wanted = std::max<int64_t>(0, start);

  // The candidates are the request itself, and hard up against each neighbour.
  int64_t best = -1;
  auto consider = [&](int64_t candidate) {
    if (candidate < 0 || !is_free(project, track, candidate, clip->duration, id)) return;
    if (best < 0 || std::llabs(candidate - wanted) < std::llabs(best - wanted)) best = candidate;
  };
  consider(wanted);
  for (const Clip& other : project.clips) {
    if (other.id == id || other.track != track) continue;
    consider(other.start + other.duration);
    consider(other.start - clip->duration);
  }
  if (best < 0) return false;
  clip->track = track;
  clip->start = best;
  return true;
}

bool move_group(Project& project, const std::vector<int64_t>& ids, int64_t delta) {
  const auto in_group = [&](const Clip& clip) { return std::find(ids.begin(), ids.end(), clip.id) != ids.end(); };
  int64_t earliest = std::numeric_limits<int64_t>::max();
  for (const Clip& clip : project.clips) {
    if (in_group(clip)) earliest = std::min(earliest, clip.start);
  }
  if (earliest == std::numeric_limits<int64_t>::max()) return false;
  const int64_t shift = std::max(delta, -earliest);

  for (const Clip& clip : project.clips) {
    if (!in_group(clip)) continue;
    const int64_t start = clip.start + shift;
    for (const Clip& other : project.clips) {
      if (in_group(other) || other.track != clip.track) continue;
      if (start < other.start + other.duration && other.start < start + clip.duration) return false;
    }
  }
  for (Clip& clip : project.clips) {
    if (in_group(clip)) clip.start += shift;
  }
  return true;
}

void set_aspect(Project& project, int width_part, int height_part) {
  if (width_part <= 0 || height_part <= 0) return;
  project.aspect_width = width_part;
  project.aspect_height = height_part;
  const int shorter = std::min(project.width, project.height);
  const auto even = [](double value) { return static_cast<int>(std::lround(value / 2.0)) * 2; };
  if (width_part >= height_part) {
    project.height = even(shorter);
    project.width = even(static_cast<double>(shorter) * width_part / height_part);
  } else {
    project.width = even(shorter);
    project.height = even(static_cast<double>(shorter) * height_part / width_part);
  }
}

double magnetic_scale(double requested, double fill) {
  if (fill <= 0) return requested;
  const double lock_from = fill * kLockBelow;
  const double lock_to = fill * kLockAbove;
  if (requested >= lock_from && requested <= lock_to) return fill;
  // Just outside the lock the size eases over to the pointer again. Further out it
  // matches the pointer exactly, so that no resize jumps when it begins.
  const double ease_from = fill * kEaseBelow;
  const double ease_to = fill * kEaseAbove;
  if (requested > lock_to && requested < ease_to) {
    return fill + (requested - lock_to) * (ease_to - fill) / (ease_to - lock_to);
  }
  if (requested < lock_from && requested > ease_from) {
    return ease_from + (requested - ease_from) * (fill - ease_from) / (lock_from - ease_from);
  }
  return requested;
}

bool trim_start(Project& project, int64_t id, int64_t frame, bool ripple) {
  Clip* clip = find_mutable(project, id);
  if (!clip) return false;
  const int64_t end = clip->start + clip->duration;
  const SpeedCurve curve = speed_curve(project, *clip);
  // At its own speed the clip can reach back one frame per frame of source before it.
  const auto available_before = curve.is_normal() ? static_cast<int64_t>(std::floor(clip->source_in * project.fps + 0.01))
                                                  : static_cast<int64_t>(std::floor(-curve.time_for_source(0, -clip->source_in) * project.fps + 0.01));
  int64_t lowest = clip->start - available_before;
  // A rippled trim moves the clips after this one, so neighbours can't block it.
  if (!ripple) lowest = std::max(lowest, previous_end(project, *clip));
  const int64_t edge = std::clamp(frame, lowest, end - 1);
  const int64_t change = edge - clip->start;
  if (change == 0) return true;

  if (curve.is_normal()) clip->source_in += static_cast<double>(change) / project.fps;
  else clip->source_in = std::max(0.0, clip->source_in + curve.source_seconds(0, static_cast<double>(change) / project.fps));
  clip->duration -= change;
  // Keyframes stay on the same source frames.
  shift_keyframes(clip->effects, -change);
  if (ripple) {
    shift_later(project, clip->track, end, -change);
  } else {
    clip->start = edge;
  }
  return true;
}

bool trim_end(Project& project, int64_t id, int64_t frame, bool ripple) {
  Clip* clip = find_mutable(project, id);
  if (!clip) return false;
  const int64_t old_end = clip->start + clip->duration;
  int64_t highest = 0;
  const SpeedCurve curve = speed_curve(project, *clip);
  if (curve.is_normal()) {
    const int64_t used_before = std::llround(clip->source_in * project.fps);
    highest = clip->start + std::max<int64_t>(1, media_frames(project, clip->source_duration) - used_before);
  } else {
    // The frames it takes to play the rest of the media, with the same slack as media_frames.
    const double seconds = curve.time_for_source(0, clip->source_duration - clip->source_in);
    highest = clip->start + std::max<int64_t>(1, static_cast<int64_t>(std::floor(seconds * project.fps + 0.01)));
  }
  if (!ripple) highest = std::min(highest, next_start(project, *clip));
  const int64_t edge = std::clamp(frame, clip->start + 1, highest);
  const int64_t change = edge - old_end;
  if (change == 0) return true;

  clip->duration += change;
  if (ripple) shift_later(project, clip->track, old_end, change);
  return true;
}

int64_t snap(const Project& project, int64_t frame, int64_t playhead, int64_t ignore_id, int64_t threshold) {
  int64_t best = frame;
  int64_t best_distance = threshold + 1;
  auto consider = [&](int64_t candidate) {
    const int64_t distance = std::llabs(candidate - frame);
    if (distance < best_distance) {
      best_distance = distance;
      best = candidate;
    }
  };
  consider(0);
  if (playhead >= 0) consider(playhead);
  for (const Clip& clip : project.clips) {
    if (clip.id == ignore_id) continue;
    consider(clip.start);
    consider(clip.start + clip.duration);
    // Only clips near the frame can have a beat within reach.
    if (!clip.beats.empty() && frame >= clip.start - threshold && frame <= clip.start + clip.duration + threshold) {
      for (const int64_t beat : beat_frames(project, clip)) consider(beat);
    }
  }
  return best;
}

void sanitize_beats(std::vector<double>& beats) {
  std::erase_if(beats, [](double beat) { return !std::isfinite(beat) || beat < 0; });
  std::sort(beats.begin(), beats.end());
  std::vector<double> kept;
  kept.reserve(beats.size());
  for (const double beat : beats) {
    if (kept.empty() || beat - kept.back() >= 0.001) kept.push_back(beat);
  }
  beats = std::move(kept);
}

int64_t frame_for_source(const Project& project, const Clip& clip, double source_seconds) {
  const double source = source_seconds - clip.source_in;
  if (source < 0) return -1;
  const SpeedCurve curve = speed_curve(project, clip);
  const double offset = curve.is_normal() ? source : curve.time_for_source(0, source);
  const int64_t frame = clip.start + std::llround(offset * project.fps);
  return frame >= clip.start && frame < clip.start + clip.duration ? frame : -1;
}

std::vector<int64_t> beat_frames(const Project& project, const Clip& clip) {
  std::vector<int64_t> frames;
  if (clip.beats.empty()) return frames;
  // Only beats inside the played stretch of source can show.
  const double from = clip.source_in;
  const double to = clip.source_in + source_span(project, clip);
  for (auto it = std::lower_bound(clip.beats.begin(), clip.beats.end(), from - 1.0 / project.fps); it != clip.beats.end() && *it <= to; ++it) {
    const int64_t frame = frame_for_source(project, clip, *it);
    if (frame >= 0 && (frames.empty() || frame > frames.back())) frames.push_back(frame);
  }
  return frames;
}

int cut_to_beats(Project& project, int64_t beat_clip_id, const std::vector<int64_t>& targets, int every) {
  const Clip* beat_clip = find(project, beat_clip_id);
  if (!beat_clip || every < 1) return 0;
  const std::vector<int64_t> beats = beat_frames(project, *beat_clip);
  const int64_t from = beat_clip->start;
  const int64_t to = beat_clip->start + beat_clip->duration;
  std::vector<int64_t> pieces;  // The latest piece of each target, which later cuts fall in.
  for (const int64_t id : targets) {
    if (id != beat_clip_id && find(project, id)) pieces.push_back(id);
  }
  if (targets.empty()) {
    for (const Clip& clip : project.clips) {
      if (clip.id != beat_clip_id && (clip.kind == ClipKind::Video || clip.kind == ClipKind::Image) && clip.start < to && clip.start + clip.duration > from) pieces.push_back(clip.id);
    }
  }
  int cuts = 0;
  for (size_t i = 0; i < beats.size(); i += static_cast<size_t>(every)) {
    for (int64_t& piece : pieces) {
      if (const int64_t right = split(project, piece, beats[i])) {
        piece = right;
        ++cuts;
      }
    }
  }
  return cuts;
}

namespace {

bool plays_sound(const Clip& clip) {
  return (clip.kind == ClipKind::Video && clip.has_audio) || clip.kind == ClipKind::Audio;
}

// Speech heard as one stretch: clips with words that follow each other with no gap on
// one track, as the pieces of a clip after cuts do.
struct SpeechRun {
  int64_t start = 0;
  int64_t end = 0;
  std::vector<size_t> places;  // Places in words, in timeline order.
};

std::vector<SpeechRun> speech_runs(const Project& project, const std::vector<TranscriptWord>& words) {
  std::map<int64_t, std::vector<size_t>> by_clip;
  for (size_t i = 0; i < words.size(); ++i) by_clip[words[i].clip_id].push_back(i);
  std::vector<const Clip*> clips;
  for (const auto& entry : by_clip) {
    if (const Clip* clip = find(project, entry.first)) clips.push_back(clip);
  }
  std::sort(clips.begin(), clips.end(), [](const Clip* a, const Clip* b) { return a->track != b->track ? a->track < b->track : a->start < b->start; });
  std::vector<SpeechRun> runs;
  int track = -1;
  for (const Clip* clip : clips) {
    if (runs.empty() || clip->track != track || clip->start != runs.back().end) runs.push_back({clip->start, clip->start, {}});
    track = clip->track;
    SpeechRun& run = runs.back();
    run.end = clip->start + clip->duration;
    const std::vector<size_t>& places = by_clip[clip->id];
    run.places.insert(run.places.end(), places.begin(), places.end());
  }
  return runs;
}

// Ranges sorted by start, with overlapping and touching ones joined and empty ones dropped.
std::vector<FrameRange> merged(std::vector<FrameRange> ranges) {
  std::erase_if(ranges, [](const FrameRange& range) { return range.end <= range.start; });
  std::sort(ranges.begin(), ranges.end(), [](const FrameRange& a, const FrameRange& b) { return a.start < b.start; });
  std::vector<FrameRange> joined;
  for (const FrameRange& range : ranges) {
    if (!joined.empty() && range.start <= joined.back().end) joined.back().end = std::max(joined.back().end, range.end);
    else joined.push_back(range);
  }
  return joined;
}

}  // namespace

std::vector<TranscriptWord> transcript_words(const Project& project, const Transcripts& transcripts) {
  std::vector<const Clip*> clips;
  for (const Clip& clip : project.clips) {
    if (plays_sound(clip) && transcripts.count(clip.path)) clips.push_back(&clip);
  }
  // Lower tracks first, so a word played twice is listed from the picture's own sound.
  std::sort(clips.begin(), clips.end(), [](const Clip* a, const Clip* b) { return a->track != b->track ? a->track < b->track : a->start < b->start; });

  std::vector<TranscriptWord> words;
  std::set<std::tuple<std::string, size_t, int64_t>> seen;
  for (const Clip* clip : clips) {
    const std::vector<CaptionWord>& spoken = transcripts.at(clip->path);
    const SpeedCurve curve = speed_curve(project, *clip);
    const bool normal = curve.is_normal();
    const double from = clip->source_in;
    const double to = clip->source_in + source_span(project, *clip);
    const int64_t clip_end = clip->start + clip->duration;
    // Where a moment of the source lands, in frames of the timeline.
    const auto frame_at = [&](double source_seconds) {
      const double offset = source_seconds - clip->source_in;
      return static_cast<double>(clip->start) + (normal ? offset : curve.time_for_source(0, offset)) * project.fps;
    };
    for (size_t i = 0; i < spoken.size(); ++i) {
      const CaptionWord& word = spoken[i];
      const double end = std::max(word.start, word.end);
      const double middle = (word.start + end) / 2;
      if (!std::isfinite(middle) || middle < from || middle >= to) continue;
      TranscriptWord heard;
      heard.clip_id = clip->id;
      heard.index = i;
      heard.text = word.word;
      heard.middle = std::clamp(static_cast<int64_t>(std::floor(frame_at(middle))), clip->start, clip_end - 1);
      heard.start = std::clamp(static_cast<int64_t>(std::llround(frame_at(word.start))), clip->start, heard.middle);
      heard.end = std::clamp(static_cast<int64_t>(std::llround(frame_at(end))), heard.middle + 1, clip_end);
      if (!seen.insert({clip->path, i, heard.start}).second) continue;
      words.push_back(std::move(heard));
    }
  }
  std::stable_sort(words.begin(), words.end(), [](const TranscriptWord& a, const TranscriptWord& b) { return a.start < b.start; });
  return words;
}

bool is_filler_word(const std::string& word) {
  std::string plain;
  for (const char c : word) {
    const auto byte = static_cast<unsigned char>(c);
    if (std::isalpha(byte)) plain += static_cast<char>(std::tolower(byte));
  }
  static const std::set<std::string> fillers{"um", "uh", "erm", "er", "ah", "hmm", "mhm", "euh"};
  return fillers.count(plain) > 0;
}

std::vector<FrameRange> word_cuts(const Project& project, const std::vector<TranscriptWord>& words, const std::vector<size_t>& chosen) {
  std::vector<bool> cut(words.size(), false);
  for (const size_t place : chosen) {
    if (place < words.size()) cut[place] = true;
  }
  const int64_t pad = std::llround(0.05 * project.fps);
  const int64_t after = std::llround(0.25 * project.fps);
  std::vector<FrameRange> ranges;
  for (const SpeechRun& run : speech_runs(project, words)) {
    const std::vector<size_t>& places = run.places;
    for (size_t i = 0; i < places.size(); ++i) {
      if (!cut[places[i]]) continue;
      size_t j = i;
      while (j + 1 < places.size() && cut[places[j + 1]]) ++j;
      const TranscriptWord& first = words[places[i]];
      const TranscriptWord& last = words[places[j]];
      int64_t start = first.start;
      if (i > 0) start = std::max(start, words[places[i - 1]].end + pad);
      int64_t end = last.end + after;
      if (j + 1 < places.size()) end = std::min(end, words[places[j + 1]].start - pad);
      // The middles always go, so a cut word is never left half heard.
      start = std::max(std::min(start, first.middle), run.start);
      end = std::min(std::max(end, last.middle + 1), run.end);
      ranges.push_back({start, end});
      i = j;
    }
  }
  return merged(std::move(ranges));
}

std::vector<FrameRange> pause_cuts(const Project& project, const std::vector<TranscriptWord>& words, double longer_than, double keep) {
  const int64_t longest = std::llround(longer_than * project.fps);
  const int64_t kept = std::max<int64_t>(1, std::llround(keep * project.fps));
  const int64_t kept_before = kept / 2;  // Of a pause between words, the part after the first word.
  std::vector<FrameRange> ranges;
  // The rest of each stretch of speech, which no other stretch's pause may cut into.
  std::vector<FrameRange> keeps;
  for (const SpeechRun& run : speech_runs(project, words)) {
    const std::vector<size_t>& places = run.places;
    if (places.empty()) continue;
    const int64_t clip_end = run.end;
    std::vector<FrameRange> own;
    if (words[places.front()].start - run.start > longest) own.push_back({run.start, words[places.front()].start - kept});
    int64_t heard_until = words[places.front()].end;
    for (size_t i = 1; i < places.size(); ++i) {
      const TranscriptWord& next = words[places[i]];
      if (next.start - heard_until > longest) own.push_back({heard_until + kept_before, next.start - (kept - kept_before)});
      heard_until = std::max(heard_until, next.end);
    }
    if (clip_end - heard_until > longest) own.push_back({heard_until + kept, clip_end});
    int64_t from = run.start;
    for (const FrameRange& cut : own) {
      keeps.push_back({from, cut.start});
      from = cut.end;
    }
    keeps.push_back({from, clip_end});
    ranges.insert(ranges.end(), own.begin(), own.end());
  }
  // Another clip may be speaking during this one's pause.
  std::vector<FrameRange> pieces = merged(std::move(ranges));
  for (const FrameRange& keep_range : merged(std::move(keeps))) {
    std::vector<FrameRange> next;
    for (const FrameRange& part : pieces) {
      if (keep_range.end <= part.start || keep_range.start >= part.end) {
        next.push_back(part);
        continue;
      }
      if (keep_range.start > part.start) next.push_back({part.start, keep_range.start});
      if (keep_range.end < part.end) next.push_back({keep_range.end, part.end});
    }
    pieces = std::move(next);
  }
  return merged(std::move(pieces));
}

int64_t remove_time(Project& project, std::vector<FrameRange> ranges) {
  ranges = merged(std::move(ranges));
  int64_t removed = 0;
  // Latest first, so earlier ranges are still where they were asked for.
  for (auto range = ranges.rbegin(); range != ranges.rend(); ++range) {
    const int64_t from = std::max<int64_t>(0, range->start);
    const int64_t to = std::min(range->end, length(project));
    if (to <= from) continue;
    std::vector<int64_t> touched;
    for (const Clip& clip : project.clips) {
      if (clip.start < to && clip.start + clip.duration > from) touched.push_back(clip.id);
    }
    for (int64_t piece : touched) {
      if (find(project, piece)->start < from) piece = split(project, piece, from);
      const Clip* inside = find(project, piece);
      if (!inside) continue;
      if (inside->start + inside->duration > to) split(project, piece, to);
      remove(project, piece, false);
    }
    for (Clip& clip : project.clips) {
      if (clip.start >= to) clip.start -= to - from;
    }
    removed += to - from;
  }
  return removed;
}

const Clip* dissolve_source(const Project& project, const Clip& clip) {
  for (const Clip& other : project.clips) {
    if (other.track == clip.track && other.start + other.duration == clip.start) return &other;
  }
  return nullptr;
}

const Clip* continues_from(const Project& project, const Clip& clip) {
  if (clip.kind != ClipKind::Video || clip.effects.dissolve_in > 0) return nullptr;
  const Clip* before = dissolve_source(project, clip);
  if (!before || before->kind != ClipKind::Video || before->path != clip.path) return nullptr;
  const double before_end = source_time(project, *before, before->start + before->duration);
  return std::abs(clip.source_in - before_end) < 1.5 / project.fps ? before : nullptr;
}

std::vector<Segment> flatten(const Project& project) {
  std::set<int64_t> edges;
  for (const Clip& clip : project.clips) {
    if (clip.kind == ClipKind::Audio) continue;
    edges.insert(clip.start);
    edges.insert(clip.start + clip.duration);
  }

  std::vector<Segment> segments;
  for (auto edge = edges.begin(); edge != edges.end(); ++edge) {
    const auto next = std::next(edge);
    if (next == edges.end()) break;
    const Clip* top = nullptr;
    for (const Clip& clip : project.clips) {
      if (clip.kind == ClipKind::Audio) continue;
      const bool covers = clip.start <= *edge && *edge < clip.start + clip.duration;
      if (covers && (!top || clip.track > top->track)) top = &clip;
    }
    if (!top) continue;

    // A clip broken up only by other clips' edges stays a single segment.
    if (!segments.empty() && segments.back().clip_id == top->id &&
        segments.back().start + segments.back().duration == *edge) {
      segments.back().duration += *next - *edge;
      continue;
    }
    Segment segment;
    segment.clip_id = top->id;
    segment.path = top->path;
    segment.source_in = source_time(project, *top, *edge);
    segment.start = *edge;
    segment.duration = *next - *edge;
    segment.has_audio = top->has_audio;
    segments.push_back(std::move(segment));
  }
  return segments;
}

std::vector<Layer> layers_at(const Project& project, int64_t frame) {
  std::vector<const Clip*> covering;
  for (const Clip& clip : project.clips) {
    if (clip.kind != ClipKind::Audio && clip.start <= frame && frame < clip.start + clip.duration) covering.push_back(&clip);
  }
  std::sort(covering.begin(), covering.end(), [](const Clip* a, const Clip* b) { return a->track < b->track; });

  std::vector<Layer> layers;
  for (const Clip* clip : covering) {
    const int64_t position = frame - clip->start;
    const int64_t remaining = clip->start + clip->duration - 1 - frame;
    double opacity = opacity_at(*clip, frame) * fade_amount(position, clip->effects.fade_in) * fade_amount(remaining, clip->effects.fade_out);

    // During a transition, the outgoing clip plays on as this one comes in.
    if (clip->effects.dissolve_in > 0 && position < clip->effects.dissolve_in) {
      const Clip* outgoing = dissolve_source(project, *clip);
      if (outgoing && outgoing->kind == ClipKind::Audio) outgoing = nullptr;
      const double progress = fade_amount(position, clip->effects.dissolve_in);
      const int mode = transition_index(clip->effects.transition);
      if (outgoing && mode != 0) {
        // The compositor mixes the pair, so the incoming layer keeps its own full opacity.
        Layer from = make_layer(project, *outgoing, frame, opacity_at(*outgoing, frame));
        from.transition_role = 1;
        from.transition_mode = mode;
        from.transition_progress = progress;
        layers.push_back(std::move(from));
        Layer to = make_layer(project, *clip, frame, opacity);
        to.transition_role = 2;
        to.transition_mode = mode;
        to.transition_progress = progress;
        layers.push_back(std::move(to));
        continue;
      }
      // A dissolve fades the incoming clip in over the outgoing one.
      if (outgoing) layers.push_back(make_layer(project, *outgoing, frame, opacity_at(*outgoing, frame)));
      opacity *= progress;
    }
    layers.push_back(make_layer(project, *clip, frame, opacity));
  }
  return layers;
}

std::vector<AudioClip> audio_clips(const Project& project) {
  std::vector<AudioClip> sounds;
  for (const Clip& clip : project.clips) {
    if (!clip.has_audio || clip.path.empty()) continue;
    AudioClip sound;
    sound.path = clip.path;
    sound.source_in = clip.source_in;
    if (!clip.effects.enhance.empty() && !clip.sound_path.empty()) {
      const double strength = std::clamp(clip.effects.enhance_strength, 0.0, 1.0);
      if (strength >= 1) {
        sound.path = clip.sound_path;
        sound.mix = clip.sound_gain;
      } else if (strength <= 0) {
        sound.mix = clip.original_gain;
      } else {
        sound.path = clip.sound_path;
        sound.mix = strength * clip.sound_gain;
        sound.blend_path = clip.path;
        sound.blend_mix = (1 - strength) * clip.original_gain;
      }
    }
    sound.speed = speed_curve(project, clip);
    sound.start = static_cast<double>(clip.start) / project.fps;
    sound.duration = static_cast<double>(clip.duration) / project.fps;
    sound.volume = clip.effects.volume;
    sound.fade_in = static_cast<double>(std::max(clip.effects.fade_in, clip.effects.dissolve_in)) / project.fps;
    sound.fade_out = static_cast<double>(clip.effects.fade_out) / project.fps;

    // During a dissolve, the outgoing clip's sound also carries on and fades away.
    for (const Clip& next : project.clips) {
      if (next.track == clip.track && next.start == clip.start + clip.duration && next.effects.dissolve_in > 0) {
        const double overlap = static_cast<double>(next.effects.dissolve_in) / project.fps;
        // Seconds of timeline the rest of the media lasts at the speed the clip ends with.
        const double available = (clip.source_duration - source_time(project, clip, clip.start + clip.duration)) / sound.speed.at(sound.duration);
        const double extra = std::clamp(overlap, 0.0, std::max(0.0, available));
        sound.duration += extra;
        sound.fade_out = extra;
      }
    }
    sounds.push_back(std::move(sound));
  }
  std::sort(sounds.begin(), sounds.end(), [](const AudioClip& a, const AudioClip& b) { return a.start < b.start; });
  return sounds;
}

}  // namespace timeline

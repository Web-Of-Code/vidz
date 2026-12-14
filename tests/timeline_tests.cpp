// Tests for the edit logic. Each test builds a small project at 10 FPS, so one
// frame is 0.1 seconds and the expected values are easy to read.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <cstdio>
#include <string>

#include <vector>

#include "engine/beat_detect.h"
#include "engine/loudness.h"
#include "engine/time_stretch.h"
#include "timeline/project.h"

using namespace timeline;

namespace {

int g_failures = 0;
int g_checks = 0;

void check(bool passed, const char* test, int line) {
  ++g_checks;
  if (!passed) {
    ++g_failures;
    std::printf("FAILED %s, line %d\n", test, line);
  }
}

#define CHECK(condition) check((condition), __func__, __LINE__)

bool near(double a, double b) {
  return std::abs(a - b) < 1e-9;
}

Project make_project() {
  Project project;
  project.fps = 10;
  return project;
}

// Adds a 10 second clip, which is 100 frames long.
int64_t add(Project& project, int track = 0, int64_t at = 0) {
  return add_clip(project, track, "a.mp4", 10.0, true, at);
}

void add_places_clip_and_avoids_overlap() {
  Project project = make_project();
  const int64_t first = add(project);
  const int64_t second = add(project, 0, 50);
  CHECK(find(project, first)->start == 0);
  CHECK(find(project, first)->duration == 100);
  CHECK(find(project, second)->start == 100);
  CHECK(length(project) == 200);
  CHECK(add_clip(project, 9, "a.mp4", 10.0, true, 0) == 0);
  CHECK(add_clip(project, 0, "a.mp4", 0.0, true, 0) == 0);
}

void add_fits_into_a_gap_only_when_there_is_room() {
  Project project = make_project();
  add(project, 0, 0);
  add(project, 0, 150);
  const int64_t third = add_clip(project, 0, "b.mp4", 2.0, false, 110);
  CHECK(find(project, third)->start == 110);
  const int64_t fourth = add_clip(project, 0, "c.mp4", 8.0, false, 110);
  CHECK(find(project, fourth)->start == 250);
}

void split_keeps_every_frame_of_the_source() {
  Project project = make_project();
  const int64_t left = add(project, 0, 20);
  const int64_t right = split(project, left, 50);
  CHECK(right != 0);
  CHECK(find(project, left)->start == 20);
  CHECK(find(project, left)->duration == 30);
  CHECK(find(project, right)->start == 50);
  CHECK(find(project, right)->duration == 70);
  CHECK(near(find(project, right)->source_in, 3.0));
}

void split_refuses_a_clip_edge() {
  Project project = make_project();
  const int64_t id = add(project, 0, 20);
  CHECK(split(project, id, 20) == 0);
  CHECK(split(project, id, 120) == 0);
  CHECK(split(project, 999, 50) == 0);
  CHECK(project.clips.size() == 1);
}

void remove_leaves_a_gap_unless_rippled() {
  Project project = make_project();
  const int64_t a = add(project, 0, 0);
  const int64_t b = add(project, 0, 100);
  const int64_t c = add(project, 0, 200);
  const int64_t other_track = add(project, 1, 300);
  CHECK(remove(project, b, false));
  CHECK(find(project, c)->start == 200);
  CHECK(remove(project, a, true));
  CHECK(find(project, c)->start == 100);
  CHECK(find(project, other_track)->start == 300);
  CHECK(!remove(project, 999, false));
}

void move_takes_the_nearest_free_position() {
  Project project = make_project();
  const int64_t a = add(project, 0, 0);
  const int64_t b = add(project, 0, 300);
  CHECK(move(project, a, 0, 150));
  CHECK(find(project, a)->start == 150);
  CHECK(move(project, a, 0, 280));
  CHECK(find(project, a)->start == 200);
  CHECK(move(project, a, 0, 350));
  CHECK(find(project, a)->start == 400);
  CHECK(move(project, a, 0, -50));
  CHECK(find(project, a)->start == 0);
  CHECK(move(project, b, 1, 10));
  CHECK(find(project, b)->track == 1);
  CHECK(find(project, b)->start == 10);
  CHECK(!move(project, b, 9, 0));
}

void trim_start_changes_source_and_keeps_picture_in_place() {
  Project project = make_project();
  const int64_t id = add(project, 0, 10);
  CHECK(trim_start(project, id, 30, false));
  const Clip* clip = find(project, id);
  CHECK(clip->start == 30);
  CHECK(clip->duration == 80);
  CHECK(near(clip->source_in, 2.0));
}

void trim_start_stops_at_the_media_and_the_previous_clip() {
  Project project = make_project();
  const int64_t first = add(project, 0, 0);
  const int64_t id = add(project, 0, 120);
  CHECK(trim_start(project, id, 150, false));
  CHECK(trim_start(project, id, 110, false));
  CHECK(find(project, id)->start == 120);
  CHECK(near(find(project, id)->source_in, 0.0));
  CHECK(trim_start(project, id, 170, false));
  CHECK(trim_start(project, id, 0, false));
  CHECK(find(project, id)->start == 120);

  remove(project, first, false);
  CHECK(trim_start(project, id, 500, false));
  CHECK(find(project, id)->duration == 1);
}

void trim_end_stops_at_the_media_and_the_next_clip() {
  Project project = make_project();
  const int64_t id = add(project, 0, 0);
  const int64_t next = add(project, 0, 150);
  CHECK(trim_end(project, id, 40, false));
  CHECK(find(project, id)->duration == 40);
  CHECK(trim_end(project, id, 500, false));
  CHECK(find(project, id)->duration == 100);
  remove(project, next, false);
  CHECK(trim_end(project, id, 0, false));
  CHECK(find(project, id)->duration == 1);
}

void ripple_trims_move_later_clips() {
  Project project = make_project();
  const int64_t a = add(project, 0, 0);
  const int64_t b = add(project, 0, 100);
  const int64_t c = add(project, 1, 100);
  CHECK(trim_end(project, a, 60, true));
  CHECK(find(project, a)->duration == 60);
  CHECK(find(project, b)->start == 60);
  CHECK(find(project, c)->start == 100);

  CHECK(trim_start(project, a, 20, true));
  CHECK(find(project, a)->start == 0);
  CHECK(find(project, a)->duration == 40);
  CHECK(near(find(project, a)->source_in, 2.0));
  CHECK(find(project, b)->start == 40);

  CHECK(trim_start(project, a, -20, true));
  CHECK(find(project, a)->duration == 60);
  CHECK(find(project, b)->start == 60);
}

void trim_end_respects_earlier_source_trim() {
  Project project = make_project();
  const int64_t id = add(project, 0, 0);
  trim_start(project, id, 30, false);
  CHECK(trim_end(project, id, 500, false));
  CHECK(find(project, id)->start + find(project, id)->duration == 100);
}

void snap_finds_nearest_edge_within_threshold() {
  Project project = make_project();
  const int64_t a = add(project, 0, 100);
  CHECK(snap(project, 98, 500, 0, 5) == 100);
  CHECK(snap(project, 204, 500, 0, 5) == 200);
  CHECK(snap(project, 150, 152, 0, 5) == 152);
  CHECK(snap(project, 150, 500, 0, 5) == 150);
  CHECK(snap(project, 3, 500, 0, 5) == 0);
  CHECK(snap(project, 98, 500, a, 5) == 98);
}

void flatten_prefers_the_higher_track() {
  Project project = make_project();
  const int64_t low = add(project, 0, 0);
  const int64_t high = add_clip(project, 1, "b.mp4", 2.0, false, 30);
  const std::vector<Segment> segments = flatten(project);
  CHECK(segments.size() == 3);
  CHECK(segments[0].clip_id == low && segments[0].start == 0 && segments[0].duration == 30);
  CHECK(segments[1].clip_id == high && segments[1].start == 30 && segments[1].duration == 20);
  CHECK(segments[2].clip_id == low && segments[2].start == 50 && segments[2].duration == 50);
  CHECK(near(segments[2].source_in, 5.0));
  CHECK(!segments[1].has_audio);
}

void flatten_keeps_gaps_and_does_not_break_covered_edges() {
  Project project = make_project();
  add(project, 0, 10);
  add_clip(project, 1, "b.mp4", 2.0, false, 300);
  std::vector<Segment> segments = flatten(project);
  CHECK(segments.size() == 2);
  CHECK(segments[0].start == 10 && segments[0].duration == 100);
  CHECK(segments[1].start == 300);

  Project covering = make_project();
  const int64_t high = add(covering, 1, 0);
  add_clip(covering, 0, "b.mp4", 2.0, false, 30);
  segments = flatten(covering);
  CHECK(segments.size() == 1);
  CHECK(segments[0].clip_id == high && segments[0].duration == 100);
}

void flatten_of_an_empty_project_is_empty() {
  CHECK(flatten(make_project()).empty());
  CHECK(length(make_project()) == 0);
}

void tracks_only_accept_the_right_kind_of_clip() {
  Project project = make_project();
  const int a1 = project.video_tracks;
  CHECK(add_clip(project, a1, "a.mp4", 10.0, true, 0) == 0);
  CHECK(add_audio_clip(project, 0, "m.mp3", 10.0, 0) == 0);
  const int64_t music = add_audio_clip(project, a1, "m.mp3", 10.0, 0);
  const int64_t video = add(project);
  TextStyle style;
  CHECK(add_text(project, a1, style, 50, 0) == 0);
  CHECK(!move(project, music, 0, 0));
  CHECK(!move(project, video, a1, 0));
  CHECK(move(project, music, a1 + 1, 30));
  CHECK(find(project, music)->track == a1 + 1);
}

void layers_stack_from_the_bottom_up() {
  Project project = make_project();
  const int64_t low = add(project, 0, 0);
  const int64_t high = add(project, 2, 20);
  add_audio_clip(project, project.video_tracks, "m.mp3", 10.0, 0);
  std::vector<Layer> layers = layers_at(project, 10);
  CHECK(layers.size() == 1);
  CHECK(layers[0].clip_id == low);
  layers = layers_at(project, 30);
  CHECK(layers.size() == 2);
  CHECK(layers[0].clip_id == low);
  CHECK(layers[1].clip_id == high);
  CHECK(near(layers[1].source_seconds, 1.0));
  CHECK(layers_at(project, 500).empty());
}

void opacity_and_fades_combine() {
  Project project = make_project();
  const int64_t id = add(project, 0, 0);
  Clip* clip = const_cast<Clip*>(find(project, id));
  clip->effects.opacity = 0.5;
  clip->effects.fade_in = 9;
  clip->effects.fade_out = 9;
  CHECK(near(layers_at(project, 50)[0].opacity, 0.5));
  CHECK(near(layers_at(project, 0)[0].opacity, 0.05));
  CHECK(near(layers_at(project, 4)[0].opacity, 0.25));
  CHECK(near(layers_at(project, 99)[0].opacity, 0.05));
  CHECK(near(layers_at(project, 9)[0].opacity, 0.5));
}

void dissolve_shows_the_outgoing_clip_underneath() {
  Project project = make_project();
  const int64_t first = add_clip(project, 0, "a.mp4", 20.0, true, 0);
  trim_end(project, first, 100, false);
  const int64_t second = add(project, 0, 100);
  const_cast<Clip*>(find(project, second))->effects.dissolve_in = 9;

  std::vector<Layer> layers = layers_at(project, 104);
  CHECK(layers.size() == 2);
  CHECK(layers[0].clip_id == first);
  CHECK(near(layers[0].source_seconds, 10.4));
  CHECK(near(layers[0].opacity, 1.0));
  CHECK(layers[1].clip_id == second);
  CHECK(near(layers[1].opacity, 0.5));
  CHECK(layers_at(project, 109).size() == 1);
}

void dissolve_past_the_end_of_the_media_holds_the_last_frame() {
  Project project = make_project();
  const int64_t first = add(project, 0, 0);
  const int64_t second = add(project, 0, 100);
  const_cast<Clip*>(find(project, second))->effects.dissolve_in = 9;
  const std::vector<Layer> layers = layers_at(project, 105);
  CHECK(layers.size() == 2);
  CHECK(layers[0].clip_id == first);
  CHECK(near(layers[0].source_seconds, 9.9));
}

void dissolve_with_nothing_before_it_is_just_a_fade() {
  Project project = make_project();
  const int64_t id = add(project, 0, 50);
  const_cast<Clip*>(find(project, id))->effects.dissolve_in = 9;
  const std::vector<Layer> layers = layers_at(project, 54);
  CHECK(layers.size() == 1);
  CHECK(near(layers[0].opacity, 0.5));
}

void split_keeps_effects_at_the_ends_they_belong_to() {
  Project project = make_project();
  const int64_t left = add(project, 0, 0);
  Clip* clip = const_cast<Clip*>(find(project, left));
  clip->effects.fade_in = 5;
  clip->effects.fade_out = 7;
  clip->effects.saturation = 0.4;
  const int64_t right = split(project, left, 50);
  CHECK(find(project, left)->effects.fade_in == 5);
  CHECK(find(project, left)->effects.fade_out == 0);
  CHECK(find(project, right)->effects.fade_in == 0);
  CHECK(find(project, right)->effects.fade_out == 7);
  CHECK(near(find(project, left)->effects.saturation, 0.4));
  CHECK(near(find(project, right)->effects.saturation, 0.4));
}

void text_clips_trim_freely_and_show_as_layers() {
  Project project = make_project();
  TextStyle style;
  style.text = "Hello";
  const int64_t id = add_text(project, 1, style, 50, 10);
  CHECK(find(project, id)->start == 10);
  CHECK(trim_end(project, id, 500, false));
  CHECK(find(project, id)->duration == 490);
  const std::vector<Layer> layers = layers_at(project, 20);
  CHECK(layers.size() == 1);
  CHECK(layers[0].kind == ClipKind::Text);
  CHECK(layers[0].text.text == "Hello");
  CHECK(audio_clips(project).empty());
}

void captions_group_by_length_pauses_and_sentences() {
  std::vector<CaptionWord> words;
  double t = 0;
  for (int i = 0; i < 10; ++i, t += 0.3) words.push_back({"w" + std::to_string(i), t, t + 0.25});
  std::vector<CaptionLine> lines = group_captions(words, 7, 0.6);
  CHECK(lines.size() == 2);
  CHECK(lines[0].text == "w0 w1 w2 w3 w4 w5 w6");
  CHECK(lines[1].text == "w7 w8 w9");
  CHECK(near(lines[1].start, 2.1));
  CHECK(near(lines[1].end, 2.95));

  // A pause splits a line early, and a full stop does once there are four words.
  words = {{"One", 0, 0.2}, {"two", 0.3, 0.5}, {"three", 2.0, 2.2}, {"four.", 2.3, 2.5},
           {"Five", 2.6, 2.8}, {"six", 2.9, 3.1}, {"seven", 3.2, 3.4}, {"eight.", 3.5, 3.7}, {"Nine", 3.8, 4.0}};
  lines = group_captions(words, 7, 0.6);
  CHECK(lines.size() == 3);
  CHECK(lines[0].text == "One two");
  CHECK(lines[1].text == "three four. Five six seven eight.");
  CHECK(lines[2].text == "Nine");
  CHECK(group_captions({}, 7, 0.6).empty());
}

void captions_become_text_clips_timed_to_the_picture() {
  Project project = make_project();  // 10 frames per second.
  const int64_t video = add(project, 0, 20);
  Clip* clip = nullptr;
  for (Clip& candidate : project.clips) {
    if (candidate.id == video) clip = &candidate;
  }
  clip->source_in = 1.0;  // The clip starts one second into its file.
  clip->duration = 30;
  const std::vector<CaptionLine> lines = {{"before", 0.2, 0.8}, {"first", 1.5, 2.0}, {"second", 2.0, 3.5}, {"after", 4.5, 5.0}};
  CHECK(add_captions(project, video, lines) == 2);
  std::vector<const Clip*> texts;
  for (const Clip& candidate : project.clips) {
    if (candidate.kind == ClipKind::Text) texts.push_back(&candidate);
  }
  CHECK(texts.size() == 2);
  CHECK(texts[0]->text.text == "first");
  CHECK(texts[0]->text.caption);
  CHECK(texts[0]->track == project.video_tracks - 1);
  CHECK(texts[0]->start == 25);  // 20 + (1.5 - 1.0) * 10.
  CHECK(texts[0]->duration == 5);
  CHECK(texts[1]->start == 30);
  CHECK(texts[1]->start + texts[1]->duration == 45);  // 20 + (3.5 - 1.0) * 10.
  CHECK(layers_at(project, 27).back().text.caption);

  // Nothing is added when no track has room for them.
  Project crowded = make_project();
  const int64_t base = add(crowded, 0, 0);
  for (int track = 1; track < crowded.video_tracks; ++track) add(crowded, track, 0);
  CHECK(add_captions(crowded, base, {{"hi", 0.0, 1.0}}) == 0);
}

void every_sound_is_mixed_not_only_the_top_clip() {
  Project project = make_project();
  const int64_t quiet = add(project, 0, 0);
  const_cast<Clip*>(find(project, quiet))->effects.volume = 0.25;
  add(project, 1, 0);
  add_audio_clip(project, project.video_tracks, "m.mp3", 5.0, 10);
  add_clip(project, 2, "silent.mp4", 5.0, false, 0);
  const std::vector<AudioClip> sounds = audio_clips(project);
  CHECK(sounds.size() == 3);
  CHECK(near(sounds[0].volume, 0.25) || near(sounds[1].volume, 0.25));
  CHECK(near(sounds[2].start, 1.0));
  CHECK(near(sounds[2].duration, 5.0));
}

void audio_crossfades_during_a_dissolve() {
  Project project = make_project();
  const int64_t first = add_clip(project, 0, "a.mp4", 20.0, true, 0);
  trim_end(project, first, 100, false);
  const int64_t second = add(project, 0, 100);
  const_cast<Clip*>(find(project, second))->effects.dissolve_in = 10;
  const std::vector<AudioClip> sounds = audio_clips(project);
  CHECK(sounds.size() == 2);
  CHECK(near(sounds[0].duration, 11.0));
  CHECK(near(sounds[0].fade_out, 1.0));
  CHECK(near(sounds[1].fade_in, 1.0));
}

void masks_apply_only_when_background_removal_is_on() {
  Project project = make_project();
  const int64_t id = add(project, 0, 0);
  Clip* clip = const_cast<Clip*>(find(project, id));
  clip->mask_path = "mask.mp4";
  CHECK(layers_at(project, 5)[0].mask_path.empty());
  clip->effects.remove_background = true;
  CHECK(layers_at(project, 5)[0].mask_path == "mask.mp4");
  const int64_t right = split(project, id, 50);
  CHECK(find(project, right)->effects.remove_background);
  CHECK(layers_at(project, 60)[0].mask_path == "mask.mp4");
}

void photos_stretch_freely_and_make_no_sound() {
  Project project = make_project();
  const int64_t id = add_image(project, 1, "p.png", 50, 10);
  CHECK(find(project, id)->duration == 50);
  CHECK(add_image(project, project.video_tracks, "p.png", 50, 0) == 0);
  CHECK(trim_end(project, id, 5000, false));
  CHECK(find(project, id)->duration == 4990);
  CHECK(trim_start(project, id, 20, false));
  CHECK(find(project, id)->start == 20);
  CHECK(layers_at(project, 100)[0].kind == ClipKind::Image);
  CHECK(audio_clips(project).empty());
  CHECK(continues_from(project, *find(project, id)) == nullptr);
}

void changing_frame_rate_keeps_clips_in_place() {
  Project project = make_project();
  const int64_t id = add_image(project, 0, "p.png", 50, 20);
  const_cast<Clip*>(find(project, id))->effects.fade_in = 10;
  change_frame_rate(project, 60);
  CHECK(find(project, id)->start == 120);
  CHECK(find(project, id)->duration == 300);
  CHECK(find(project, id)->effects.fade_in == 60);
  CHECK(near(project.fps, 60));
}

// Stereo 48 kHz sine samples, both channels the same.
std::vector<float> sine(double hz, double amplitude, double seconds, double phase = 0) {
  const auto frames = static_cast<size_t>(seconds * 48000);
  std::vector<float> samples(frames * 2);
  for (size_t i = 0; i < frames; ++i) {
    const auto value = static_cast<float>(amplitude * std::sin(2 * 3.14159265358979323846 * hz * i / 48000 + phase));
    samples[i * 2] = samples[i * 2 + 1] = value;
  }
  return samples;
}

void loudness_matches_bs1770() {
  // A 1 kHz sine at -20 dBFS on both channels reads -20 LUFS (BS.1770 calibration, +-0.1).
  LoudnessMeter tone;
  const std::vector<float> quiet = sine(1000, 0.1, 5);
  tone.add(quiet.data(), quiet.size() / 2);
  CHECK(std::abs(tone.integrated() - -20.0) < 0.1);
  CHECK(std::abs(tone.true_peak() - -20.0) < 0.1);

  // Silence is gated out, so leading silence does not change the result.
  LoudnessMeter gated;
  const std::vector<float> silence(48000 * 5 * 2, 0.0f);
  gated.add(silence.data(), silence.size() / 2);
  gated.add(quiet.data(), quiet.size() / 2);
  // Three 400 ms blocks straddle the start of the tone and pass the relative gate,
  // as BS.1770 intends: (47 + 0.75 + 0.5 + 0.25) / 50 of the energy is -20.13 LUFS.
  CHECK(std::abs(gated.integrated() - -20.13) < 0.05);

  LoudnessMeter empty;
  empty.add(silence.data(), silence.size() / 2);
  CHECK(std::isinf(empty.integrated()));
  CHECK(std::isinf(empty.true_peak()));

  // A sine at a quarter of the sample rate, sampled 45 degrees off its crest, has
  // sample peaks 3 dB below its true peak. Oversampling finds the true one.
  LoudnessMeter inter;
  const std::vector<float> quarter = sine(12000, 0.5, 1, 3.14159265358979323846 / 4);
  inter.add(quarter.data(), quarter.size() / 2);
  CHECK(std::abs(inter.true_peak() - -6.02) < 0.5);

  // Gain: reach -14 LUFS, asking the limiter for at most 6 dB below -1 dBTP, never boosting past 20 dB.
  CHECK(std::abs(loudness_gain_db(-20, -10) - 6) < 1e-9);
  CHECK(std::abs(loudness_gain_db(-20, 1) - 4) < 1e-9);
  CHECK(std::abs(loudness_gain_db(-8, -0.5) - -6) < 1e-9);
  CHECK(std::abs(loudness_gain_db(-50, -40) - 20) < 1e-9);
  CHECK(loudness_gain_db(-std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity()) == 0);
}

void limiter_keeps_peaks_under_the_ceiling() {
  // A 0.9 sine through a -6 dB limiter: nothing above 0.501, and settled near it.
  PeakLimiter limiter(-6);
  std::vector<float> loud = sine(440, 0.9, 1);
  limiter.process(loud.data(), loud.size() / 2);
  float highest = 0;
  float settled = 0;
  for (size_t i = 0; i < loud.size(); ++i) {
    highest = std::max(highest, std::abs(loud[i]));
    if (i > loud.size() / 2) settled = std::max(settled, std::abs(loud[i]));
  }
  CHECK(highest <= 0.5012f);
  CHECK(settled > 0.45f);

  // Quiet sound passes untouched, delayed by the latency.
  PeakLimiter clean(-1);
  std::vector<float> impulse(2000, 0.0f);
  impulse[0] = impulse[1] = 0.5f;
  clean.process(impulse.data(), impulse.size() / 2);
  CHECK(impulse[clean.latency() * 2] == 0.5f);
  CHECK(impulse[0] == 0.0f);
}

void odd_frame_rates_round_to_a_standard_rate() {
  CHECK(standard_frame_rate(29.73600548972409) == 30000.0 / 1001);
  CHECK(standard_frame_rate(30000.0 / 1001) == 30000.0 / 1001);
  CHECK(standard_frame_rate(29.97) == 30000.0 / 1001);
  CHECK(standard_frame_rate(30) == 30);
  CHECK(standard_frame_rate(59.6) == 60000.0 / 1001);
  CHECK(standard_frame_rate(60.02) == 60);
  CHECK(standard_frame_rate(23.98) == 24000.0 / 1001);
  CHECK(standard_frame_rate(25.1) == 25);
  CHECK(standard_frame_rate(119.5) == 120000.0 / 1001);
  // Rates far from any standard are kept, such as a 15 FPS timelapse.
  CHECK(standard_frame_rate(15) == 15);
  CHECK(standard_frame_rate(0) == 0);
  // Moving an odd-rate project to the standard rate keeps clips at the same time.
  Project project = make_project();
  project.fps = 29.73600548972409;
  const int64_t id = add_image(project, 0, "p.png", 1144, 0);
  change_frame_rate(project, standard_frame_rate(project.fps));
  CHECK(near(project.fps, 30000.0 / 1001));
  CHECK(find(project, id)->duration == 1153);
}

void groups_move_together_or_not_at_all() {
  Project project = make_project();
  const int64_t a = add(project, 0, 100);
  const int64_t b = add(project, 1, 150);
  const int64_t blocker = add(project, 0, 300);
  CHECK(move_group(project, {a, b}, 50));
  CHECK(find(project, a)->start == 150);
  CHECK(find(project, b)->start == 200);
  CHECK(!move_group(project, {a, b}, 100));
  CHECK(find(project, a)->start == 150);
  CHECK(find(project, b)->start == 200);
  CHECK(find(project, blocker)->start == 300);
  CHECK(move_group(project, {a, b}, -500));
  CHECK(find(project, a)->start == 0);
  CHECK(find(project, b)->start == 50);
  CHECK(!move_group(project, {999}, 10));
  // Two neighbours in the same group can't collide with each other.
  const int64_t c = add(project, 0, 100);
  CHECK(move_group(project, {a, c}, 10));
  CHECK(find(project, a)->start == 10);
  CHECK(find(project, c)->start == 110);
}

void aspect_keeps_the_shorter_side_and_even_sizes() {
  Project project = make_project();
  project.width = 2720;
  project.height = 1530;
  set_aspect(project, 9, 16);
  CHECK(project.width == 1530 && project.height == 2720);
  set_aspect(project, 1, 1);
  CHECK(project.width == 1530 && project.height == 1530);
  set_aspect(project, 16, 9);
  CHECK(project.width == 2720 && project.height == 1530);
  CHECK(project.aspect_width == 16 && project.aspect_height == 9);
  project.width = 1081;
  project.height = 1081;
  set_aspect(project, 1, 1);
  CHECK(project.width % 2 == 0 && project.height % 2 == 0);
  set_aspect(project, 0, 5);
  CHECK(project.aspect_width == 1);
}

void resizing_locks_at_edge_to_edge() {
  // Inside the lock, every request gives exactly the fill size.
  CHECK(near(magnetic_scale(3.0, 3.0), 3.0));
  CHECK(near(magnetic_scale(2.9, 3.0), 3.0));
  CHECK(near(magnetic_scale(3.4, 3.0), 3.0));
  // Well away from it, the size follows the pointer.
  CHECK(magnetic_scale(5.0, 3.0) > 3.0);
  CHECK(magnetic_scale(1.0, 3.0) < 3.0);
  // No sudden jump on leaving the lock in either direction.
  CHECK(std::abs(magnetic_scale(3.0 * 1.15 + 0.001, 3.0) - 3.0) < 0.01);
  CHECK(std::abs(magnetic_scale(3.0 * 0.96 - 0.001, 3.0) - 3.0) < 0.01);
  // Far from the lock, the size is exactly what was asked for, so drags don't jump.
  CHECK(near(magnetic_scale(1.0, 3.0), 1.0));
  CHECK(near(magnetic_scale(2.0, 3.0), 2.0));
  CHECK(near(magnetic_scale(6.0, 3.0), 6.0));
  // Bigger requests always give bigger results.
  double last = 0;
  bool always_rising = true;
  for (double request = 0.1; request < 8; request += 0.05) {
    const double result = magnetic_scale(request, 3.0);
    always_rising = always_rising && result >= last;
    last = result;
  }
  CHECK(always_rising);
  CHECK(near(magnetic_scale(2.0, 0.0), 2.0));
}

void plain_splits_continue_but_dissolves_and_jumps_do_not() {
  Project project = make_project();
  const int64_t left = add(project, 0, 0);
  const int64_t right = split(project, left, 50);
  CHECK(continues_from(project, *find(project, right)) == find(project, left));
  const_cast<Clip*>(find(project, right))->effects.dissolve_in = 5;
  CHECK(continues_from(project, *find(project, right)) == nullptr);
  const_cast<Clip*>(find(project, right))->effects.dissolve_in = 0;
  trim_start(project, right, 60, true);
  CHECK(continues_from(project, *find(project, right)) == nullptr);
}

}  // namespace

void effect_stack_adds_removes_and_reorders() {
  Project project = make_project();
  const int64_t id = add(project);
  CHECK(find(project, id)->effects.fx.empty());
  CHECK(add_effect(project, id, "blur"));
  CHECK(add_effect(project, id, "grain"));
  CHECK(add_effect(project, id, "vignette"));
  CHECK(!add_effect(project, id, "no_such_effect"));
  CHECK(!add_effect(project, 999, "blur"));
  CHECK(find(project, id)->effects.fx.size() == 3);

  CHECK(move_effect(project, id, 2, -2));
  CHECK(find(project, id)->effects.fx[0].id == "vignette");
  CHECK(find(project, id)->effects.fx[1].id == "blur");
  CHECK(!move_effect(project, id, 0, -1));
  CHECK(move_effect(project, id, 0, 10));
  CHECK(find(project, id)->effects.fx[2].id == "vignette");
  CHECK(!move_effect(project, id, 7, 1));

  CHECK(remove_effect(project, id, 1));
  CHECK(find(project, id)->effects.fx.size() == 2);
  CHECK(!remove_effect(project, id, 2));
}

void effect_parameters_default_clamp_and_reject_unknowns() {
  Project project = make_project();
  const int64_t id = add(project);
  add_effect(project, id, "blur");
  const Effect& blur = find(project, id)->effects.fx[0];
  CHECK(near(effect_value(blur, "radius"), 0.008));
  CHECK(set_effect_param(project, id, 0, "radius", 0.02));
  CHECK(near(effect_value(find(project, id)->effects.fx[0], "radius"), 0.02));
  CHECK(set_effect_param(project, id, 0, "radius", 5));
  CHECK(near(effect_value(find(project, id)->effects.fx[0], "radius"), 0.03));
  CHECK(!set_effect_param(project, id, 0, "nope", 1));
  CHECK(!set_effect_param(project, id, 3, "radius", 1));
  CHECK(!set_effect_param(project, id, 0, "radius", std::nan("")));
  CHECK(find(project, id)->effects.fx[0].params.size() == 1);
}

void every_catalogue_effect_has_sane_ranges() {
  CHECK(effect_catalogue().size() >= 5);
  for (const EffectInfo& info : effect_catalogue()) {
    CHECK(effect_info(info.id) == &info);
    CHECK(!info.params.empty() && info.params.size() <= 8);
    for (const EffectParam& param : info.params) {
      CHECK(param.min < param.max);
      CHECK(param.def >= param.min && param.def <= param.max);
    }
  }
  CHECK(effect_info("blur") != nullptr);
  CHECK(effect_info("") == nullptr);
}

void sanitize_drops_unknown_effects_and_clamps_values() {
  // What a file from a newer or damaged project might hold.
  std::vector<Effect> fx(3);
  fx[0].id = "blur";
  fx[0].params = {{"radius", 9.0}, {"bogus", 1.0}};
  fx[1].id = "from_the_future";
  fx[2].id = "grain";
  sanitize_effects(fx);
  CHECK(fx.size() == 2);
  CHECK(fx[0].params.size() == 1);
  CHECK(near(effect_value(fx[0], "radius"), 0.03));
  CHECK(fx[1].id == "grain");
}

void effects_travel_with_layers_and_splits_and_old_clips_have_none() {
  Project project = make_project();
  const int64_t id = add(project);
  CHECK(layers_at(project, 5)[0].effects.fx.empty());
  add_effect(project, id, "glow");
  const std::vector<Layer> layers = layers_at(project, 5);
  CHECK(layers[0].effects.fx.size() == 1);
  CHECK(layers[0].frame == 5);
  const int64_t right = split(project, id, 50);
  CHECK(find(project, id)->effects.fx.size() == 1);
  CHECK(find(project, right)->effects.fx.size() == 1);
  // Effects change what a clip looks like, so a copy with different ones is a different clip.
  CHECK(!(find(project, id)->effects == Effects{}));
}

void transition_catalogue_is_sane_and_unknown_ids_dissolve() {
  const auto& catalogue = transition_catalogue();
  CHECK(catalogue.size() >= 6);
  CHECK(std::string(catalogue[0].id) == "dissolve");
  for (size_t i = 0; i < catalogue.size(); ++i) {
    CHECK(transition_index(catalogue[i].id) == static_cast<int>(i));
    for (size_t j = i + 1; j < catalogue.size(); ++j) CHECK(std::string(catalogue[i].id) != catalogue[j].id);
  }
  CHECK(transition_index("") == 0);
  CHECK(transition_index("nonsense") == 0);
  CHECK(normalized_transition("dissolve").empty());
  CHECK(normalized_transition("nonsense").empty());
  CHECK(normalized_transition("wipe") == "wipe");
}

void shader_transitions_tag_the_outgoing_and_incoming_layers() {
  Project project = make_project();
  const int64_t first = add(project, 0, 0);
  const int64_t second = add(project, 0, 100);
  Clip* incoming = const_cast<Clip*>(find(project, second));
  incoming->effects.dissolve_in = 9;
  incoming->effects.transition = "wipe";

  std::vector<Layer> layers = layers_at(project, 104);
  CHECK(layers.size() == 2);
  CHECK(layers[0].clip_id == first);
  CHECK(layers[0].transition_role == 1);
  CHECK(layers[1].clip_id == second);
  CHECK(layers[1].transition_role == 2);
  CHECK(layers[1].transition_mode == transition_index("wipe"));
  CHECK(near(layers[1].transition_progress, 0.5));
  CHECK(near(layers[0].transition_progress, 0.5));
  CHECK(near(layers[1].opacity, 1.0));  // The compositor does the mixing.
  CHECK(near(layers_at(project, 100)[1].transition_progress, 0.1));
  layers = layers_at(project, 109);
  CHECK(layers.size() == 1);
  CHECK(layers[0].transition_role == 0);
}

void a_dissolve_or_a_missing_outgoing_clip_never_uses_the_shader() {
  Project project = make_project();
  add(project, 0, 0);
  const int64_t second = add(project, 0, 100);
  Clip* incoming = const_cast<Clip*>(find(project, second));
  incoming->effects.dissolve_in = 9;
  std::vector<Layer> layers = layers_at(project, 104);
  CHECK(layers.size() == 2);
  CHECK(layers[0].transition_role == 0 && layers[1].transition_role == 0);
  CHECK(near(layers[1].opacity, 0.5));
  incoming->effects.transition = "zoom";
  CHECK(layers_at(project, 104)[1].transition_role == 2);

  const int64_t lone = add(project, 1, 50);
  Clip* alone = const_cast<Clip*>(find(project, lone));
  alone->effects.dissolve_in = 9;
  alone->effects.transition = "glitch";
  layers = layers_at(project, 54);
  bool found = false;
  for (const Layer& layer : layers) {
    if (layer.clip_id != lone) continue;
    found = true;
    CHECK(layer.transition_role == 0);
    CHECK(near(layer.opacity, 0.5));
  }
  CHECK(found);
}

void a_split_keeps_the_transition_only_on_the_left_half() {
  Project project = make_project();
  add(project, 0, 0);
  const int64_t second = add(project, 0, 100);
  Clip* clip = const_cast<Clip*>(find(project, second));
  clip->effects.dissolve_in = 5;
  clip->effects.transition = "slide";
  const int64_t right = split(project, second, 150);
  CHECK(find(project, second)->effects.transition == "slide");
  CHECK(find(project, right)->effects.transition.empty());
}

void blend_catalogue_is_sane_and_unknown_ids_blend_normally() {
  const auto& catalogue = blend_catalogue();
  CHECK(catalogue.size() == 4);  // The compositor keeps one blend state for each entry.
  CHECK(std::string(catalogue[0].id) == "normal");
  for (size_t i = 0; i < catalogue.size(); ++i) {
    CHECK(blend_index(catalogue[i].id) == static_cast<int>(i));
    CHECK(std::string(catalogue[i].label).size() > 0);
  }
  CHECK(blend_index("") == 0);
  CHECK(blend_index("nonsense") == 0);
  CHECK(normalized_blend("normal").empty());
  CHECK(normalized_blend("nonsense").empty());
  CHECK(normalized_blend("screen") == "screen");
  CHECK(normalized_blend("add") == "add");
  CHECK(normalized_blend("multiply") == "multiply");
}

void blend_modes_travel_with_layers_and_splits_and_old_clips_are_normal() {
  Project project = make_project();
  const int64_t base = add(project, 0, 0);
  const int64_t overlay = add(project, 1, 0);
  CHECK(find(project, overlay)->effects.blend.empty());
  CHECK(blend_index(layers_at(project, 10)[1].effects.blend) == 0);

  const_cast<Clip*>(find(project, overlay))->effects.blend = "screen";
  std::vector<Layer> layers = layers_at(project, 10);
  CHECK(layers.size() == 2);
  CHECK(layers[0].clip_id == base && layers[0].effects.blend.empty());
  CHECK(layers[1].clip_id == overlay && layers[1].effects.blend == "screen");

  // Both halves of a split keep the mode, because it describes the whole clip.
  const int64_t right = split(project, overlay, 50);
  CHECK(find(project, overlay)->effects.blend == "screen");
  CHECK(find(project, right)->effects.blend == "screen");
}

// The value a keyframed property has on the layer drawn at this timeline frame.
double layer_value(const Project& project, int64_t id, int64_t frame, const std::string& property) {
  for (const Layer& layer : layers_at(project, frame)) {
    if (layer.clip_id == id) return property == "opacity" ? layer.opacity : *property_field(layer.effects, property);
  }
  return std::numeric_limits<double>::quiet_NaN();
}

void keyframes_interpolate_linearly_and_with_easing() {
  std::vector<Keyframe> keys = {{10, 0.0, Easing::Linear}, {20, 1.0, Easing::Linear}};
  CHECK(near(keyframe_value(keys, 10, 5), 0.0));
  CHECK(near(keyframe_value(keys, 15, 5), 0.5));
  CHECK(near(keyframe_value(keys, 12, 5), 0.2));
  CHECK(near(keyframe_value(keys, 20, 5), 1.0));
  // Ease in/out is slow near the keyframes and passes the middle at the same point.
  keys[0].easing = Easing::EaseInOut;
  CHECK(near(keyframe_value(keys, 15, 5), 0.5));
  CHECK(near(keyframe_value(keys, 12, 5), 0.104));  // 3(0.2)^2 - 2(0.2)^3
  CHECK(keyframe_value(keys, 18, 5) > 0.8);
  // The easing belongs to the keyframe that starts a stretch, so the last one's doesn't matter.
  keys[0].easing = Easing::Linear;
  keys[1].easing = Easing::EaseInOut;
  CHECK(near(keyframe_value(keys, 12, 5), 0.2));
  CHECK(std::string(easing_name(Easing::EaseInOut)) == "ease");
  CHECK(easing_from_name("ease") == Easing::EaseInOut);
  CHECK(easing_from_name("bogus") == Easing::Linear);
}

void keyframes_hold_outside_their_range_and_fall_back_when_absent() {
  const std::vector<Keyframe> keys = {{10, 2.0, Easing::Linear}, {20, 4.0, Easing::Linear}};
  CHECK(near(keyframe_value(keys, -50, 9), 2.0));
  CHECK(near(keyframe_value(keys, 0, 9), 2.0));
  CHECK(near(keyframe_value(keys, 30, 9), 4.0));
  CHECK(near(keyframe_value({}, 15, 9), 9.0));
  const std::vector<Keyframe> one = {{5, 7.0, Easing::Linear}};
  CHECK(near(keyframe_value(one, 0, 9), 7.0));
  CHECK(near(keyframe_value(one, 50, 9), 7.0));
}

void keyframed_properties_reach_the_layers() {
  Project project = make_project();
  const int64_t id = add(project, 0, 20);
  // A clip without keyframes draws its plain values, as before keyframes existed.
  Clip* clip = const_cast<Clip*>(find(project, id));
  clip->effects.scale = 1.5;
  clip->effects.opacity = 0.8;
  CHECK(near(layer_value(project, id, 50, "scale"), 1.5));
  CHECK(near(layer_value(project, id, 50, "opacity"), 0.8));
  CHECK(layers_at(project, 50)[0].effects.keyframes.empty());

  CHECK(set_keyframe(project, id, "scale", 30, 1.0));
  CHECK(set_keyframe(project, id, "scale", 50, 3.0));
  CHECK(set_keyframe(project, id, "opacity", 40, 0.0));
  CHECK(set_keyframe(project, id, "opacity", 60, 1.0));
  CHECK(set_keyframe(project, id, "x", 20, 0.25));
  CHECK(near(layer_value(project, id, 20, "scale"), 1.0));
  CHECK(near(layer_value(project, id, 40, "scale"), 2.0));
  CHECK(near(layer_value(project, id, 90, "scale"), 3.0));
  CHECK(near(layer_value(project, id, 50, "opacity"), 0.5));
  CHECK(near(layer_value(project, id, 25, "opacity"), 0.0));
  CHECK(near(layer_value(project, id, 70, "x"), 0.25));
  // Keyframes are kept relative to the clip's start.
  CHECK(find(project, id)->effects.keyframes.at("scale")[0].frame == 10);
  // Unknown properties and values that are not numbers are refused.
  CHECK(!set_keyframe(project, id, "volume", 30, 1.0));
  CHECK(!set_keyframe(project, id, "scale", 30, std::numeric_limits<double>::quiet_NaN()));
  CHECK(!set_keyframe(project, 999, "scale", 30, 1.0));

  // Keyframed opacity still combines with fades.
  clip = const_cast<Clip*>(find(project, id));
  clip->effects.fade_out = 10;
  CHECK(near(layer_value(project, id, 119, "opacity"), 1.0 / 11.0));
}

void keyframe_edits_update_remove_and_set_easing() {
  Project project = make_project();
  const int64_t id = add(project, 0, 20);
  CHECK(set_keyframe(project, id, "rotation", 30, 0));
  CHECK(set_keyframe(project, id, "rotation", 50, 90));
  CHECK(set_keyframe_easing(project, id, "rotation", 40, Easing::EaseInOut));
  CHECK(find(project, id)->effects.keyframes.at("rotation")[0].easing == Easing::EaseInOut);
  // A keyframe added inside an eased stretch eases too, and setting an existing one keeps its easing.
  CHECK(set_keyframe(project, id, "rotation", 40, 30));
  CHECK(find(project, id)->effects.keyframes.at("rotation").size() == 3);
  CHECK(find(project, id)->effects.keyframes.at("rotation")[1].easing == Easing::EaseInOut);
  CHECK(set_keyframe(project, id, "rotation", 30, 10));
  CHECK(find(project, id)->effects.keyframes.at("rotation").size() == 3);
  CHECK(near(find(project, id)->effects.keyframes.at("rotation")[0].value, 10));
  CHECK(find(project, id)->effects.keyframes.at("rotation")[0].easing == Easing::EaseInOut);
  // Before the first keyframe there is no stretch to ease.
  CHECK(!set_keyframe_easing(project, id, "rotation", 25, Easing::Linear));

  CHECK(adjacent_keyframe(project, id, 30, true) == 40);
  CHECK(adjacent_keyframe(project, id, 30, false) == -1);
  CHECK(adjacent_keyframe(project, id, 45, false) == 40);
  CHECK(adjacent_keyframe(project, id, 50, true) == -1);

  CHECK(!remove_keyframe(project, id, "rotation", 35));
  CHECK(remove_keyframe(project, id, "rotation", 40));
  CHECK(remove_keyframe(project, id, "rotation", 30));
  // Removing the last keyframe leaves its value as the plain one, so nothing jumps.
  CHECK(remove_keyframe(project, id, "rotation", 50));
  CHECK(find(project, id)->effects.keyframes.empty());
  CHECK(near(find(project, id)->effects.rotation, 90));
  CHECK(!remove_keyframe(project, id, "rotation", 50));
}

void split_gives_each_half_its_own_keyframes() {
  Project project = make_project();
  const int64_t id = add(project, 0, 0);
  set_keyframe(project, id, "scale", 20, 1.0);
  set_keyframe(project, id, "scale", 60, 3.0);
  set_keyframe(project, id, "y", 10, 0.5);
  set_keyframe(project, id, "x", 70, -0.5);
  std::vector<double> before;
  for (int64_t f = 0; f < 100; ++f) before.push_back(layer_value(project, id, f, "scale"));

  const int64_t right = split(project, id, 40);
  const KeyframeMap& left_keys = find(project, id)->effects.keyframes;
  const KeyframeMap& right_keys = find(project, right)->effects.keyframes;
  // Mid-ramp: both halves get a keyframe at the cut with the value there.
  CHECK(left_keys.at("scale").size() == 2);
  CHECK(left_keys.at("scale")[1].frame == 40 && near(left_keys.at("scale")[1].value, 2.0));
  CHECK(right_keys.at("scale").size() == 2);
  CHECK(right_keys.at("scale")[0].frame == 0 && near(right_keys.at("scale")[0].value, 2.0));
  CHECK(right_keys.at("scale")[1].frame == 20 && near(right_keys.at("scale")[1].value, 3.0));
  // Only before the cut: the right half holds the last value with one keyframe.
  CHECK(left_keys.at("y").size() == 1);
  CHECK(right_keys.at("y").size() == 1 && right_keys.at("y")[0].frame == 0 && near(right_keys.at("y")[0].value, 0.5));
  // Only after the cut: the left half holds the first value with one keyframe at the cut.
  CHECK(left_keys.at("x").size() == 1 && left_keys.at("x")[0].frame == 40 && near(left_keys.at("x")[0].value, -0.5));
  CHECK(right_keys.at("x").size() == 1 && right_keys.at("x")[0].frame == 30);
  // With linear motion the picture is the same on every frame.
  bool same = true;
  for (int64_t f = 0; f < 100; ++f) same = same && near(layer_value(project, f < 40 ? id : right, f, "scale"), before[static_cast<size_t>(f)]);
  CHECK(same);

  // A cut right on a keyframe adds nothing.
  Project second = make_project();
  const int64_t clip = add(second, 0, 0);
  set_keyframe(second, clip, "opacity", 20, 1.0);
  set_keyframe(second, clip, "opacity", 50, 0.0);
  set_keyframe(second, clip, "opacity", 80, 1.0);
  const int64_t half = split(second, clip, 50);
  CHECK(find(second, clip)->effects.keyframes.at("opacity").size() == 2);
  CHECK(find(second, half)->effects.keyframes.at("opacity").size() == 2);
  CHECK(find(second, half)->effects.keyframes.at("opacity")[0].frame == 0);
}

void trims_keep_keyframes_on_the_same_source_frame() {
  Project project = make_project();
  const int64_t id = add_clip(project, 0, "a.mp4", 20.0, true, 0);
  trim_end(project, id, 100, false);  // 100 frames shown of 200.
  set_keyframe(project, id, "scale", 30, 1.0);
  set_keyframe(project, id, "scale", 70, 2.0);
  const double at_50 = layer_value(project, id, 50, "scale");

  // Trimming the start by 20 frames leaves the picture at frame 50 as it was.
  trim_start(project, id, 20, false);
  CHECK(find(project, id)->effects.keyframes.at("scale")[0].frame == 10);
  CHECK(near(layer_value(project, id, 50, "scale"), at_50));
  // Trimming past a keyframe keeps it, before the start, so the curve is unchanged.
  trim_start(project, id, 40, false);
  CHECK(find(project, id)->effects.keyframes.at("scale")[0].frame == -10);
  CHECK(near(layer_value(project, id, 50, "scale"), at_50));
  CHECK(adjacent_keyframe(project, id, 40, false) == -1);
  CHECK(adjacent_keyframe(project, id, 40, true) == 70);
  // A rippled trim keeps the clip where it is, so the keyframes move with the source.
  trim_start(project, id, 50, true);
  CHECK(find(project, id)->start == 40);
  CHECK(find(project, id)->effects.keyframes.at("scale")[1].frame == 20);
  CHECK(near(layer_value(project, id, 40, "scale"), at_50));
  // The end trim changes nothing about keyframes.
  trim_end(project, id, 50, false);
  CHECK(find(project, id)->effects.keyframes.at("scale")[1].frame == 20);

  // Moving and rippling keep keyframes with their clip.
  Project moved = make_project();
  const int64_t first = add(moved, 0, 0);
  const int64_t second = add(moved, 0, 100);
  set_keyframe(moved, second, "x", 120, 0.3);
  remove(moved, first, true);
  CHECK(find(moved, second)->start == 0);
  CHECK(find(moved, second)->effects.keyframes.at("x")[0].frame == 20);
  CHECK(adjacent_keyframe(moved, second, 0, true) == 20);
  move(moved, second, 1, 300);
  CHECK(near(layer_value(moved, second, 320, "x"), 0.3));
  CHECK(adjacent_keyframe(moved, second, 300, true) == 320);
}

void frame_rate_changes_scale_keyframes() {
  Project project = make_project();
  const int64_t id = add_image(project, 0, "p.png", 50, 20);
  set_keyframe(project, id, "opacity", 25, 0.0);
  set_keyframe(project, id, "opacity", 35, 1.0);
  change_frame_rate(project, 60);
  const auto& keys = find(project, id)->effects.keyframes.at("opacity");
  CHECK(keys.size() == 2);
  CHECK(keys[0].frame == 30 && keys[1].frame == 90);
  CHECK(near(layer_value(project, id, 180, "opacity"), 0.5));
  // Squeezing to a low rate can land two keyframes on one frame; only the later one stays.
  set_keyframe(project, id, "x", 121, 0.1);
  set_keyframe(project, id, "x", 122, 0.2);
  change_frame_rate(project, 10);
  CHECK(find(project, id)->effects.keyframes.at("x").size() == 1);
  CHECK(near(find(project, id)->effects.keyframes.at("x")[0].value, 0.2));
}

void loaded_keyframes_are_sanitized_and_old_clips_have_none() {
  // A clip from a version 8 file has no keyframes, and draws its plain values everywhere.
  Clip old;
  CHECK(old.effects.keyframes.empty());
  CHECK(effects_at(old.effects, 40) == old.effects);

  KeyframeMap loaded;
  loaded["scale"] = {{30, 2.0, Easing::Linear}, {10, 1.0, Easing::EaseInOut}, {30, 3.0, Easing::Linear}};
  loaded["opacity"] = {{5, std::numeric_limits<double>::infinity(), Easing::Linear}};
  loaded["volume"] = {{5, 1.0, Easing::Linear}};
  loaded["x"] = {};
  sanitize_keyframes(loaded);
  CHECK(loaded.size() == 1);
  CHECK(loaded.count("scale") == 1);
  CHECK(loaded["scale"].size() == 2);
  CHECK(loaded["scale"][0].frame == 10 && loaded["scale"][0].easing == Easing::EaseInOut);
  CHECK(loaded["scale"][1].frame == 30 && near(loaded["scale"][1].value, 3.0));
  CHECK(keyframe_properties().size() == 6);
  for (const std::string& property : keyframe_properties()) {
    Effects effects;
    CHECK(property_field(effects, property) != nullptr);
  }
  Effects effects;
  CHECK(property_field(effects, "volume") == nullptr);
}

bool close_to(double a, double b, double tolerance) {
  return std::abs(a - b) <= tolerance;
}

void speed_curves_integrate_exactly_and_invert() {
  SpeedCurve constant;
  constant.speed = 2;
  constant.fps = 10;
  CHECK(!constant.is_normal());
  CHECK(near(constant.source_seconds(0, 1.5), 3.0));
  CHECK(near(constant.source_seconds(1, 0), -2.0));
  CHECK(near(constant.time_for_source(0, 3.0), 1.5));
  CHECK(SpeedCurve{}.is_normal());

  SpeedCurve ramp;
  ramp.fps = 10;
  ramp.keys = {{10, 1.0, Easing::Linear}, {20, 3.0, Easing::Linear}};
  CHECK(near(ramp.at(0.5), 1.0));
  CHECK(near(ramp.at(1.5), 2.0));
  CHECK(near(ramp.at(5), 3.0));
  CHECK(near(ramp.source_seconds(0, 1), 1.0));   // Held at 1 before the first keyframe.
  CHECK(near(ramp.source_seconds(1, 2), 2.0));   // The average of 1 and 3.
  CHECK(near(ramp.source_seconds(2, 3), 3.0));   // Held at 3 after the last.
  CHECK(near(ramp.source_seconds(-1, 0), 1.0));  // Before the clip's start too.
  CHECK(close_to(ramp.time_for_source(0, 3.0), 2.0, 1e-9));
  CHECK(close_to(ramp.time_for_source(1, -2.0), -1.0, 1e-9));
  // Smoothstep: the same area over the whole stretch, and 1*0.5 + 2*(1/8 - 1/32) over its first half.
  ramp.keys[0].easing = Easing::EaseInOut;
  CHECK(close_to(ramp.source_seconds(1, 2), 2.0, 1e-12));
  CHECK(close_to(ramp.source_seconds(1, 1.5), 0.6875, 1e-12));
  // The exact integral agrees with a fine sum of the speed.
  double sum = 0;
  for (int i = 0; i < 10000; ++i) sum += ramp.at(1.0 + (i + 0.5) / 10000.0) / 10000.0;
  CHECK(close_to(sum, 2.0, 1e-6));
  CHECK(close_to(ramp.source_seconds(0, ramp.time_for_source(0, 2.4)), 2.4, 1e-9));
}

void speed_changes_length_and_source_time() {
  Project project = make_project();
  const int64_t id = add(project, 0, 0);  // 10 s of media, 100 frames.
  CHECK(near(source_span(project, *find(project, id)), 10.0));
  CHECK(set_speed(project, id, 2, false));
  CHECK(find(project, id)->duration == 50);
  CHECK(near(layers_at(project, 10)[0].source_seconds, 2.0));
  CHECK(near(source_span(project, *find(project, id)), 10.0));
  CHECK(set_speed(project, id, 0.5, false));
  CHECK(find(project, id)->duration == 200);
  CHECK(near(layers_at(project, 30)[0].source_seconds, 1.5));
  // Speeds stay within limits.
  CHECK(set_speed(project, id, 10, false));
  CHECK(near(find(project, id)->effects.speed, kMaxSpeed));
  CHECK(find(project, id)->duration == 25);
  CHECK(set_speed(project, id, 1, false));
  CHECK(find(project, id)->duration == 100);

  // A slower clip stops at its neighbour, unless ripple moves the neighbour along.
  const int64_t next = add(project, 0, 150);
  CHECK(set_speed(project, id, 0.5, false));
  CHECK(find(project, id)->duration == 150);
  CHECK(find(project, next)->start == 150);
  CHECK(set_speed(project, id, 1, false));
  CHECK(find(project, id)->duration == 75);  // The clamp cut off source, so it is shorter now.
  CHECK(fit_to_source(project, id, 10.0, true));
  CHECK(find(project, id)->duration == 100);
  CHECK(find(project, next)->start == 175);
  CHECK(set_speed(project, id, 0.5, true));
  CHECK(find(project, id)->duration == 200);
  CHECK(find(project, next)->start == 275);

  // Text and photos have no source to speed up.
  const int64_t text = add_text(project, 1, TextStyle{}, 20, 0);
  CHECK(!set_speed(project, text, 2, false));
}

void split_and_trim_follow_the_speed() {
  Project project = make_project();
  const int64_t id = add_clip(project, 0, "a.mp4", 20.0, true, 0);
  trim_end(project, id, 100, false);  // 10 s shown of 20.
  set_speed(project, id, 2, false);   // Now 50 frames playing 10 s.
  CHECK(find(project, id)->duration == 50);
  std::vector<double> before;
  for (int64_t f = 0; f < 50; ++f) before.push_back(layers_at(project, f)[0].source_seconds);

  const int64_t right = split(project, id, 20);
  CHECK(near(find(project, right)->source_in, 4.0));
  bool same = true;
  for (int64_t f = 0; f < 50; ++f) same = same && near(layers_at(project, f)[0].source_seconds, before[static_cast<size_t>(f)]);
  CHECK(same);
  CHECK(continues_from(project, *find(project, right)) != nullptr);

  // Trimming the start keeps the picture in place, taking two seconds of source per second.
  trim_start(project, right, 25, false);
  CHECK(near(find(project, right)->source_in, 5.0));
  CHECK(near(layers_at(project, 30)[0].source_seconds, before[30]));
  // Pulling the end out stops where the media runs out: 15 s of source left takes 75 frames.
  trim_end(project, right, 500, false);
  CHECK(find(project, right)->start + find(project, right)->duration == 25 + 75);
  // Pulling the start back stops at the media's start: 5 s of source takes 25 frames.
  remove(project, id, false);
  trim_start(project, right, -100, false);
  CHECK(find(project, right)->start == 0);
  CHECK(near(find(project, right)->source_in, 0.0));
}

void speed_ramps_shape_source_time_and_length() {
  Project project = make_project();
  const int64_t id = add(project, 0, 0);
  set_keyframe(project, id, "speed", 0, 1.0);
  set_keyframe(project, id, "speed", 40, 3.0);
  // Over the ramp the source moves 4 s at an average of 2x, then 3x after it.
  CHECK(near(layers_at(project, 40)[0].source_seconds, 8.0));
  CHECK(near(layers_at(project, 20)[0].source_seconds, 2.0 + 1.0));  // 2 s at an average of 1.5x.
  CHECK(fit_to_source(project, id, 10.0, false));
  CHECK(find(project, id)->duration == 46);  // 8 s by frame 40, then 2 s more at 3x.
  // Speed keyframes are kept within the limits.
  set_keyframe(project, id, "speed", 30, 9.0);
  CHECK(near(find(project, id)->effects.keyframes.at("speed")[1].value, kMaxSpeed));
  // A split in the ramp keeps every frame's source time, because the ramp is linear.
  Project second = make_project();
  const int64_t clip = add(second, 0, 0);
  set_keyframe(second, clip, "speed", 0, 0.5);
  set_keyframe(second, clip, "speed", 60, 2.0);
  std::vector<double> before;
  for (int64_t f = 0; f < 100; ++f) before.push_back(layers_at(second, f)[0].source_seconds);
  const int64_t right = split(second, clip, 30);
  bool same = true;
  for (int64_t f = 0; f < 100; ++f) same = same && close_to(layers_at(second, f)[0].source_seconds, before[static_cast<size_t>(f)], 1e-9);
  CHECK(same);
  CHECK(right != 0);
}

void speed_reaches_captions_sound_and_frame_rate_changes() {
  Project project = make_project();
  const int64_t id = add(project, 0, 0);
  set_speed(project, id, 2, false);
  // Speech at 4 to 6 s in the source is heard at 2 to 3 s on the timeline.
  CHECK(add_captions(project, id, {{"hello there", 4.0, 6.0}}) == 1);
  const Clip* caption = nullptr;
  for (const Clip& clip : project.clips) {
    if (clip.kind == ClipKind::Text) caption = &clip;
  }
  CHECK(caption && caption->start == 20 && caption->duration == 10);

  const std::vector<AudioClip> sounds = audio_clips(project);
  CHECK(sounds.size() == 1 && near(sounds[0].speed.speed, 2.0) && near(sounds[0].duration, 5.0));
  CHECK(audio_clips(make_project()).empty());

  Project ramped = make_project();
  const int64_t clip = add(ramped, 0, 0);
  set_keyframe(ramped, clip, "speed", 10, 1.0);
  set_keyframe(ramped, clip, "speed", 30, 2.0);
  const double at_two_seconds = layers_at(ramped, 20)[0].source_seconds;
  change_frame_rate(ramped, 60);
  CHECK(close_to(layers_at(ramped, 120)[0].source_seconds, at_two_seconds, 1e-9));
}

// Stereo sine, the same on both channels.
std::vector<float> stereo_sine(double hz, size_t frames) {
  std::vector<float> samples(frames * 2);
  for (size_t i = 0; i < frames; ++i) samples[i * 2] = samples[i * 2 + 1] = static_cast<float>(0.5 * std::sin(2 * 3.14159265358979323846 * hz * i / 48000));
  return samples;
}

std::vector<float> stretch(const std::vector<float>& input, double speed, size_t output_frames) {
  TimeStretcher stretcher([speed](int64_t frame) { return static_cast<double>(frame) * speed; });
  std::vector<float> output(output_frames * 2);
  size_t written = 0;
  size_t fed = 0;
  while (written < output_frames) {
    if (stretcher.needs_input()) {
      const size_t count = std::min<size_t>(4096, input.size() / 2 - fed);
      if (count == 0) stretcher.finish();
      else stretcher.push(input.data() + fed * 2, count);
      fed += count;
      continue;
    }
    written += stretcher.pull(output.data() + written * 2, output_frames - written);
  }
  return output;
}

// The frequency of a signal, from its upward zero crossings.
double frequency(const std::vector<float>& samples, size_t from, size_t to) {
  int crossings = 0;
  size_t first = 0, last = 0;
  for (size_t i = from + 1; i < to; ++i) {
    if (samples[(i - 1) * 2] < 0 && samples[i * 2] >= 0) {
      if (crossings == 0) first = i;
      last = i;
      ++crossings;
    }
  }
  return crossings < 2 ? 0 : (crossings - 1) * 48000.0 / static_cast<double>(last - first);
}

double rms(const std::vector<float>& samples, size_t from, size_t to) {
  double total = 0;
  for (size_t i = from; i < to; ++i) total += samples[i * 2] * samples[i * 2];
  return std::sqrt(total / static_cast<double>(to - from));
}

void time_stretch_keeps_pitch_and_level() {
  const std::vector<float> tone = stereo_sine(440, 48000 * 4);
  // At its own speed the sound comes out unchanged.
  const std::vector<float> same = stretch(tone, 1.0, 48000);
  double largest_error = 0;
  for (size_t i = 0; i < same.size(); ++i) largest_error = std::max(largest_error, static_cast<double>(std::abs(same[i] - tone[i])));
  CHECK(largest_error < 1e-5);
  // Faster and slower keep the pitch and the level.
  for (const double speed : {0.25, 0.5, 2.0, 4.0}) {
    const auto frames = static_cast<size_t>(48000 * std::min(1.0, 3.5 / speed));
    const std::vector<float> changed = stretch(tone, speed, frames);
    const size_t from = 4096, to = frames - 4096;
    const double hz = frequency(changed, from, to);
    const double level = rms(changed, from, to);
    CHECK(close_to(hz, 440, 4));
    CHECK(close_to(level, 0.5 / std::sqrt(2.0), 0.04));
    if (!close_to(hz, 440, 4) || !close_to(level, 0.5 / std::sqrt(2.0), 0.04)) std::printf("  speed %.2f: %.1f Hz, rms %.3f\n", speed, hz, level);
  }
  // A ramp keeps up with its position: a click in the input lands where the speed says.
  std::vector<float> click(48000 * 6 * 2, 0.0f);
  const size_t click_at = 48000 * 3;  // 3 s into the source.
  click[click_at * 2] = click[click_at * 2 + 1] = 1.0f;
  SpeedCurve ramp;
  ramp.fps = 10;
  ramp.keys = {{0, 1.0, Easing::Linear}, {20, 2.0, Easing::Linear}};  // 1x to 2x over 2 s.
  const double heard_at = ramp.time_for_source(0, 3.0);
  TimeStretcher ramped([&](int64_t frame) { return ramp.source_seconds(0, frame / 48000.0) * 48000; });
  ramped.push(click.data(), click.size() / 2);
  ramped.finish();
  std::vector<float> output(48000 * 3 * 2);
  ramped.pull(output.data(), output.size() / 2);
  size_t loudest = 0;
  for (size_t i = 0; i < output.size() / 2; ++i) {
    if (std::abs(output[i * 2]) > std::abs(output[loudest * 2])) loudest = i;
  }
  CHECK(close_to(static_cast<double>(loudest) / 48000, heard_at, 0.03));

  // The middle of a short beep lands where the speed says, so sound stays with the picture.
  for (const double speed : {0.25, 0.5, 2.0, 4.0}) {
    std::vector<float> beep(48000 * 20 * 2, 0.0f);
    const size_t at = 48000 * 5;
    for (size_t i = 0; i < 4800; ++i) beep[(at + i) * 2] = beep[(at + i) * 2 + 1] = static_cast<float>(0.5 * std::sin(2 * 3.14159265358979323846 * 880 * i / 48000.0));
    TimeStretcher stretcher([speed](int64_t frame) { return static_cast<double>(frame) * speed; });
    stretcher.push(beep.data(), beep.size() / 2);
    stretcher.finish();
    const auto frames = static_cast<size_t>(48000 * (5.0 / speed + 1.0));
    std::vector<float> out(frames * 2);
    stretcher.pull(out.data(), frames);
    double energy = 0, weighted = 0;
    for (size_t i = 0; i < frames; ++i) {
      energy += out[i * 2] * out[i * 2];
      weighted += out[i * 2] * out[i * 2] * static_cast<double>(i);
    }
    const double expected = (static_cast<double>(at) + 2400) / speed / 48000;
    CHECK(close_to(weighted / energy / 48000, expected, 0.006));
  }
}

// A click track: a short decaying 1 kHz tone on every beat over faint noise, fed to the
// detector in uneven batches as a decoder would.
BeatAnalysis detect_clicks(double tempo, double first, double seconds, size_t batch) {
  constexpr int rate = 48000;
  std::vector<float> samples(static_cast<size_t>(seconds * rate));
  uint32_t seed = 12345;
  for (float& sample : samples) {
    seed = seed * 1664525u + 1013904223u;
    sample = (static_cast<float>(seed >> 8) / 16777216.0f - 0.5f) * 0.002f;
  }
  for (double beat = first; beat < seconds - 0.1; beat += 60 / tempo) {
    const auto at = static_cast<size_t>(std::llround(beat * rate));
    for (size_t i = 0; i < static_cast<size_t>(0.04 * rate) && at + i < samples.size(); ++i) {
      const double t = static_cast<double>(i) / rate;
      samples[at + i] += static_cast<float>(0.5 * std::sin(2 * 3.141592653589793 * 1000 * t) * std::exp(-t / 0.01));
    }
  }
  BeatDetector detector(rate);
  for (size_t at = 0; at < samples.size(); at += batch) detector.add(samples.data() + at, std::min(batch, samples.size() - at));
  return detector.finish();
}

// Every detected beat lies within tolerance of a click, and at most one click is missed.
bool beats_match_clicks(const BeatAnalysis& found, double tempo, double first, double seconds, double tolerance) {
  size_t clicks = 0;
  for (double beat = first; beat < seconds - 0.1; beat += 60 / tempo) ++clicks;
  if (found.beats.size() + 1 < clicks || found.beats.size() > clicks) {
    std::printf("  %zu beats for %zu clicks\n", found.beats.size(), clicks);
    return false;
  }
  for (const double beat : found.beats) {
    const double index = std::round((beat - first) * tempo / 60);
    if (std::abs(beat - (first + index * 60 / tempo)) > tolerance) {
      std::printf("  beat at %.4f is off\n", beat);
      return false;
    }
  }
  return true;
}

void beat_detection_finds_tempo_and_beats_of_a_click_track() {
  const BeatAnalysis fast = detect_clicks(120, 0.5, 20, 4096);
  CHECK(std::abs(fast.tempo - 120) < 0.5);
  CHECK(beats_match_clicks(fast, 120, 0.5, 20, 0.003));
  const BeatAnalysis slow = detect_clicks(90, 1.25, 24, 777);
  CHECK(std::abs(slow.tempo - 90) < 0.5);
  CHECK(beats_match_clicks(slow, 90, 1.25, 24, 0.003));
  // One beat a second, as in the sync test clip, lies inside the range.
  const BeatAnalysis sparse = detect_clicks(60, 0.0, 30, 1024);
  CHECK(std::abs(sparse.tempo - 60) < 0.5);
  CHECK(beats_match_clicks(sparse, 60, 0.0, 30, 0.003));
  // Silence, and sound too short to show a tempo, give no beats.
  BeatDetector quiet(48000);
  const std::vector<float> silence(48000 * 10, 0.0f);
  quiet.add(silence.data(), silence.size());
  CHECK(quiet.finish().beats.empty());
  CHECK(quiet.finish().tempo == 0);
  const BeatAnalysis brief = detect_clicks(120, 0.1, 2, 4096);
  CHECK(brief.beats.empty());
}

// A 10 second sound clip at 10 FPS with a beat on every whole second from 1 to 9.
int64_t add_music(Project& project, int64_t at = 0) {
  const int64_t id = add_audio_clip(project, project.video_tracks, "music.wav", 10.0, at);
  Clip& clip = project.clips.back();
  for (int second = 1; second <= 9; ++second) clip.beats.push_back(second);
  clip.tempo = 60;
  return id;
}

void beats_follow_trims_splits_speed_and_frame_rate() {
  Project project = make_project();
  const int64_t music = add_music(project);
  CHECK((beat_frames(project, *find(project, music)) == std::vector<int64_t>{10, 20, 30, 40, 50, 60, 70, 80, 90}));
  // Trimming keeps beats where they were on the timeline and hides the ones cut off.
  CHECK(trim_start(project, music, 23, false));
  CHECK(trim_end(project, music, 75, false));
  CHECK((beat_frames(project, *find(project, music)) == std::vector<int64_t>{30, 40, 50, 60, 70}));
  // Each half of a split shows its own beats, and the cut's own beat starts the right half.
  const int64_t right = split(project, music, 50);
  CHECK((beat_frames(project, *find(project, music)) == std::vector<int64_t>{30, 40}));
  CHECK((beat_frames(project, *find(project, right)) == std::vector<int64_t>{50, 60, 70}));
  CHECK(find(project, right)->beats == find(project, music)->beats);
  // Double speed brings the beats twice as close.
  Project fast = make_project();
  const int64_t quick = add_music(fast);
  CHECK(set_speed(fast, quick, 2, false));
  CHECK((beat_frames(fast, *find(fast, quick)) == std::vector<int64_t>{5, 10, 15, 20, 25, 30, 35, 40, 45}));
  // Along a ramp every beat lands on the frame showing it.
  Project ramp = make_project();
  const int64_t ramped = add_music(ramp);
  CHECK(set_keyframe(ramp, ramped, "speed", 0, 1));
  CHECK(set_keyframe(ramp, ramped, "speed", 60, 2));
  const Clip& ramp_clip = *find(ramp, ramped);
  const std::vector<int64_t> ramp_beats = beat_frames(ramp, ramp_clip);
  CHECK(!ramp_beats.empty());
  bool on_frame = true;
  for (size_t i = 0; i < ramp_beats.size(); ++i) {
    on_frame = on_frame && std::abs(source_time(ramp, ramp_clip, ramp_beats[i]) - ramp_clip.beats[i]) <= 0.5 * 2 / ramp.fps + 1e-9;
  }
  CHECK(on_frame);
  CHECK(frame_for_source(ramp, ramp_clip, 0.5) == 5);
  CHECK(frame_for_source(ramp, ramp_clip, 30) == -1);
  CHECK(frame_for_source(ramp, ramp_clip, -1) == -1);
  // A new frame rate keeps beats at the same moments.
  Project rate = make_project();
  const int64_t rated = add_music(rate);
  change_frame_rate(rate, 20);
  CHECK((beat_frames(rate, *find(rate, rated)) == std::vector<int64_t>{20, 40, 60, 80, 100, 120, 140, 160, 180}));
}

void snapping_reaches_beats() {
  Project project = make_project();
  const int64_t music = add_music(project);
  const int64_t video = add(project, 0, 200);
  CHECK(snap(project, 21, -1, video, 2) == 20);
  CHECK(snap(project, 38, -1, video, 2) == 40);
  CHECK(snap(project, 25, -1, video, 2) == 25);
  // A clip's own beats move with it, so they are left out when it is the one dragged.
  CHECK(snap(project, 21, -1, music, 2) == 21);
  // A negative playhead is no snap target, and a real one still is.
  CHECK(snap(project, 1, -1, video, 2) == 0);
  CHECK(snap(project, 24, 25, video, 2) == 25);
}

std::vector<int64_t> starts_on(const Project& project, int track) {
  std::vector<int64_t> starts;
  for (const Clip& clip : project.clips) {
    if (clip.track == track) starts.push_back(clip.start);
  }
  std::sort(starts.begin(), starts.end());
  return starts;
}

void cut_to_beats_every_one_two_or_four_beats() {
  for (const int every : {1, 2, 4}) {
    Project project = make_project();
    add(project);
    const int64_t music = add_music(project);
    const int expected = every == 1 ? 9 : every == 2 ? 5 : 3;
    CHECK(cut_to_beats(project, music, {}, every) == expected);
    std::vector<int64_t> wanted{0};
    for (int i = 0; i < 9; i += every) wanted.push_back(10 * (i + 1));
    CHECK(starts_on(project, 0) == wanted);
    // The music is never cut, and the pieces play every frame of the source once.
    CHECK(starts_on(project, project.video_tracks) == std::vector<int64_t>{0});
    bool continuous = true;
    for (const Clip& clip : project.clips) {
      if (clip.track == 0) continuous = continuous && near(clip.source_in, static_cast<double>(clip.start) / project.fps);
    }
    CHECK(continuous);
  }
  // Chosen clips are the only ones cut. With none chosen, text such as captions is left alone.
  Project project = make_project();
  const int64_t lower = add(project, 0, 0);
  const int64_t upper = add(project, 1, 0);
  TextStyle style;
  style.text = "Hi";
  add_text(project, 2, style, 100, 0);
  const int64_t music = add_music(project);
  CHECK(cut_to_beats(project, music, {upper}, 4) == 3);
  CHECK(starts_on(project, 0) == std::vector<int64_t>{0});
  CHECK((starts_on(project, 1) == std::vector<int64_t>{0, 10, 50, 90}));
  CHECK(cut_to_beats(project, music, {music}, 1) == 0);
  CHECK(cut_to_beats(project, music, {}, 0) == 0);
  CHECK(cut_to_beats(project, lower, {}, 1) == 0);
  CHECK(cut_to_beats(project, music, {}, 4) == 3);
  CHECK(starts_on(project, 2) == std::vector<int64_t>{0});
}

void loaded_beats_are_sanitized_and_old_clips_have_none() {
  const Clip clip;
  CHECK(clip.beats.empty());
  CHECK(clip.tempo == 0);
  std::vector<double> beats{2.0, -1.0, std::numeric_limits<double>::quiet_NaN(), 1.0, 2.0004, std::numeric_limits<double>::infinity(), 0.0};
  sanitize_beats(beats);
  CHECK((beats == std::vector<double>{0.0, 1.0, 2.0}));
}

// The text caption clip in a project, or nullptr.
const Clip* first_caption(const Project& project) {
  for (const Clip& clip : project.clips) {
    if (clip.kind == ClipKind::Text) return &clip;
  }
  return nullptr;
}

void caption_words_light_up_as_spoken() {
  CHECK(count_words("  one two\tthree\nfour ") == 4);
  CHECK(count_words("") == 0);

  // Grouping keeps each line's words.
  const std::vector<CaptionWord> spoken = {{"Hello", 2.0, 2.4}, {"there", 2.5, 2.9}, {"friend.", 3.0, 3.6}};
  const std::vector<CaptionLine> lines = group_captions(spoken, 7, 0.6);
  CHECK(lines.size() == 1 && lines[0].words.size() == 3 && lines[0].words[2].word == "friend.");

  // Word times are kept in the caption's own time, here starting at 2 s.
  Project project = make_project();  // 10 frames per second.
  const int64_t video = add(project, 0, 0);
  CHECK(add_captions(project, video, lines) == 1);
  const Clip* caption = first_caption(project);
  CHECK(caption && caption->start == 20 && caption->text.highlight && caption->text.words.size() == 3);
  CHECK(caption && near(caption->text.words[0].start, 0.0) && near(caption->text.words[1].start, 0.5) && near(caption->text.words[2].end, 1.6));
  // Before the first word nothing lights up, then each word from the frame it starts in.
  TextStyle style = caption->text;
  CHECK(active_word(style, -0.1) == -1);
  CHECK(active_word(style, 0.0) == 0);
  CHECK(active_word(style, 0.49) == 0);
  CHECK(active_word(style, 0.5) == 1);
  CHECK(active_word(style, 5.0) == 2);  // The last word stays lit to the end.
  CHECK(layers_at(project, 25).back().active_word == 1);
  CHECK(layers_at(project, 31).back().active_word == 2);
  // Off, typed text, or text edited into a different number of words: nothing lights up.
  style.highlight = false;
  CHECK(active_word(style, 0.6) == -1);
  style.highlight = true;
  style.caption = false;
  CHECK(active_word(style, 0.6) == -1);
  style.caption = true;
  style.text = "Hello there my friend.";
  CHECK(active_word(style, 0.6) == -1);
  style.text = "Hullo there friend!";  // A fixed spelling keeps the words.
  CHECK(active_word(style, 0.6) == 1);
  // A line given without words, or whose words don't match its text, highlights nothing.
  Project plain = make_project();
  add_captions(plain, add(plain, 0, 0), {{"no words here", 1.0, 2.0}});
  CHECK(first_caption(plain) && !first_caption(plain)->text.highlight && first_caption(plain)->text.words.empty());
  Project mismatched = make_project();
  add_captions(mismatched, add(mismatched, 0, 0), {{"two words", 1.0, 2.0, {{"one", 1.0, 2.0}}}});
  CHECK(first_caption(mismatched) && first_caption(mismatched)->text.words.empty());

  // A split or a trim keeps every word lit at the same moment on the timeline.
  Project edited = project;
  const int64_t caption_id = first_caption(edited)->id;
  std::vector<int> before;
  for (int64_t f = 20; f < 36; ++f) before.push_back(layers_at(edited, f).back().active_word);
  const int64_t right = split(edited, caption_id, 26);
  CHECK(right != 0);
  CHECK(trim_start(edited, caption_id, 22, false));
  std::vector<int> after;
  for (int64_t f = 20; f < 36; ++f) {
    const std::vector<Layer> layers = layers_at(edited, f);
    after.push_back(layers.back().kind == ClipKind::Text ? layers.back().active_word : -9);
  }
  CHECK(std::equal(after.begin() + 2, after.end(), before.begin() + 2));
  CHECK(after[0] == -9 && after[1] == -9);  // Trimmed off.

  // At double speed the words come twice as fast.
  Project fast = make_project();
  const int64_t quick = add(fast, 0, 0);
  set_speed(fast, quick, 2, false);
  CHECK(add_captions(fast, quick, lines) == 1);
  CHECK(first_caption(fast) && first_caption(fast)->start == 10 && near(first_caption(fast)->text.words[1].start, 0.25));

  // Loaded times are made usable: not finite, backwards or ending before they start.
  std::vector<WordTime> words{{-0.5, -0.2}, {std::numeric_limits<double>::quiet_NaN(), 1.0}, {0.3, 0.1}, {0.2, std::numeric_limits<double>::infinity()}};
  sanitize_words(words);
  CHECK((words == std::vector<WordTime>{{-0.5, -0.2}, {-0.5, 1.0}, {0.3, 0.3}, {0.3, 0.3}}));
}

// The words of "a.mp4": frames at 10 FPS are So 10-13, um 15-18, this 20-23, is 24-26,
// a 27-28, test 29-33, Then 50-54, more 55-59.
Transcripts sample_transcript() {
  return {{"a.mp4", {{"So", 1.0, 1.3}, {"um,", 1.5, 1.8}, {"this", 2.0, 2.3}, {"is", 2.4, 2.6}, {"a", 2.7, 2.8}, {"test.", 2.9, 3.3}, {"Then", 5.0, 5.4}, {"more", 5.5, 5.9}}}};
}

std::vector<std::string> word_texts(const std::vector<TranscriptWord>& words) {
  std::vector<std::string> texts;
  for (const TranscriptWord& word : words) texts.push_back(word.text);
  return texts;
}

void transcript_words_follow_the_timeline() {
  const Transcripts transcripts = sample_transcript();
  Project project = make_project();
  const int64_t id = add(project);
  std::vector<TranscriptWord> words = transcript_words(project, transcripts);
  CHECK(words.size() == 8);
  CHECK(words.size() == 8 && words[0].start == 10 && words[0].end == 13 && words[0].middle == 11 && words[0].clip_id == id);
  CHECK(words.size() == 8 && words[4].start == 27 && words[4].end == 28 && words[4].middle == 27 && words[4].index == 4);
  CHECK(words.size() == 8 && words[7].text == "more" && words[7].start == 55 && words[7].end == 59);
  // A file with no transcript, text and photos have no words.
  CHECK(transcript_words(project, {}).empty());
  // The same file playing at the same moment on a sound track is listed once.
  add_audio_clip(project, project.video_tracks, "a.mp4", 10.0, 0);
  CHECK(transcript_words(project, transcripts).size() == 8);
  // Trimmed words are not heard, and a word counts while its middle is visible.
  CHECK(trim_start(project, id, 12, false));
  CHECK(trim_end(project, id, 32, false));
  project.clips.pop_back();
  words = transcript_words(project, transcripts);
  CHECK((word_texts(words) == std::vector<std::string>{"um,", "this", "is", "a", "test."}));
  CHECK(words.size() == 5 && words.back().end == 32);
  // Speed moves words to where they are heard.
  Project fast = make_project();
  const int64_t quick = add(fast);
  CHECK(set_speed(fast, quick, 2, false));
  words = transcript_words(fast, transcripts);
  CHECK(words.size() == 8 && words[0].start == 5 && words[7].start == 28);
  // A second copy later on the timeline lists its words again, in timeline order.
  add(fast, 0, 60);
  words = transcript_words(fast, transcripts);
  CHECK(words.size() == 16 && words[8].text == "So" && words[8].start == 70);
}

void filler_words_are_recognised() {
  CHECK(is_filler_word("um"));
  CHECK(is_filler_word("Um,"));
  CHECK(is_filler_word("HMM..."));
  CHECK(is_filler_word("euh"));
  CHECK(is_filler_word("mhm"));
  CHECK(is_filler_word("er"));
  CHECK(!is_filler_word("umbrella"));
  CHECK(!is_filler_word("like"));
  CHECK(!is_filler_word("a"));
  CHECK(!is_filler_word(""));
}

void deleting_words_removes_their_time_on_every_track() {
  const Transcripts transcripts = sample_transcript();
  Project project = make_project();
  add(project);
  std::vector<TranscriptWord> words = transcript_words(project, transcripts);
  // "um" goes with the pause after it, keeping 50 ms (1 frame) before "this".
  CHECK((word_cuts(project, words, {1}) == std::vector<FrameRange>{{15, 19}}));
  // Two words in a row are one cut, which stops 1 frame after "this".
  CHECK((word_cuts(project, words, {3, 4}) == std::vector<FrameRange>{{24, 28}}));
  // The last word takes up to 0.25 s after it.
  CHECK((word_cuts(project, words, {7}) == std::vector<FrameRange>{{55, 62}}));
  CHECK((word_cuts(project, words, {1, 7, 99}) == std::vector<FrameRange>{{15, 19}, {55, 62}}));
  CHECK(word_cuts(project, words, {}).empty());

  // Text over the clip and video on another track lose the same time.
  TextStyle style;
  style.text = "Title";
  add_text(project, 1, style, 100, 0);
  const int64_t later = add_clip(project, 2, "b.mp4", 10.0, true, 30);
  const Project before = project;
  CHECK(remove_time(project, word_cuts(project, words, {1})) == 4);
  CHECK(length(project) == 126);
  CHECK(find(project, later)->start == 26);
  CHECK((starts_on(project, 0) == std::vector<int64_t>{0, 15}));
  CHECK((starts_on(project, 1) == std::vector<int64_t>{0, 15}));
  words = transcript_words(project, transcripts);
  CHECK((word_texts(words) == std::vector<std::string>{"So", "this", "is", "a", "test.", "Then", "more"}));
  CHECK(words.size() == 7 && words[1].start == 16);
  // The right half plays on from just before "this".
  for (const Clip& clip : project.clips) {
    if (clip.track == 0 && clip.start == 15) CHECK(near(clip.source_in, 1.9));
  }
  // Words cut after an earlier cut go just as cleanly.
  CHECK(remove_time(project, word_cuts(project, words, {2, 3})) == 4);
  CHECK((word_texts(transcript_words(project, transcripts)) == std::vector<std::string>{"So", "this", "test.", "Then", "more"}));
  // Nothing to remove changes nothing.
  Project unchanged = before;
  CHECK(remove_time(unchanged, {}) == 0);
  CHECK(remove_time(unchanged, {{40, 40}, {30, 20}}) == 0);
  CHECK(unchanged.clips == before.clips);
  // Overlapping ranges are merged, and a range past the end only shortens the timeline.
  CHECK(remove_time(unchanged, {{10, 20}, {15, 25}, {120, 200}}) == 15 + 10);
  CHECK(length(unchanged) == 105);
}

void long_pauses_shrink_to_a_quarter_second() {
  const Transcripts transcripts = sample_transcript();
  Project project = make_project();
  add(project);
  std::vector<TranscriptWord> words = transcript_words(project, transcripts);
  // Before the first word, between "test." and "Then", and after the last word.
  CHECK((pause_cuts(project, words) == std::vector<FrameRange>{{0, 7}, {34, 48}, {62, 100}}));
  CHECK(remove_time(project, pause_cuts(project, words)) == 59);
  words = transcript_words(project, transcripts);
  CHECK(words.size() == 8 && words[0].start == 3 && words[6].start - words[5].end == 3 && length(project) - words[7].end == 3);
  // Once shortened, nothing more is found.
  CHECK(pause_cuts(project, words).empty());
  // A pause across a cut between two pieces of a clip counts as one pause.
  Project pieces = make_project();
  const int64_t whole = add(pieces);
  CHECK(split(pieces, whole, 40) != 0);
  CHECK((pause_cuts(pieces, transcript_words(pieces, transcripts)) == std::vector<FrameRange>{{0, 7}, {34, 48}, {62, 100}}));
  // So does a word cut next to a piece's edge, which keeps 50 ms before the next piece's word.
  CHECK(split(pieces, whole, 19) != 0);
  CHECK((word_cuts(pieces, transcript_words(pieces, transcripts), {1}) == std::vector<FrameRange>{{15, 19}}));

  // A clip speaking during another's pause keeps its word and a quarter second either side.
  Project both = make_project();
  add(both);
  Transcripts two = transcripts;
  two["b.wav"] = {{"Hey", 4.0, 4.4}};
  add_audio_clip(both, both.video_tracks, "b.wav", 10.0, 0);
  words = transcript_words(both, two);
  CHECK(words.size() == 9);
  CHECK((pause_cuts(both, words) == std::vector<FrameRange>{{0, 7}, {34, 37}, {47, 48}, {62, 100}}));
  // A clip with no words heard is left alone.
  Project silent = make_project();
  add(silent);
  CHECK(pause_cuts(silent, transcript_words(silent, {{"a.mp4", {}}})).empty());
}

void enhanced_sound_plays_the_cleaned_file_and_blends_by_strength() {
  Project project = make_project();
  const int64_t id = add(project, 0, 0);
  Clip* clip = const_cast<Clip*>(find(project, id));
  clip->effects.volume = 0.5;
  // No preset, or a preset whose cleaned sound is not ready yet: the clip's own sound.
  clip->sound_path = "clean.wav";
  CHECK(audio_clips(project)[0].path == clip->path);
  clip->effects.enhance = "Podcaster";
  clip->sound_path.clear();
  CHECK(audio_clips(project)[0].path == clip->path);
  CHECK(audio_clips(project)[0].blend_path.empty());

  // Ready and at full strength: only the cleaned file, with volume and timing unchanged.
  clip->sound_path = "clean.wav";
  clip->sound_gain = 1;
  clip->original_gain = 2;
  AudioClip full = audio_clips(project)[0];
  CHECK(full.path == "clean.wav");
  CHECK(near(full.mix, 1) && full.blend_path.empty());
  CHECK(near(full.volume, 0.5));
  CHECK(near(full.source_in, clip->source_in));

  // Strength 0: the original at the cleaned sound's loudness.
  clip->effects.enhance_strength = 0;
  AudioClip none = audio_clips(project)[0];
  CHECK(none.path == clip->path && near(none.mix, 2) && none.blend_path.empty());

  // In between: one sound, the cleaned file blended with the original before any stretch.
  clip->effects.enhance_strength = 0.25;
  AudioClip blend = audio_clips(project)[0];
  CHECK(blend.path == "clean.wav" && near(blend.mix, 0.25));
  CHECK(blend.blend_path == clip->path && near(blend.blend_mix, 0.75 * 2));
  CHECK(audio_clips(project).size() == 1);

  // Speed and splits apply to the blend as to any sound.
  CHECK(set_speed(project, id, 2, false));
  const int64_t right = split(project, id, 10);
  CHECK(right != 0);
  const std::vector<AudioClip> pieces = audio_clips(project);
  CHECK(pieces.size() == 2);
  CHECK(pieces[1].path == "clean.wav" && pieces[1].blend_path == find(project, right)->path);
  CHECK(near(pieces[1].speed.speed, 2));
}

int main() {
  loudness_matches_bs1770();
  limiter_keeps_peaks_under_the_ceiling();
  odd_frame_rates_round_to_a_standard_rate();
  add_places_clip_and_avoids_overlap();
  add_fits_into_a_gap_only_when_there_is_room();
  split_keeps_every_frame_of_the_source();
  split_refuses_a_clip_edge();
  remove_leaves_a_gap_unless_rippled();
  move_takes_the_nearest_free_position();
  trim_start_changes_source_and_keeps_picture_in_place();
  trim_start_stops_at_the_media_and_the_previous_clip();
  trim_end_stops_at_the_media_and_the_next_clip();
  ripple_trims_move_later_clips();
  trim_end_respects_earlier_source_trim();
  snap_finds_nearest_edge_within_threshold();
  flatten_prefers_the_higher_track();
  flatten_keeps_gaps_and_does_not_break_covered_edges();
  flatten_of_an_empty_project_is_empty();
  tracks_only_accept_the_right_kind_of_clip();
  layers_stack_from_the_bottom_up();
  opacity_and_fades_combine();
  dissolve_shows_the_outgoing_clip_underneath();
  dissolve_past_the_end_of_the_media_holds_the_last_frame();
  dissolve_with_nothing_before_it_is_just_a_fade();
  split_keeps_effects_at_the_ends_they_belong_to();
  text_clips_trim_freely_and_show_as_layers();
  captions_group_by_length_pauses_and_sentences();
  captions_become_text_clips_timed_to_the_picture();
  every_sound_is_mixed_not_only_the_top_clip();
  audio_crossfades_during_a_dissolve();
  masks_apply_only_when_background_removal_is_on();
  photos_stretch_freely_and_make_no_sound();
  changing_frame_rate_keeps_clips_in_place();
  groups_move_together_or_not_at_all();
  aspect_keeps_the_shorter_side_and_even_sizes();
  resizing_locks_at_edge_to_edge();
  plain_splits_continue_but_dissolves_and_jumps_do_not();
  effect_stack_adds_removes_and_reorders();
  effect_parameters_default_clamp_and_reject_unknowns();
  every_catalogue_effect_has_sane_ranges();
  sanitize_drops_unknown_effects_and_clamps_values();
  effects_travel_with_layers_and_splits_and_old_clips_have_none();
  transition_catalogue_is_sane_and_unknown_ids_dissolve();
  shader_transitions_tag_the_outgoing_and_incoming_layers();
  a_dissolve_or_a_missing_outgoing_clip_never_uses_the_shader();
  a_split_keeps_the_transition_only_on_the_left_half();
  blend_catalogue_is_sane_and_unknown_ids_blend_normally();
  blend_modes_travel_with_layers_and_splits_and_old_clips_are_normal();
  keyframes_interpolate_linearly_and_with_easing();
  keyframes_hold_outside_their_range_and_fall_back_when_absent();
  keyframed_properties_reach_the_layers();
  keyframe_edits_update_remove_and_set_easing();
  split_gives_each_half_its_own_keyframes();
  trims_keep_keyframes_on_the_same_source_frame();
  frame_rate_changes_scale_keyframes();
  loaded_keyframes_are_sanitized_and_old_clips_have_none();
  speed_curves_integrate_exactly_and_invert();
  speed_changes_length_and_source_time();
  split_and_trim_follow_the_speed();
  speed_ramps_shape_source_time_and_length();
  speed_reaches_captions_sound_and_frame_rate_changes();
  time_stretch_keeps_pitch_and_level();
  beat_detection_finds_tempo_and_beats_of_a_click_track();
  beats_follow_trims_splits_speed_and_frame_rate();
  snapping_reaches_beats();
  cut_to_beats_every_one_two_or_four_beats();
  loaded_beats_are_sanitized_and_old_clips_have_none();
  caption_words_light_up_as_spoken();
  transcript_words_follow_the_timeline();
  filler_words_are_recognised();
  deleting_words_removes_their_time_on_every_track();
  long_pauses_shrink_to_a_quarter_second();
  enhanced_sound_plays_the_cleaned_file_and_blends_by_strength();
  std::printf("%d checks, %d failed\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}

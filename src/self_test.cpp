#include "self_test.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QMetaObject>
#include <QTextStream>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <functional>
#include <random>
#include <thread>
#include <vector>

#include "media_bin_model.h"
#include "player.h"
#include "timeline_model.h"

namespace {

using Clock = std::chrono::steady_clock;

void on_ui(Player& player, const std::function<void()>& work) {
  QMetaObject::invokeMethod(&player, work, Qt::BlockingQueuedConnection);
}

void sleep_ms(int milliseconds) {
  std::this_thread::sleep_for(std::chrono::milliseconds(milliseconds));
}

double percentile(std::vector<double> values, double fraction) {
  if (values.empty()) return 0;
  std::sort(values.begin(), values.end());
  return values[static_cast<size_t>(fraction * static_cast<double>(values.size() - 1))];
}

// Returns how long the frame took to arrive in milliseconds, or -1 on timeout.
double timed_seek(Player& player, double target) {
  const auto start = Clock::now();
  on_ui(player, [&] { player.seek(target); });
  while (!player.is_ready_at(target)) {
    if (Clock::now() - start > std::chrono::seconds(5)) return -1;
    std::this_thread::sleep_for(std::chrono::microseconds(200));
  }
  return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

void report_latency(QTextStream& out, const QString& name, const std::vector<double>& values, int timeouts) {
  out << name << " count=" << values.size() << " timeouts=" << timeouts << " p50_ms=" << percentile(values, 0.5)
      << " p95_ms=" << percentile(values, 0.95) << " max_ms=" << percentile(values, 1.0) << "\n";
}

// Plays for a while, then reports what actually reached the screen.
void measure_playback(QTextStream& out, Player& player, const QString& name, int rate, double from, double seconds, double frame_time) {
  on_ui(player, [&] { player.seek(from); });
  while (!player.is_ready_at(from)) sleep_ms(1);
  sleep_ms(300);  // Let the read-ahead fill, as it would once a user presses play.

  player.start_recording();
  on_ui(player, [&] {
    if (rate == 1) player.togglePlay();
    else player.set_rate_for_test(rate);
  });
  sleep_ms(static_cast<int>(seconds * 1000));
  const bool audio = player.audio_active();
  std::vector<Player::DisplayedFrame> frames = player.stop_recording();
  on_ui(player, [&] { player.pause(); });

  // The first few frames can be the pre-start picture, so measure once it moves.
  size_t start = 0;
  while (start + 1 < frames.size() && frames[start].source_seconds == frames[start + 1].source_seconds) ++start;

  int skipped = 0;
  int hitches = 0;
  double worst_gap = 0;
  std::vector<double> offsets;
  std::vector<double> gaps;
  const double step = std::abs(rate) * frame_time;
  for (size_t i = start + 1; i < frames.size(); ++i) {
    const double moved = std::abs(frames[i].source_seconds - frames[i - 1].source_seconds);
    const double gap = frames[i].wall_seconds - frames[i - 1].wall_seconds;
    if (moved > step * 1.5) skipped += static_cast<int>(std::lround(moved / frame_time)) - std::abs(rate);
    if (gap > frame_time * 1.5) ++hitches;
    worst_gap = std::max(worst_gap, gap);
    gaps.push_back(gap * 1000);
    offsets.push_back(std::abs(frames[i].clock_seconds - frames[i].source_seconds) * 1000);
  }
  const double elapsed = frames.size() > start + 1 ? frames.back().wall_seconds - frames[start].wall_seconds : 0;
  out << name << " audio_clock=" << (audio ? "yes" : "no") << " frames_shown=" << gaps.size()
      << " fps=" << (elapsed > 0 ? static_cast<double>(gaps.size()) / elapsed : 0) << " skipped_frames=" << skipped
      << " hitches=" << hitches << " gap_p50_ms=" << percentile(gaps, 0.5) << " gap_p99_ms=" << percentile(gaps, 0.99)
      << " worst_gap_ms=" << worst_gap * 1000 << " offset_p50_ms=" << percentile(offsets, 0.5)
      << " offset_p99_ms=" << percentile(offsets, 0.99) << " offset_max_ms=" << percentile(offsets, 1.0) << "\n";
}

void run(Player& player, QString clip_path, QString report_path) {
  QFile file(report_path);
  if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
    QMetaObject::invokeMethod(qApp, [] { QCoreApplication::exit(1); }, Qt::QueuedConnection);
    return;
  }
  QTextStream out(&file);

  on_ui(player, [&] { player.open(clip_path); });
  double duration = 0, rate = 0;
  on_ui(player, [&] {
    duration = player.duration();
    rate = player.frame_rate();
  });
  out << "clip=\"" << clip_path << "\" duration=" << duration << " fps=" << rate << " error=\"" << player.error() << "\"\n";
  if (duration <= 0 || rate <= 0 || !player.error().isEmpty()) {
    out.flush();
    QMetaObject::invokeMethod(qApp, [] { QCoreApplication::exit(1); }, Qt::QueuedConnection);
    return;
  }
  const double frame_time = 1.0 / rate;
  const double last = duration - frame_time * 2;

  // Random access: the frame must be correct, however far the jump.
  std::mt19937 random(48);
  std::uniform_real_distribution<double> anywhere(0.0, last);
  std::vector<double> random_ms;
  int random_timeouts = 0, wrong_frames = 0;
  for (int i = 0; i < 100; ++i) {
    const double target = std::round(anywhere(random) / frame_time) * frame_time;
    const double ms = timed_seek(player, target);
    if (ms < 0) ++random_timeouts;
    else random_ms.push_back(ms);
    if (!player.is_exact_at(target)) ++wrong_frames;
    if (i % 10 == 9) {
      out << "progress seek " << i + 1 << " last_ms=" << ms << " timeouts=" << random_timeouts << "\n";
      out.flush();
    }
  }
  report_latency(out, "seek_random", random_ms, random_timeouts);
  out << "seek_random wrong_frames=" << wrong_frames << "\n";

  // Stepping, including backwards across a keyframe boundary.
  const double middle = std::round(duration / 2 / frame_time) * frame_time;
  timed_seek(player, middle);
  std::vector<double> forward_ms, backward_ms;
  int step_timeouts = 0, step_wrong = 0;
  for (int i = 1; i <= 120; ++i) {
    const double target = middle + i * frame_time;
    const double ms = timed_seek(player, target);
    if (ms < 0) ++step_timeouts;
    else forward_ms.push_back(ms);
    if (!player.is_exact_at(target)) ++step_wrong;
  }
  for (int i = 119; i >= 0; --i) {
    const double target = middle + i * frame_time;
    const double ms = timed_seek(player, target);
    if (ms < 0) ++step_timeouts;
    else backward_ms.push_back(ms);
    if (!player.is_exact_at(target)) ++step_wrong;
  }
  report_latency(out, "step_forward", forward_ms, step_timeouts);
  report_latency(out, "step_backward", backward_ms, step_timeouts);
  out << "step wrong_frames=" << step_wrong << "\n";

  // Scrubbing: targets arrive faster than they can all be served.
  player.start_recording();
  const int scrub_requests = 180;
  for (int i = 0; i < scrub_requests; ++i) {
    const double target = last * (i + 1) / scrub_requests;
    on_ui(player, [&] { player.seek(target); });
    sleep_ms(16);
  }
  const double final_target = last;
  const auto settle = Clock::now();
  while (!player.is_ready_at(final_target) && Clock::now() - settle < std::chrono::seconds(5)) sleep_ms(1);
  const double settle_ms = std::chrono::duration<double, std::milli>(Clock::now() - settle).count();
  sleep_ms(100);
  const std::vector<Player::DisplayedFrame> scrubbed = player.stop_recording();
  double worst_gap = 0;
  for (size_t i = 1; i < scrubbed.size(); ++i) worst_gap = std::max(worst_gap, scrubbed[i].wall_seconds - scrubbed[i - 1].wall_seconds);
  out << "scrub requests=" << scrub_requests << " pictures_shown=" << scrubbed.size() << " worst_gap_ms=" << worst_gap * 1000
      << " settle_ms=" << settle_ms << "\n";

  const double play_seconds = std::min(30.0, last - 1.0);
  measure_playback(out, player, "play_1x", 1, 0.0, play_seconds, frame_time);
  const double shuttle_seconds = std::min(5.0, last / 8);
  measure_playback(out, player, "play_2x", 2, 0.0, shuttle_seconds, frame_time);
  measure_playback(out, player, "play_4x", 4, 0.0, shuttle_seconds, frame_time);
  measure_playback(out, player, "reverse_1x", -1, last, shuttle_seconds, frame_time);

  out.flush();
  file.close();
  QMetaObject::invokeMethod(qApp, [] { QCoreApplication::exit(0); }, Qt::QueuedConnection);
}

void run_timeline(Player& player, MediaBinModel& media_bin, TimelineModel& timeline, QString report_path) {
  QFile file(report_path);
  if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
    QMetaObject::invokeMethod(qApp, [] { QCoreApplication::exit(1); }, Qt::QueuedConnection);
    return;
  }
  QTextStream out(&file);
  bool media_ready = false;
  for (int waited = 0; !media_ready && waited < 15000; waited += 50) {
    on_ui(player, [&] { media_ready = media_bin.count() > 0 && !media_bin.busy(); });
    sleep_ms(50);
  }

  on_ui(player, [&] {
    timeline.addFromMediaBin(0, 0, 0);
    player.showTimeline(&timeline);
    build_test_edit(timeline);
  });

  const std::vector<timeline::Segment> segments = timeline.sequence();
  const double fps = timeline.fps();
  out << "fps=" << fps << " segments=" << segments.size() << "\n";
  for (const timeline::Segment& segment : segments) {
    out << "segment start=" << segment.start << " duration=" << segment.duration << " source_in=" << segment.source_in << "\n";
  }

  // The first and last frame of every segment must be exact.
  int edge_wrong = 0, edge_timeouts = 0;
  std::vector<double> edge_ms;
  for (const timeline::Segment& segment : segments) {
    for (int64_t frame : {segment.start, segment.start + segment.duration - 1}) {
      const double target = static_cast<double>(frame) / fps;
      const double ms = timed_seek(player, target);
      if (ms < 0) ++edge_timeouts;
      else edge_ms.push_back(ms);
      if (!player.is_exact_at(target)) ++edge_wrong;
    }
  }
  report_latency(out, "seek_to_cut_edges", edge_ms, edge_timeouts);
  out << "edge_wrong_frames=" << edge_wrong << "\n";

  // Play the whole edit, comparing each displayed frame against the edit decision.
  on_ui(player, [&] { player.seek(0); });
  while (!player.is_ready_at(0)) sleep_ms(1);
  sleep_ms(300);
  const timeline::Segment& last_segment = segments.back();
  const double total = static_cast<double>(last_segment.start + last_segment.duration) / fps;
  player.start_recording();
  on_ui(player, [&] { player.togglePlay(); });
  const bool audio = [&] { sleep_ms(100); return player.audio_active(); }();
  sleep_ms(static_cast<int>(total * 1000) - 100 + 200);
  const std::vector<Player::DisplayedFrame> frames = player.stop_recording();
  on_ui(player, [&] { player.pause(); });

  int shown_wrong_clip = 0, shown_off_frame = 0, black_frames = 0;
  double worst_gap = 0, worst_cut_gap = 0, worst_offset = 0;
  std::vector<double> gaps;
  for (size_t i = 0; i < frames.size(); ++i) {
    const Player::DisplayedFrame& shown = frames[i];
    if (i > 0) {
      const double gap = (shown.wall_seconds - frames[i - 1].wall_seconds) * 1000;
      gaps.push_back(gap);
      worst_gap = std::max(worst_gap, gap);
      if (shown.clip_id != frames[i - 1].clip_id) worst_cut_gap = std::max(worst_cut_gap, gap);
    }
    if (shown.clip_id == -2) {
      ++black_frames;
      continue;
    }
    const timeline::Segment* expected = nullptr;
    for (const timeline::Segment& segment : segments) {
      if (segment.clip_id == shown.clip_id) expected = &segment;
    }
    if (!expected) {
      ++shown_wrong_clip;
      continue;
    }
    const double expected_source = expected->source_in + (shown.clock_seconds - static_cast<double>(expected->start) / fps);
    const double off = std::abs(expected_source - shown.source_seconds);
    worst_offset = std::max(worst_offset, off * 1000);
    // Two frames allows for the clock moving between choosing a frame and logging it.
    if (off > 2.0 / fps) ++shown_off_frame;
  }
  int expected_frames = 0;
  for (const timeline::Segment& segment : segments) expected_frames += static_cast<int>(segment.duration);
  out << "playback audio_clock=" << (audio ? "yes" : "no") << " frames_shown=" << frames.size() - static_cast<size_t>(black_frames)
      << " expected=" << expected_frames << " black_frames=" << black_frames << " wrong_clip=" << shown_wrong_clip
      << " off_by_over_2_frames=" << shown_off_frame << " worst_offset_ms=" << worst_offset << " gap_p50_ms=" << percentile(gaps, 0.5)
      << " gap_p99_ms=" << percentile(gaps, 0.99) << " worst_gap_ms=" << worst_gap << " worst_gap_at_cut_ms=" << worst_cut_gap << "\n";

  // Each late frame, and what was on screen either side of it.
  for (size_t i = 1; i < frames.size(); ++i) {
    const double gap = (frames[i].wall_seconds - frames[i - 1].wall_seconds) * 1000;
    if (gap < 25) continue;
    out << "late at_clock=" << frames[i].clock_seconds << " gap_ms=" << gap << " clip " << frames[i - 1].clip_id << "->" << frames[i].clip_id
        << " source " << frames[i - 1].source_seconds << "->" << frames[i].source_seconds << "\n";
  }
  out.flush();
  file.close();
  QMetaObject::invokeMethod(qApp, [] { QCoreApplication::exit(0); }, Qt::QueuedConnection);
}

}  // namespace

void build_layered_edit(TimelineModel& timeline, int layers) {
  // A clip fills V1. The others are inset pictures with their own looks, on top.
  timeline.addFromMediaBin(0, 0, 0);
  const auto set = [&](const char* name, double value) { timeline.setSelectedProperty(QString::fromLatin1(name), value); };
  set("saturation", 1.2);
  set("contrast", 1.1);
  if (layers >= 2) {
    timeline.addFromMediaBin(0, 1, 0);
    set("scale", 0.45);
    set("x", 0.25);
    set("y", -0.25);
    set("rotation", 8);
    set("temperature", 0.5);
  }
  if (layers >= 3) {
    timeline.addFromMediaBin(0, 2, 0);
    set("scale", 0.35);
    set("x", -0.28);
    set("y", 0.28);
    set("opacity", 0.8);
    set("saturation", 0);
  }
}

void build_test_edit(TimelineModel& timeline) {
  const auto frames = [&](double seconds) { return static_cast<qint64>(std::llround(seconds * timeline.fps())); };
  timeline.splitAt(frames(4));
  timeline.splitAt(frames(8));
  timeline.splitAt(frames(12));
  timeline.splitAt(frames(16));
  timeline.splitAt(frames(20));
  std::vector<const timeline::Clip*> ordered;
  for (const timeline::Clip& clip : timeline.project().clips) ordered.push_back(&clip);
  std::sort(ordered.begin(), ordered.end(), [](const auto* a, const auto* b) { return a->start < b->start; });
  const int64_t second = ordered[1]->id;
  const int64_t fourth = ordered[3]->id;
  const int64_t sixth = ordered[5]->id;
  timeline.select(second);
  timeline.removeSelected(true);
  timeline.select(fourth);
  timeline.removeSelected(true);
  // The last piece goes further along, to leave a one second gap before it.
  const int64_t last_start = timeline::find(timeline.project(), sixth)->start;
  timeline.set_snapping(false);
  timeline.beginGesture();
  timeline.moveClip(sixth, 0, last_start + frames(1), 1.0);
  timeline.endGesture();
}

void start_self_test(Player& player, const QString& clip_path, const QString& report_path) {
  std::thread(run, std::ref(player), clip_path, report_path).detach();
}

void start_layers_test(Player& player, MediaBinModel& media_bin, TimelineModel& timeline, const QString& report_path) {
  std::thread([&player, &media_bin, &timeline, report_path] {
    QFile file(report_path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
      QMetaObject::invokeMethod(qApp, [] { QCoreApplication::exit(1); }, Qt::QueuedConnection);
      return;
    }
    QTextStream out(&file);
    bool media_ready = false;
    for (int waited = 0; !media_ready && waited < 15000; waited += 50) {
      on_ui(player, [&] { media_ready = media_bin.count() > 0 && !media_bin.busy(); });
      sleep_ms(50);
    }
    const QString layer_mask = qEnvironmentVariable("VIDZ_TEST_LAYER_MASK");
    on_ui(player, [&] {
      player.showTimeline(&timeline);
      build_layered_edit(timeline, 3);
      // Every layer also decodes a mask, for six streams in all.
      if (!layer_mask.isEmpty()) {
        const QString source = QDir::toNativeSeparators(media_bin.get(0).value(QStringLiteral("path")).toString());
        timeline.masks().use_existing_mask(source, layer_mask);
        for (const timeline::Clip& clip : std::vector<timeline::Clip>(timeline.project().clips)) {
          timeline.select(clip.id);
          timeline.setSelectedProperty(QStringLiteral("removeBackground"), true);
        }
      }
    });
    double fps = 0, duration = 0;
    on_ui(player, [&] {
      fps = player.frame_rate();
      duration = player.duration();
    });
    out << "layers=3 fps=" << fps << " duration=" << duration << "\n";
    const double play_seconds = std::min(25.0, duration - 1.0);
    for (int run = 1; run <= 3; ++run) {
      measure_playback(out, player, QStringLiteral("three_layers_run%1").arg(run), 1, 0.0, play_seconds, 1.0 / fps);
      out.flush();
    }
    file.close();
    QMetaObject::invokeMethod(qApp, [] { QCoreApplication::exit(0); }, Qt::QueuedConnection);
  }).detach();
}

void start_timeline_test(Player& player, MediaBinModel& media_bin, TimelineModel& timeline, const QString& report_path) {
  std::thread(run_timeline, std::ref(player), std::ref(media_bin), std::ref(timeline), report_path).detach();
}

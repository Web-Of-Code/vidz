#include "export_test.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMetaObject>
#include <QQuickItem>
#include <QQuickWindow>
#include <QTextStream>
#include <QUrl>
#include <QWindow>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <functional>
#include <iterator>
#include <string>
#include <thread>

#include "export_controller.h"
#include "media_bin_model.h"
#include "player.h"
#include "self_test.h"
#include "engine/audio_sequence.h"
#include "timeline_model.h"

namespace {

void on_ui(QObject& context, const std::function<void()>& work) {
  QMetaObject::invokeMethod(&context, work, Qt::BlockingQueuedConnection);
}

void sleep_ms(int milliseconds) {
  std::this_thread::sleep_for(std::chrono::milliseconds(milliseconds));
}

QQuickItem* find_item(QQuickItem* root, const QString& name) {
  if (root->objectName() == name) return root;
  for (QQuickItem* child : root->childItems()) {
    if (QQuickItem* found = find_item(child, name)) return found;
  }
  return nullptr;
}

// A file's whole sound as Vidz decodes it, mono at 48 kHz.
std::vector<float> mono_sound(const QString& path) {
  std::vector<float> samples;
  AudioSequenceReader::read_mono(QDir::toNativeSeparators(path).toStdString(), [&](const float* data, size_t count, double) {
    samples.insert(samples.end(), data, data + count);
    return true;
  });
  return samples;
}

// The lag, in samples, at which b best matches a over count samples from first.
int best_lag(const std::vector<float>& a, const std::vector<float>& b, size_t first, size_t count, int range) {
  double best = -1e300;
  int lag_at = 0;
  for (int lag = -range; lag <= range; ++lag) {
    double sum = 0;
    for (size_t i = first; i < first + count && i < a.size(); ++i) {
      const auto j = static_cast<std::ptrdiff_t>(i) + lag;
      if (j >= 0 && static_cast<size_t>(j) < b.size()) sum += static_cast<double>(a[i]) * b[static_cast<size_t>(j)];
    }
    if (sum > best) {
      best = sum;
      lag_at = lag;
    }
  }
  return lag_at;
}

// How much of a is left over after taking out the best-scaled copy of b, as a fraction
// of a's energy: near 0 when a is b at another level, near 1 when they are unrelated.
double residual(const std::vector<float>& a, const std::vector<float>& b) {
  double ab = 0;
  double bb = 0;
  double aa = 0;
  const size_t n = std::min(a.size(), b.size());
  for (size_t i = 0; i < n; ++i) {
    ab += static_cast<double>(a[i]) * b[i];
    bb += static_cast<double>(b[i]) * b[i];
    aa += static_cast<double>(a[i]) * a[i];
  }
  if (aa <= 0 || bb <= 0) return 1;
  return std::max(0.0, 1 - ab * ab / (aa * bb));
}

void run(Player& player, MediaBinModel& media_bin, TimelineModel& timeline, ExportController& exporter, QString directory) {
  QFile file(directory + QStringLiteral("/report.txt"));
  if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
    QMetaObject::invokeMethod(qApp, [] { QCoreApplication::exit(1); }, Qt::QueuedConnection);
    return;
  }
  QTextStream out(&file);
  bool media_ready = false;
  for (int waited = 0; !media_ready && waited < 15000; waited += 50) {
    on_ui(exporter, [&] { media_ready = media_bin.count() > 0 && !media_bin.busy(); });
    sleep_ms(50);
  }

  const bool layered = qEnvironmentVariableIsSet("VIDZ_TEST_LAYERED");
  const bool transitions = qEnvironmentVariableIsSet("VIDZ_TEST_TRANSITIONS");
  const bool captions = qEnvironmentVariableIsSet("VIDZ_TEST_CAPTIONS");
  // Word-by-word captions from a words file with known times, through the same path as a
  // WhisperX result: two lines, "One two three four five six" from 1 s, a word every half
  // second, and "Seven eight nine" from 5 s.
  const bool words_test = qEnvironmentVariableIsSet("VIDZ_TEST_WORDS");
  // Editing by transcript, from a words file with known times used as the first file's
  // transcript: captions from it at once, deleting a word, undo, filler words and pauses.
  const bool transcript_test = qEnvironmentVariableIsSet("VIDZ_TEST_TRANSCRIPT");
  // Enhance voice: the first file with this sound preset (VIDZ_TEST_ENHANCE=Podcaster), at
  // VIDZ_TEST_ENHANCE_STRENGTH if set. The export's sound is checked against the cleaned
  // sound and the original, as Vidz decodes them.
  const QString enhance_test = qEnvironmentVariable("VIDZ_TEST_ENHANCE");
  const bool effects = qEnvironmentVariableIsSet("VIDZ_TEST_FX");
  // One clip whose scale goes from 100% to 50% and opacity from 100% to 20% over its first
  // four seconds, set with keyframes the way the Inspector sets them.
  const bool keyframes = qEnvironmentVariableIsSet("VIDZ_TEST_KF");
  // One clip at a changed speed: VIDZ_TEST_SPEED is a number such as 0.5 or 2, or "ramp"
  // for 1x at the start rising to 2x at four seconds, set the way the Inspector sets it.
  const QString speed_test = qEnvironmentVariable("VIDZ_TEST_SPEED");
  // Beats: the first file on V1 and again on V2. Beats are found in the V1 copy's sound and
  // the V2 copy is cut on every VIDZ_TEST_BEATS beats (1, 2 or 4), through the model calls.
  const QString beats_test = qEnvironmentVariable("VIDZ_TEST_BEATS");
  // A shader transition between two back-to-back copies of the first file: VIDZ_TEST_TX is the transition id.
  const QString shader_transition = qEnvironmentVariable("VIDZ_TEST_TX");
  // A hand-made mask gives a known right answer, unlike the model's.
  const QString test_mask = qEnvironmentVariable("VIDZ_TEST_MASK");
  // An overlay (the second file, normally a video with transparency) over the first file with
  // this blend mode id. VIDZ_TEST_OV_LIBRARY=1 takes the overlay from the overlay library instead.
  const QString overlay_blend = qEnvironmentVariable("VIDZ_TEST_OV");
  const bool overlay_from_library = qEnvironmentVariableIsSet("VIDZ_TEST_OV_LIBRARY");
  if (overlay_from_library && timeline.library()) {
    MediaBinModel* library = timeline.library();
    bool library_ready = false;
    for (int waited = 0; !library_ready && waited < 15000; waited += 50) {
      on_ui(exporter, [&] { library_ready = library->count() > 0 && !library->busy(); });
      sleep_ms(50);
    }
  }
  on_ui(exporter, [&] {
    player.showTimeline(&timeline);
    const QString shape = qEnvironmentVariable("VIDZ_TEST_ASPECT");
    if (!shape.isEmpty()) {
      timeline.addFromMediaBin(0, 0, 0);
      timeline.setAspectRatio(shape.section(QLatin1Char(':'), 0, 0).toInt(), shape.section(QLatin1Char(':'), 1, 1).toInt());
      if (qEnvironmentVariableIsSet("VIDZ_TEST_FILL")) timeline.fillSelected();
    } else if (qEnvironmentVariableIsSet("VIDZ_TEST_PHOTO")) {
      // Video on V1, with a photo inset on V2 for its default five seconds.
      timeline.addFromMediaBin(0, 0, 0);
      timeline.addFromMediaBin(1, 1, 0);
    } else if (!test_mask.isEmpty()) {
      timeline.addFromMediaBin(0, 0, 0);
      timeline.addFromMediaBin(1, 1, 0);
      const QString source = QDir::toNativeSeparators(media_bin.get(1).value(QStringLiteral("path")).toString());
      timeline.masks().use_existing_mask(source, test_mask);
      timeline.setSelectedProperty(QStringLiteral("removeBackground"), true);
    } else if (!overlay_blend.isEmpty()) {
      timeline.addFromMediaBin(0, 0, 0);
      if (overlay_from_library) timeline.addFromLibrary(0, 1, 0);
      else timeline.addFromMediaBin(1, 1, 0);
      timeline.setSelectedProperty(QStringLiteral("blend"), overlay_blend);
      // VIDZ_TEST_OV_COLOUR=1 also drains the overlay's colour, brightens it and warms it, which shows the colour sliders reach alpha video.
      if (qEnvironmentVariableIsSet("VIDZ_TEST_OV_COLOUR")) {
        timeline.setSelectedProperty(QStringLiteral("saturation"), 0.0);
        timeline.setSelectedProperty(QStringLiteral("brightness"), 0.2);
        timeline.setSelectedProperty(QStringLiteral("temperature"), 1.0);
      }
    } else if (!beats_test.isEmpty()) {
      timeline.addFromMediaBin(0, 1, 0);
      timeline.addFromMediaBin(0, 0, 0);
      timeline.findBeats();
    } else if (!speed_test.isEmpty()) {
      timeline.addFromMediaBin(0, 0, 0);
      timeline.setPlayheadHint(0);
      if (speed_test == QStringLiteral("ramp")) {
        timeline.toggleKeyframe(QStringLiteral("speed"));
        timeline.setPlayheadHint(std::llround(4 * timeline.fps()));
        timeline.setSelectedProperty(QStringLiteral("speed"), 2.0);
        timeline.setPlayheadHint(0);
      } else {
        timeline.setSelectedProperty(QStringLiteral("speed"), speed_test.toDouble());
      }
    } else if (keyframes) {
      timeline.addFromMediaBin(0, 0, 0);
      const auto at_seconds = [&](double seconds) { timeline.setPlayheadHint(std::llround(seconds * timeline.fps())); };
      at_seconds(0);
      timeline.toggleKeyframe(QStringLiteral("scale"));
      timeline.toggleKeyframe(QStringLiteral("opacity"));
      at_seconds(4);
      timeline.setSelectedProperty(QStringLiteral("scale"), 0.5);
      timeline.setSelectedProperty(QStringLiteral("opacity"), 0.2);
      at_seconds(0);
    } else if (effects) {
      // One clip with the whole effect stack: VIDZ_TEST_FX lists the ids, or "all".
      timeline.addFromMediaBin(0, 0, 0);
      const QString wanted = qEnvironmentVariable("VIDZ_TEST_FX");
      for (const QVariant& entry : timeline.effectCatalogue()) {
        const QString id = entry.toMap().value(QStringLiteral("id")).toString();
        if (wanted == QStringLiteral("all") || wanted.split(QLatin1Char(',')).contains(id)) timeline.addEffect(id);
      }
    } else if (!shader_transition.isEmpty()) {
      timeline.addFromMediaBin(0, 0, 0);
      timeline.addFromMediaBin(0, 0, -1);
      timeline.setSelectedProperty(QStringLiteral("dissolveIn"), 1.0);
      timeline.setSelectedProperty(QStringLiteral("transition"), shader_transition);
    } else if (!enhance_test.isEmpty()) {
      timeline.addFromMediaBin(0, 0, 0);
    } else if (captions || words_test || transcript_test) {
      // The first file's speech becomes caption clips, through the real WhisperX run.
      timeline.addFromMediaBin(0, 0, 0);
    } else if (transitions) {
      // Red, then blue dissolving in over a second and fading out, with music throughout.
      timeline.addFromMediaBin(0, 0, -1);
      timeline.addFromMediaBin(1, 0, -1);
      timeline.setSelectedProperty(QStringLiteral("dissolveIn"), 1.0);
      timeline.setSelectedProperty(QStringLiteral("fadeOut"), 1.0);
      timeline.addFromMediaBin(2, timeline.video_tracks(), 0);
      timeline.setSelectedProperty(QStringLiteral("volume"), 0.5);
    } else if (layered) {
      // Two pictures and text, which fills all three video tracks.
      build_layered_edit(timeline, 2);
      timeline.addText(0);
      timeline.setSelectedProperty(QStringLiteral("text"), QStringLiteral("Boca Chica"));
      timeline.setSelectedProperty(QStringLiteral("y"), 0.38);
    } else {
      timeline.addFromMediaBin(0, 0, 0);
      build_test_edit(timeline);
      // A second file tests a different shape and frame rate in the same edit.
      if (media_bin.count() > 1) timeline.addFromMediaBin(1, 0, -1);
    }
  });

  // A format that needs an editing copy can't export until the copy is done.
  bool copies_pending = true;
  while (copies_pending) {
    sleep_ms(50);
    on_ui(exporter, [&] { copies_pending = timeline.copies_pending(); });
  }

  double check_seconds = 2.0;
  QString enhance_wav;
  QString enhance_source;
  if (!enhance_test.isEmpty()) {
    // The presets are listed by the script in the background at start.
    bool listed = false;
    for (int waited = 0; !listed && waited < 60000; waited += 100) {
      on_ui(exporter, [&] { listed = !timeline.sound_preset_list().isEmpty() || !timeline.sound_preset_error().isEmpty(); });
      sleep_ms(100);
    }
    on_ui(exporter, [&] {
      timeline.setSelectedProperty(QStringLiteral("enhance"), enhance_test);
      if (qEnvironmentVariableIsSet("VIDZ_TEST_ENHANCE_STRENGTH")) {
        timeline.setSelectedProperty(QStringLiteral("enhanceStrength"), qEnvironmentVariable("VIDZ_TEST_ENHANCE_STRENGTH").toDouble());
      }
    });
    QString state;
    QString error;
    const auto started = std::chrono::steady_clock::now();
    for (int waited = 0; waited < 900000; waited += 200) {
      on_ui(exporter, [&] {
        const QVariantMap look = timeline.selected_properties();
        state = look.value(QStringLiteral("enhanceState")).toString();
        error = look.value(QStringLiteral("enhanceError")).toString();
      });
      if (state == QStringLiteral("ready") || state == QStringLiteral("failed") || state == QStringLiteral("missing")) break;
      sleep_ms(200);
    }
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    on_ui(exporter, [&] {
      const timeline::Project playable = timeline.playable_project(true);
      if (!playable.clips.empty()) {
        enhance_wav = QString::fromStdString(playable.clips.front().sound_path);
        enhance_source = QString::fromStdString(playable.clips.front().path);
      }
    });
    out << "enhance preset=\"" << enhance_test << "\" state=" << state << " error=\"" << error << "\" seconds=" << seconds
        << " sound=\"" << QDir::toNativeSeparators(enhance_wav) << "\"\n";
    out.flush();
  }
  if (effects) {
    // Saving and reopening must keep the stack. A file from before effect lists existed
    // (version 5, no "fx") must open with none.
    const QString saved = directory + QStringLiteral("/fx_roundtrip.vidz");
    const QString old_file = directory + QStringLiteral("/fx_old_format.vidz");
    size_t before_count = 0, after_count = 0, old_count = 99;
    bool same = false, old_opened = false;
    on_ui(exporter, [&] {
      before_count = timeline.project().clips.empty() ? 0 : timeline.project().clips[0].effects.fx.size();
      const timeline::Project before = timeline.project();
      timeline.saveAs(QUrl::fromLocalFile(saved));
      timeline.open(QUrl::fromLocalFile(saved));
      after_count = timeline.project().clips.empty() ? 0 : timeline.project().clips[0].effects.fx.size();
      same = timeline.project().clips == before.clips;
    });
    QFile saved_file(saved);
    if (saved_file.open(QIODevice::ReadOnly)) {
      QJsonObject root = QJsonDocument::fromJson(saved_file.readAll()).object();
      root.insert(QStringLiteral("version"), 5);
      QJsonArray clips = root.value(QStringLiteral("clips")).toArray();
      for (int i = 0; i < clips.size(); ++i) {
        QJsonObject clip = clips[i].toObject();
        clip.remove(QStringLiteral("fx"));
        clips[i] = clip;
      }
      root.insert(QStringLiteral("clips"), clips);
      QFile out_file(old_file);
      if (out_file.open(QIODevice::WriteOnly)) out_file.write(QJsonDocument(root).toJson());
    }
    on_ui(exporter, [&] {
      old_opened = timeline.open(QUrl::fromLocalFile(old_file));
      old_count = timeline.project().clips.empty() ? 99 : timeline.project().clips[0].effects.fx.size();
      timeline.open(QUrl::fromLocalFile(saved));
    });
    out << "fx effects=" << before_count << " reopened=" << after_count << " identical=" << (same ? "yes" : "no")
        << " old_format_opened=" << (old_opened ? "yes" : "no") << " old_format_effects=" << old_count << '\n';
    out.flush();
  }
  if (!shader_transition.isEmpty()) {
    // The middle of the transition is where preview and export are compared. Saving and
    // reopening must keep the transition, and a version-6 file with none must open as a dissolve.
    std::string kept, old_kept = "unset";
    bool old_opened = false;
    const QString saved = directory + QStringLiteral("/tx_roundtrip.vidz");
    const QString old_file = directory + QStringLiteral("/tx_old_format.vidz");
    on_ui(exporter, [&] {
      for (const timeline::Clip& clip : timeline.project().clips) {
        if (clip.effects.dissolve_in > 0) check_seconds = (static_cast<double>(clip.start) + static_cast<double>(clip.effects.dissolve_in) / 2) / timeline.fps();
      }
      timeline.saveAs(QUrl::fromLocalFile(saved));
      timeline.open(QUrl::fromLocalFile(saved));
      for (const timeline::Clip& clip : timeline.project().clips) {
        if (clip.effects.dissolve_in > 0) kept = clip.effects.transition;
      }
    });
    QFile saved_file(saved);
    if (saved_file.open(QIODevice::ReadOnly)) {
      QJsonObject root = QJsonDocument::fromJson(saved_file.readAll()).object();
      root.insert(QStringLiteral("version"), 6);
      QJsonArray clips = root.value(QStringLiteral("clips")).toArray();
      for (int i = 0; i < clips.size(); ++i) {
        QJsonObject clip = clips[i].toObject();
        clip.remove(QStringLiteral("transition"));
        clips[i] = clip;
      }
      root.insert(QStringLiteral("clips"), clips);
      QFile out_file(old_file);
      if (out_file.open(QIODevice::WriteOnly)) out_file.write(QJsonDocument(root).toJson());
    }
    on_ui(exporter, [&] {
      old_opened = timeline.open(QUrl::fromLocalFile(old_file));
      for (const timeline::Clip& clip : timeline.project().clips) {
        if (clip.effects.dissolve_in > 0) old_kept = clip.effects.transition;
      }
      timeline.open(QUrl::fromLocalFile(saved));
    });
    out << "transition id=" << QString::fromStdString(shader_transition.toStdString()) << " reopened=\"" << QString::fromStdString(kept)
        << "\" old_format_opened=" << (old_opened ? "yes" : "no") << " old_format_transition=\"" << QString::fromStdString(old_kept)
        << "\" check_seconds=" << check_seconds << '\n';
    out.flush();
  }
  if (!beats_test.isEmpty()) {
    // Waits for the beats, reports them and how far each is from a whole second, cuts V2 on
    // them, and reports where the cuts fell. Saving and reopening must keep the beats, and a
    // version-10 file (no "beats") must open with none.
    const int every = std::max(1, beats_test.toInt());
    bool found = false;
    QString error;
    for (int waited = 0; !found && error.isEmpty() && waited < 120000; waited += 100) {
      sleep_ms(100);
      on_ui(exporter, [&] {
        for (const timeline::Clip& clip : timeline.project().clips) found = found || !clip.beats.empty();
        if (!found && timeline.selected_properties().value(QStringLiteral("beatState")).toString() == QStringLiteral("none")) error = timeline.last_error();
      });
    }
    timeline::Clip source;
    int cuts = 0;
    QString cut_list;
    double worst_cut_frames = 0;
    double worst_cut_from_beat = 0;
    double snapped_to = -1;
    on_ui(exporter, [&] {
      const timeline::Project& project = timeline.project();
      for (const timeline::Clip& clip : project.clips) {
        if (clip.track == 0) source = clip;
      }
      timeline.select(source.id);
      // A scrub a few frames from the 3 s beat should land on it.
      snapped_to = static_cast<double>(timeline.snapPlayhead(std::llround(3.04 * timeline.fps()), 1.0)) / timeline.fps();
      cuts = timeline.cutToBeats(every);
      std::vector<int64_t> starts;
      for (const timeline::Clip& clip : timeline.project().clips) {
        if (clip.track == 1 && clip.start > 0) starts.push_back(clip.start);
      }
      std::sort(starts.begin(), starts.end());
      for (const int64_t start : starts) {
        const double seconds = static_cast<double>(start) / timeline.fps();
        cut_list += QStringLiteral("%1 ").arg(seconds, 0, 'f', 3);
        worst_cut_frames = std::max(worst_cut_frames, std::abs(seconds - std::round(seconds)) * timeline.fps());
        // The clip starts at 0 at normal speed, so its source time is its timeline time.
        double nearest = 1e9;
        for (const double beat : source.beats) nearest = std::min(nearest, std::abs(seconds - beat));
        worst_cut_from_beat = std::max(worst_cut_from_beat, nearest * timeline.fps());
      }
    });
    double worst_beat = 0;
    QString first_beats;
    for (size_t i = 0; i < source.beats.size(); ++i) {
      worst_beat = std::max(worst_beat, std::abs(source.beats[i] - std::round(source.beats[i])));
      if (i < 6) first_beats += QStringLiteral("%1 ").arg(source.beats[i], 0, 'f', 4);
    }
    const QString saved = directory + QStringLiteral("/beats_roundtrip.vidz");
    const QString old_file = directory + QStringLiteral("/beats_old_format.vidz");
    bool reopened_same = false, old_opened = false;
    size_t old_beats = 99;
    on_ui(exporter, [&] {
      const timeline::Project before = timeline.project();
      timeline.saveAs(QUrl::fromLocalFile(saved));
      timeline.open(QUrl::fromLocalFile(saved));
      reopened_same = timeline.project().clips == before.clips;
    });
    QFile saved_file(saved);
    if (saved_file.open(QIODevice::ReadOnly)) {
      QJsonObject root = QJsonDocument::fromJson(saved_file.readAll()).object();
      root.insert(QStringLiteral("version"), 10);
      QJsonArray clip_list = root.value(QStringLiteral("clips")).toArray();
      for (int i = 0; i < clip_list.size(); ++i) {
        QJsonObject clip = clip_list[i].toObject();
        clip.remove(QStringLiteral("beats"));
        clip.remove(QStringLiteral("tempo"));
        clip_list[i] = clip;
      }
      root.insert(QStringLiteral("clips"), clip_list);
      QFile out_file(old_file);
      if (out_file.open(QIODevice::WriteOnly)) out_file.write(QJsonDocument(root).toJson());
    }
    on_ui(exporter, [&] {
      old_opened = timeline.open(QUrl::fromLocalFile(old_file));
      old_beats = 0;
      for (const timeline::Clip& clip : timeline.project().clips) old_beats += clip.beats.size();
      timeline.open(QUrl::fromLocalFile(saved));
    });
    out << "beats found=" << (found ? "yes" : "no") << " error=\"" << error << "\" tempo=" << source.tempo
        << " count=" << source.beats.size() << " first=\"" << first_beats.trimmed() << "\" worst_from_second_ms=" << worst_beat * 1000
        << " snap_3.04_to=" << snapped_to << '\n';
    out << "beats every=" << every << " cuts=" << cuts << " worst_cut_frames=" << worst_cut_frames << " worst_cut_from_beat_frames=" << worst_cut_from_beat << " cut_seconds=\"" << cut_list.trimmed()
        << "\" reopened_same=" << (reopened_same ? "yes" : "no") << " old_format_opened=" << (old_opened ? "yes" : "no")
        << " old_format_beats=" << old_beats << '\n';
    out.flush();
  }
  if (!speed_test.isEmpty()) {
    // Saving and reopening must keep the speed, and a version-9 file (no "speed") must open
    // at the clip's own speed. The source time at a few moments goes in the report.
    const QString saved = directory + QStringLiteral("/speed_roundtrip.vidz");
    const QString old_file = directory + QStringLiteral("/speed_old_format.vidz");
    timeline::Clip before, after;
    double old_speed = -1;
    bool old_opened = false;
    QString source_times;
    on_ui(exporter, [&] {
      before = timeline.project().clips.front();
      for (const double seconds : {0.0, 1.0, 2.0, 4.0, 6.0, 8.0}) {
        const auto frame = static_cast<int64_t>(std::llround(seconds * timeline.fps()));
        if (frame < before.start + before.duration) {
          source_times += QStringLiteral("%1:%2 ").arg(seconds).arg(timeline::source_time(timeline.project(), before, frame), 0, 'f', 4);
        }
      }
      timeline.saveAs(QUrl::fromLocalFile(saved));
      timeline.open(QUrl::fromLocalFile(saved));
      after = timeline.project().clips.front();
    });
    QFile saved_file(saved);
    if (saved_file.open(QIODevice::ReadOnly)) {
      QJsonObject root = QJsonDocument::fromJson(saved_file.readAll()).object();
      root.insert(QStringLiteral("version"), 9);
      QJsonArray clip_list = root.value(QStringLiteral("clips")).toArray();
      for (int i = 0; i < clip_list.size(); ++i) {
        QJsonObject clip = clip_list[i].toObject();
        clip.remove(QStringLiteral("speed"));
        clip_list[i] = clip;
      }
      root.insert(QStringLiteral("clips"), clip_list);
      QFile out_file(old_file);
      if (out_file.open(QIODevice::WriteOnly)) out_file.write(QJsonDocument(root).toJson());
    }
    on_ui(exporter, [&] {
      old_opened = timeline.open(QUrl::fromLocalFile(old_file));
      if (old_opened && !timeline.project().clips.empty()) old_speed = timeline.project().clips.front().effects.speed;
      timeline.open(QUrl::fromLocalFile(saved));
    });
    out << "speed test=" << speed_test << " speed=" << before.effects.speed << " speed_keyframes="
        << (before.effects.keyframes.count("speed") ? before.effects.keyframes.at("speed").size() : 0)
        << " duration_frames=" << before.duration << " source_span=" << timeline::source_span(timeline.project(), before)
        << " reopened_same=" << (before == after ? "yes" : "no") << " old_format_opened=" << (old_opened ? "yes" : "no")
        << " old_format_speed=" << old_speed << " source_at=\"" << source_times.trimmed() << "\"\n";
    out.flush();
  }
  if (keyframes) {
    // Saving and reopening must keep the keyframes, and a version-8 file (no "keyframes")
    // must open with none and the plain values.
    const QString saved = directory + QStringLiteral("/kf_roundtrip.vidz");
    const QString old_file = directory + QStringLiteral("/kf_old_format.vidz");
    timeline::KeyframeMap before, after, old_keys;
    double old_scale = -1;
    bool old_opened = false;
    on_ui(exporter, [&] {
      before = timeline.project().clips.front().effects.keyframes;
      timeline.saveAs(QUrl::fromLocalFile(saved));
      timeline.open(QUrl::fromLocalFile(saved));
      after = timeline.project().clips.front().effects.keyframes;
    });
    QFile saved_file(saved);
    if (saved_file.open(QIODevice::ReadOnly)) {
      QJsonObject root = QJsonDocument::fromJson(saved_file.readAll()).object();
      root.insert(QStringLiteral("version"), 8);
      QJsonArray clip_list = root.value(QStringLiteral("clips")).toArray();
      for (int i = 0; i < clip_list.size(); ++i) {
        QJsonObject clip = clip_list[i].toObject();
        clip.remove(QStringLiteral("keyframes"));
        clip_list[i] = clip;
      }
      root.insert(QStringLiteral("clips"), clip_list);
      QFile out_file(old_file);
      if (out_file.open(QIODevice::WriteOnly)) out_file.write(QJsonDocument(root).toJson());
    }
    on_ui(exporter, [&] {
      old_opened = timeline.open(QUrl::fromLocalFile(old_file));
      if (old_opened && !timeline.project().clips.empty()) {
        old_keys = timeline.project().clips.front().effects.keyframes;
        old_scale = timeline.project().clips.front().effects.scale;
      }
      timeline.open(QUrl::fromLocalFile(saved));
    });
    const auto describe = [](const timeline::KeyframeMap& map) {
      QString text;
      for (const auto& [property, keys] : map) {
        text += QString::fromStdString(property) + QLatin1Char(':');
        for (const timeline::Keyframe& key : keys) {
          text += QStringLiteral("%1=%2/%3,").arg(key.frame).arg(key.value).arg(QString::fromLatin1(timeline::easing_name(key.easing)));
        }
        text += QLatin1Char(' ');
      }
      return text.trimmed();
    };
    out << "keyframes set=\"" << describe(before) << "\" reopened_same=" << (before == after ? "yes" : "no")
        << " old_format_opened=" << (old_opened ? "yes" : "no") << " old_format_keyframes=" << old_keys.size()
        << " old_format_scale=" << old_scale << '\n';
    out.flush();
  }
  if (!overlay_blend.isEmpty()) {
    // The overlay is on V2 and its middle is where preview and export are compared. Saving and
    // reopening must keep the blend mode, and a version-7 file with none must open as normal.
    std::string kept, old_kept = "unset";
    bool old_opened = false, overlay_found = false, has_alpha = false;
    int clips = 0;
    const QString saved = directory + QStringLiteral("/ov_roundtrip.vidz");
    const QString old_file = directory + QStringLiteral("/ov_old_format.vidz");
    on_ui(exporter, [&] {
      clips = static_cast<int>(timeline.project().clips.size());
      for (const timeline::Clip& clip : timeline.project().clips) {
        if (clip.track == 1) {
          overlay_found = true;
          check_seconds = (static_cast<double>(clip.start) + static_cast<double>(clip.duration) / 2) / timeline.fps();
        }
      }
      const QVariantMap media = overlay_from_library && timeline.library() ? timeline.library()->get(0) : media_bin.get(1);
      has_alpha = media.value(QStringLiteral("hasAlpha")).toBool();
      timeline.saveAs(QUrl::fromLocalFile(saved));
      timeline.open(QUrl::fromLocalFile(saved));
      for (const timeline::Clip& clip : timeline.project().clips) {
        if (clip.track == 1) kept = clip.effects.blend;
      }
    });
    QFile saved_file(saved);
    if (saved_file.open(QIODevice::ReadOnly)) {
      QJsonObject root = QJsonDocument::fromJson(saved_file.readAll()).object();
      root.insert(QStringLiteral("version"), 7);
      QJsonArray clip_list = root.value(QStringLiteral("clips")).toArray();
      for (int i = 0; i < clip_list.size(); ++i) {
        QJsonObject clip = clip_list[i].toObject();
        clip.remove(QStringLiteral("blend"));
        clip_list[i] = clip;
      }
      root.insert(QStringLiteral("clips"), clip_list);
      QFile out_file(old_file);
      if (out_file.open(QIODevice::WriteOnly)) out_file.write(QJsonDocument(root).toJson());
    }
    on_ui(exporter, [&] {
      old_opened = timeline.open(QUrl::fromLocalFile(old_file));
      for (const timeline::Clip& clip : timeline.project().clips) {
        if (clip.track == 1) old_kept = clip.effects.blend;
      }
      timeline.open(QUrl::fromLocalFile(saved));
    });
    out << "overlay blend=" << overlay_blend << " clips=" << clips << " overlay_found=" << (overlay_found ? "yes" : "no")
        << " source_has_alpha=" << (has_alpha ? "yes" : "no") << " reopened=\"" << QString::fromStdString(kept)
        << "\" old_format_opened=" << (old_opened ? "yes" : "no") << " old_format_blend=\"" << QString::fromStdString(old_kept)
        << "\" check_seconds=" << check_seconds << '\n';
    out.flush();
  }
  if (captions) {
    QString state = QStringLiteral("idle");
    int added = 0;
    on_ui(exporter, [&] { timeline.generateCaptions(); });
    for (int waited = 0; waited < 600000; waited += 200) {
      sleep_ms(200);
      on_ui(exporter, [&] { state = timeline.caption_state(); });
      if (state != QStringLiteral("running")) break;
    }
    // The first caption's middle is where preview and export are compared.
    on_ui(exporter, [&] {
      for (const timeline::Clip& clip : timeline.project().clips) {
        if (clip.kind != timeline::ClipKind::Text) continue;
        if (added++ == 0) check_seconds = (static_cast<double>(clip.start) + static_cast<double>(clip.duration) / 2) / timeline.fps();
      }
    });
    out << "captions state=" << state << " added=" << added << " check_seconds=" << check_seconds << '\n';
    for (const timeline::Clip& clip : timeline.project().clips) {
      if (clip.kind == timeline::ClipKind::Text) {
        out << "caption start=" << clip.start << " duration=" << clip.duration << " track=" << clip.track << " text=\"" << QString::fromStdString(clip.text.text) << "\"" << '\n';
      }
    }
    out.flush();
  }

  if (words_test) {
    // Writes the words file, applies it, and reports which word lights up when. The check
    // frame is in the middle of "three", so the preview and export pictures show it lit.
    const QString words_file = directory + QStringLiteral("/words.json");
    {
      QJsonArray list;
      const char* spoken[] = {"One", "two", "three", "four", "five", "six", "Seven", "eight", "nine"};
      for (int i = 0; i < 9; ++i) {
        const double start = i < 6 ? 1.0 + 0.5 * i : 5.0 + 0.5 * (i - 6);
        list.append(QJsonObject{{QStringLiteral("word"), QString::fromLatin1(spoken[i])}, {QStringLiteral("start"), start}, {QStringLiteral("end"), start + 0.4}});
      }
      QFile file(words_file);
      if (file.open(QIODevice::WriteOnly)) file.write(QJsonDocument(QJsonObject{{QStringLiteral("words"), list}}).toJson());
    }
    int added = 0;
    QString lit;
    bool reopened_same = false, old_opened = false, old_highlight = true;
    size_t old_words = 99;
    on_ui(exporter, [&] {
      int64_t base = 0;
      for (const timeline::Clip& clip : timeline.project().clips) {
        if (clip.track == 0) base = clip.id;
      }
      added = timeline.apply_captions_file(words_file, base);
      // The lit word at a few moments, by the layers the preview and export draw.
      for (const double seconds : {0.9, 1.0, 1.2, 1.5, 2.25, 3.6, 4.9, 5.0, 6.2}) {
        const int64_t frame = std::llround(seconds * timeline.fps());
        int word = -9;
        for (const timeline::Layer& layer : timeline::layers_at(timeline.project(), frame)) {
          if (layer.kind == timeline::ClipKind::Text) word = layer.active_word;
        }
        lit += QStringLiteral("%1:%2 ").arg(seconds).arg(word);
      }
      check_seconds = 2.2;
      const QString saved = directory + QStringLiteral("/words_roundtrip.vidz");
      const timeline::Project before = timeline.project();
      timeline.saveAs(QUrl::fromLocalFile(saved));
      timeline.open(QUrl::fromLocalFile(saved));
      reopened_same = timeline.project().clips == before.clips;
    });
    const QString saved = directory + QStringLiteral("/words_roundtrip.vidz");
    const QString old_file = directory + QStringLiteral("/words_old_format.vidz");
    QFile saved_file(saved);
    if (saved_file.open(QIODevice::ReadOnly)) {
      QJsonObject root = QJsonDocument::fromJson(saved_file.readAll()).object();
      root.insert(QStringLiteral("version"), 11);
      QJsonArray clip_list = root.value(QStringLiteral("clips")).toArray();
      for (int i = 0; i < clip_list.size(); ++i) {
        QJsonObject clip = clip_list[i].toObject();
        clip.remove(QStringLiteral("words"));
        clip.remove(QStringLiteral("textHighlight"));
        clip.remove(QStringLiteral("textHighlightColor"));
        clip_list[i] = clip;
      }
      root.insert(QStringLiteral("clips"), clip_list);
      QFile out_file(old_file);
      if (out_file.open(QIODevice::WriteOnly)) out_file.write(QJsonDocument(root).toJson());
    }
    on_ui(exporter, [&] {
      old_opened = timeline.open(QUrl::fromLocalFile(old_file));
      old_words = 0;
      old_highlight = false;
      for (const timeline::Clip& clip : timeline.project().clips) {
        old_words += clip.text.words.size();
        old_highlight = old_highlight || clip.text.highlight;
      }
      timeline.open(QUrl::fromLocalFile(saved));
    });
    out << "words added=" << added << " lit=\"" << lit.trimmed() << "\" reopened_same=" << (reopened_same ? "yes" : "no")
        << " old_format_opened=" << (old_opened ? "yes" : "no") << " old_format_words=" << old_words
        << " old_format_highlight=" << (old_highlight ? "yes" : "no") << " check_seconds=" << check_seconds << '\n';
    out.flush();
  }

  if (transcript_test) {
    // Frames at 24 FPS: So 24-31, um 36-43, this 48-55, is 58-62, a 65-67, test 70-79,
    // Uh 96-103, then 144-154, more 156-166, and silence to the end at 720.
    const QString words_file = directory + QStringLiteral("/transcript_words.json");
    {
      QJsonArray list;
      const char* spoken[] = {"So", "um,", "this", "is", "a", "test.", "Uh", "then", "more"};
      const double starts[] = {1.0, 1.5, 2.0, 2.4, 2.7, 2.9, 4.0, 6.0, 6.5};
      const double ends[] = {1.3, 1.8, 2.3, 2.6, 2.8, 3.3, 4.3, 6.4, 6.9};
      for (int i = 0; i < 9; ++i) {
        list.append(QJsonObject{{QStringLiteral("word"), QString::fromLatin1(spoken[i])}, {QStringLiteral("start"), starts[i]}, {QStringLiteral("end"), ends[i]}});
      }
      QFile words_out(words_file);
      if (words_out.open(QIODevice::WriteOnly)) words_out.write(QJsonDocument(QJsonObject{{QStringLiteral("words"), list}}).toJson());
    }
    const auto word_list = [&] {
      QString text;
      for (const timeline::TranscriptWord& word : timeline.transcript_words()) text += QStringLiteral("%1@%2 ").arg(QString::fromStdString(word.text)).arg(word.start);
      return text.trimmed();
    };
    const auto text_clips = [&] {
      int count = 0;
      for (const timeline::Clip& clip : timeline.project().clips) count += clip.kind == timeline::ClipKind::Text ? 1 : 0;
      return count;
    };
    on_ui(exporter, [&] {
      int64_t base = 0;
      QString media;
      for (const timeline::Clip& clip : timeline.project().clips) {
        if (clip.track == 0) {
          base = clip.id;
          media = QString::fromStdString(clip.path);
        }
      }
      const bool used = timeline.use_transcript_file(media, words_file);
      out << "transcript used=" << (used ? "yes" : "no") << " words=" << timeline.transcript_words().size()
          << " fillers=" << timeline.transcript_fillers() << " pauses=" << timeline.transcript_pauses()
          << " missing=" << timeline.transcript_missing() << " list=\"" << word_list() << "\"\n";
      // Captions come from the kept transcript at once, with no WhisperX run.
      timeline.select(base);
      timeline.generateCaptions();
      out << "transcript captions=" << text_clips() << " state=" << timeline.caption_state() << '\n';
      const int lit = timeline.transcriptWordAt(150);
      const int lit_pause = timeline.transcriptWordAt(110);
      const int lit_silence = timeline.transcriptWordAt(400);
      // "test." is the sixth word.
      const qint64 length_before = timeline.length_frames();
      const qint64 removed_word = timeline.removeTranscriptWords(QVariantList{QVariant(5)});
      out << "transcript delete removed=" << removed_word << " length=" << length_before << "->" << timeline.length_frames()
          << " list=\"" << word_list() << "\"\n";
      timeline.undo();
      out << "transcript undo length=" << timeline.length_frames() << " words=" << timeline.transcript_words().size() << '\n';
      const qint64 removed_fillers = timeline.removeFillerWords();
      out << "transcript fillers removed=" << removed_fillers << " fillers_left=" << timeline.transcript_fillers()
          << " list=\"" << word_list() << "\"\n";
      const int pauses = timeline.transcript_pauses();
      const qint64 removed_pauses = timeline.shortenPauses();
      out << "transcript pauses found=" << pauses << " removed=" << removed_pauses << " pauses_left=" << timeline.transcript_pauses()
          << " length=" << timeline.length_frames() << " list=\"" << word_list() << "\"\n";
      // Every caption still starts on a word it shows.
      QString captions_at;
      for (const timeline::Clip& clip : timeline.project().clips) {
        if (clip.kind == timeline::ClipKind::Text) captions_at += QStringLiteral("%1+%2:\"%3\" ").arg(clip.start).arg(clip.duration).arg(QString::fromStdString(clip.text.text));
      }
      out << "transcript lit then=" << lit << " pause=" << lit_pause << " silence=" << lit_silence << " captions_after=\"" << captions_at.trimmed() << "\"\n";
      const QString saved = directory + QStringLiteral("/transcript_roundtrip.vidz");
      const timeline::Project before = timeline.project();
      timeline.saveAs(QUrl::fromLocalFile(saved));
      timeline.open(QUrl::fromLocalFile(saved));
      out << "transcript reopened_same=" << (timeline.project().clips == before.clips ? "yes" : "no")
          << " words_after_reopen=" << timeline.transcript_words().size() << '\n';
      // The made-up transcript must not stay in the user's data folder.
      QFile::remove(timeline.transcript_file(media));
    });
    out.flush();
  }

  // The preview's own picture of one frame, to compare against the export.
  if (layered || captions || words_test || effects || !shader_transition.isEmpty() || !test_mask.isEmpty() || !overlay_blend.isEmpty()) {
    on_ui(exporter, [&] { player.seek(check_seconds); });
    while (!player.is_ready_at(check_seconds)) sleep_ms(5);
    sleep_ms(500);
    on_ui(exporter, [&] {
      for (QWindow* candidate : QGuiApplication::topLevelWindows()) {
        auto* window = qobject_cast<QQuickWindow*>(candidate);
        QQuickItem* preview = window ? find_item(window->contentItem(), QStringLiteral("videoPreview")) : nullptr;
        if (!preview) continue;
        const QImage shot = window->grabWindow();
        const qreal ratio = window->effectiveDevicePixelRatio();
        const QPointF corner = preview->mapToScene(QPointF(0, 0));
        shot.copy(QRect(std::lround(corner.x() * ratio), std::lround(corner.y() * ratio), std::lround(preview->width() * ratio),
                        std::lround(preview->height() * ratio)))
            .save(directory + QStringLiteral("/preview_frame.png"));
      }
    });
  }
  out << "fps=" << timeline.fps() << " canvas=" << timeline.canvas_width() << "x" << timeline.canvas_height() << "\n";
  for (const timeline::Segment& segment : timeline.sequence()) {
    out << "segment start=" << segment.start << " duration=" << segment.duration << " source_in=" << segment.source_in << "\n";
  }
  out.flush();

  struct Job {
    const char* name;
    int codec;
    int height;
    int quality;
  };
  const Job jobs[] = {{"h264_high.mp4", 0, 0, 0}, {"hevc_high.mp4", 1, 0, 0}, {"av1_high.mp4", 2, 0, 0},
                      {"h264_standard_720.mkv", 0, 720, 1}, {"h264_small.mp4", 0, 0, 2}};
  // VIDZ_TEST_QUICK exports only the first format, which is enough to compare pictures and speed.
  const size_t job_count = qEnvironmentVariableIsSet("VIDZ_TEST_QUICK") ? 1 : std::size(jobs);
  // VIDZ_TEST_LOUDNESS=off exports the mix as it is. The user's own choice is put back afterwards.
  bool normalize_before = true;
  on_ui(exporter, [&] {
    normalize_before = exporter.normalize_loudness();
    exporter.setNormalizeLoudness(qEnvironmentVariable("VIDZ_TEST_LOUDNESS") != QStringLiteral("off"));
  });
  for (size_t job_index = 0; job_index < job_count; ++job_index) {
    const Job& job = jobs[job_index];
    const QString path = directory + QStringLiteral("/") + QString::fromLatin1(job.name);
    on_ui(exporter, [&] { exporter.start(QUrl::fromLocalFile(path), job.codec, job.height, job.quality); });
    QString state = QStringLiteral("running");
    while (state == QStringLiteral("running")) {
      sleep_ms(50);
      on_ui(exporter, [&] { state = exporter.state(); });
    }
    out << "export name=" << job.name << " state=" << state << " seconds=" << exporter.seconds_taken()
        << " mb=" << static_cast<double>(QFileInfo(path).size()) / (1024.0 * 1024.0) << " error=\"" << exporter.error()
        << "\" part_left=" << (QFile::exists(path + QStringLiteral(".part")) ? "yes" : "no")
        << " loudness_before=" << exporter.loudness_before() << " gain_db=" << exporter.loudness_gain()
        << " loudness_after=" << exporter.loudness_after() << "\n";
    out.flush();
  }
  on_ui(exporter, [&] { exporter.setNormalizeLoudness(normalize_before); });

  if (!enhance_test.isEmpty() && !enhance_wav.isEmpty()) {
    // The clip starts at frame 0 at the start of its file, so the export's sample i is
    // sample i of both the cleaned sound and the original.
    const std::vector<float> exported = mono_sound(directory + QStringLiteral("/") + QString::fromLatin1(jobs[0].name));
    const std::vector<float> cleaned = mono_sound(enhance_wav);
    const std::vector<float> original = mono_sound(enhance_source);
    const size_t first = 5 * kAudioSampleRate;
    const int lag_cleaned = best_lag(cleaned, exported, first, 2 * kAudioSampleRate, 2400);
    const int lag_original = best_lag(original, exported, first, 2 * kAudioSampleRate, 2400);
    out << "enhance export_samples=" << exported.size() << " cleaned_samples=" << cleaned.size() << " original_samples=" << original.size()
        << " lag_vs_cleaned=" << lag_cleaned << " lag_vs_original=" << lag_original
        << " residual_vs_cleaned=" << residual(exported, cleaned) << " residual_vs_original=" << residual(exported, original) << "\n";
    out.flush();
  }

  if (qEnvironmentVariableIsSet("VIDZ_TEST_QUICK")) {
    file.close();
    QMetaObject::invokeMethod(qApp, [] { QCoreApplication::exit(0); }, Qt::QueuedConnection);
    return;
  }
  // Cancelling part-way must leave no file behind.
  const QString cancelled = directory + QStringLiteral("/cancelled.mp4");
  on_ui(exporter, [&] { exporter.start(QUrl::fromLocalFile(cancelled), 0, 0, 0); });
  double progress = 0;
  QString state = QStringLiteral("running");
  while (progress < 0.2 && state == QStringLiteral("running")) {
    sleep_ms(50);
    on_ui(exporter, [&] {
      progress = exporter.progress();
      state = exporter.state();
    });
  }
  on_ui(exporter, [&] { exporter.cancel(); });
  while (state == QStringLiteral("running")) {
    sleep_ms(50);
    on_ui(exporter, [&] { state = exporter.state(); });
  }
  out << "cancel state=" << state << " file_left=" << (QFile::exists(cancelled) ? "yes" : "no")
      << " part_left=" << (QFile::exists(cancelled + QStringLiteral(".part")) ? "yes" : "no") << "\n";
  out.flush();
  file.close();
  QMetaObject::invokeMethod(qApp, [] { QCoreApplication::exit(0); }, Qt::QueuedConnection);
}

}  // namespace

void start_export_test(Player& player, MediaBinModel& media_bin, TimelineModel& timeline, ExportController& exporter,
                       const QString& output_directory) {
  std::thread(run, std::ref(player), std::ref(media_bin), std::ref(timeline), std::ref(exporter), output_directory).detach();
}

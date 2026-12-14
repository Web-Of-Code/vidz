#include "ui_test.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QQuickItem>
#include <QQuickWindow>
#include <QTest>
#include <QTextStream>
#include <QUrl>
#include <QWheelEvent>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

#include "engine/audio_sequence.h"
#include "media_bin_model.h"
#include "media_probe.h"
#include "player.h"
#include "timeline_model.h"

namespace {

constexpr int kStepWaitMs = 60;

QQuickItem* find_item(QQuickItem* root, const QString& name) {
  if (root->objectName() == name) return root;
  for (QQuickItem* child : root->childItems()) {
    if (QQuickItem* found = find_item(child, name)) return found;
  }
  return nullptr;
}

class Driver {
 public:
  Driver(QQuickWindow* window, TimelineModel& timeline, QTextStream& out)
      : window_(window), timeline_(timeline), out_(out) {}

  void check(const QString& name, bool passed, const QString& detail = {}) {
    (passed ? passed_ : failed_)++;
    out_ << (passed ? "PASS " : "FAIL ") << name;
    if (!detail.isEmpty()) out_ << " (" << detail << ")";
    // Shortcuts only reach the active window, which explains many failures at once.
    if (!passed && !window_->isActive()) out_ << " [window had lost focus]";
    out_ << "\n";
    out_.flush();
  }

  QPoint center(const QString& name) {
    QQuickItem* item = find_item(window_->contentItem(), name);
    if (!item) {
      check("found item " + name, false);
      return {};
    }
    return item->mapToScene(QPointF(item->width() / 2, item->height() / 2)).toPoint();
  }

  // Scrolls the panel that holds an item until the item is in the middle of its view, as
  // a person would before using a control further down the Inspector.
  void reveal(const QString& name) {
    QQuickItem* item = find_item(window_->contentItem(), name);
    for (QQuickItem* panel = item ? item->parentItem() : nullptr; panel; panel = panel->parentItem()) {
      if (!panel->inherits("QQuickFlickable")) continue;
      QQuickItem* content = panel->property("contentItem").value<QQuickItem*>();
      if (!content) return;
      const double top = item->mapToItem(content, QPointF(0, 0)).y();
      const double lowest = std::max(0.0, panel->property("contentHeight").toDouble() - panel->height());
      panel->setProperty("contentY", std::clamp(top + item->height() / 2 - panel->height() / 2, 0.0, lowest));
      QTest::qWait(50);
      return;
    }
  }

  // Other apps can take focus during a long run, and input only counts in the active window.
  void keep_active() {
    if (window_->isActive()) return;
    window_->raise();
    window_->requestActivate();
    QTest::qWaitForWindowActive(window_, 1000);
    ++focus_recoveries_;
  }

  int focus_recoveries() const { return focus_recoveries_; }

  void drag(const QPoint& from, const QPoint& to, Qt::KeyboardModifiers modifiers = Qt::NoModifier) {
    keep_active();
    QTest::mouseMove(window_, from);
    QTest::qWait(kStepWaitMs);
    QTest::mousePress(window_, Qt::LeftButton, modifiers, from);
    QTest::qWait(kStepWaitMs);
    // Several steps, because a real drag isn't a single jump.
    for (int step = 1; step <= 8; ++step) {
      QTest::mouseMove(window_, from + (to - from) * step / 8);
      QTest::qWait(16);
    }
    QTest::mouseRelease(window_, Qt::LeftButton, modifiers, to);
    QTest::qWait(kStepWaitMs);
  }

  void click(const QPoint& at) {
    keep_active();
    QTest::mouseMove(window_, at);
    QTest::qWait(kStepWaitMs);
    QTest::mouseClick(window_, Qt::LeftButton, Qt::NoModifier, at);
    QTest::qWait(kStepWaitMs);
  }

  void right_click(const QPoint& at) {
    keep_active();
    QTest::mouseMove(window_, at);
    QTest::qWait(kStepWaitMs);
    QTest::mouseClick(window_, Qt::RightButton, Qt::NoModifier, at);
    QTest::qWait(kStepWaitMs * 3);
  }

  void key(Qt::Key key, Qt::KeyboardModifiers modifiers = Qt::NoModifier) {
    keep_active();
    QTest::keyClick(window_, key, modifiers);
    QTest::qWait(kStepWaitMs);
  }

  const timeline::Clip* clip_at(size_t index) const {
    return index < sorted().size() ? timeline::find(timeline_.project(), sorted()[index]) : nullptr;
  }

  std::vector<int64_t> sorted() const {
    std::vector<const timeline::Clip*> clips;
    for (const timeline::Clip& clip : timeline_.project().clips) clips.push_back(&clip);
    std::sort(clips.begin(), clips.end(), [](const auto* a, const auto* b) { return a->start < b->start; });
    std::vector<int64_t> ids;
    for (const timeline::Clip* clip : clips) ids.push_back(clip->id);
    return ids;
  }

  int failed() const { return failed_; }
  int passed() const { return passed_; }

 private:
  QQuickWindow* window_;
  TimelineModel& timeline_;
  QTextStream& out_;
  int passed_ = 0;
  int failed_ = 0;
  int focus_recoveries_ = 0;
};

QString describe(const timeline::Clip* clip) {
  return clip ? QStringLiteral("start=%1 duration=%2 track=%3 in=%4").arg(clip->start).arg(clip->duration).arg(clip->track).arg(clip->source_in, 0, 'f', 3)
              : QStringLiteral("no clip");
}

}  // namespace

void run_ui_test(QQuickWindow* window, MediaBinModel& media_bin, TimelineModel& timeline, const QString& report_path) {
  auto* file = new QFile(report_path);
  if (!file->open(QIODevice::WriteOnly | QIODevice::Text)) {
    QCoreApplication::exit(1);
    return;
  }
  QTextStream out(file);
  Driver ui(window, timeline, out);

  window->requestActivate();
  ui.check("window became active", QTest::qWaitForWindowActive(window, 5000));
  // A file can be listed before its details are read, so wait for the first one's length too.
  for (int waited = 0; waited < 15000; waited += 50) {
    const bool described = media_bin.count() > 0 && media_bin.get(0).value(QStringLiteral("durationSeconds")).toDouble() > 0;
    if (!media_bin.busy() && described) break;
    QTest::qWait(50);
  }
  QTest::qWait(500);
  ui.check("media finished reading", !media_bin.busy() && media_bin.count() > 0);

  // Drag from the Media panel to V1.
  QQuickItem* content = find_item(window->contentItem(), QStringLiteral("timelineContent"));
  ui.check("found timeline", content != nullptr);
  if (!content) {
    out.flush();
    QCoreApplication::exit(1);
    return;
  }
  // On a cold start the panels can still be settling into place, and a drag aimed at where
  // they were lands nowhere. Wait until the tile and the timeline stop moving.
  {
    QPointF last_tile, last_content;
    int steady = 0;
    for (int waited = 0; steady < 4 && waited < 10000; waited += 100) {
      QTest::qWait(100);
      QQuickItem* tile = find_item(window->contentItem(), QStringLiteral("binTile_0"));
      const QPointF tile_at = tile ? tile->mapToScene(QPointF(0, 0)) : QPointF();
      const QPointF content_at = content->mapToScene(QPointF(0, 0));
      steady = tile && tile_at == last_tile && content_at == last_content ? steady + 1 : 0;
      last_tile = tile_at;
      last_content = content_at;
    }
  }
  auto scene_x = [&](int64_t frame) { return static_cast<int>(content->mapToScene(QPointF(frame * (20.0 / timeline.fps()), 0)).x()); };
  // Rows from the top are V3, V2, V1, A1, A2.
  const int track_v1_y = static_cast<int>(content->mapToScene(QPointF(0, 40 * 2.5)).y());
  const int track_v2_y = static_cast<int>(content->mapToScene(QPointF(0, 40 * 1.5)).y());

  const QPoint tile_centre = ui.center(QStringLiteral("binTile_0"));
  const QPoint drop_point(scene_x(0) + 40, track_v1_y);
  ui.drag(tile_centre, drop_point);
  ui.check("drag from Media adds a clip", timeline.project().clips.size() == 1,
           describe(ui.clip_at(0)) + QStringLiteral(" from=(%1,%2) to=(%3,%4) window=%5x%6").arg(tile_centre.x()).arg(tile_centre.y())
               .arg(drop_point.x()).arg(drop_point.y()).arg(window->width()).arg(window->height()));
  if (timeline.project().clips.empty()) {
    // Everything after this needs the dropped clip, so stop here instead of crashing.
    const QVariantMap media = media_bin.get(0);
    out << "media 0: duration=" << media.value(QStringLiteral("durationSeconds")).toDouble() << " resolution="
        << media.value(QStringLiteral("resolution")).toString() << " count=" << media_bin.count() << " busy=" << media_bin.busy() << "\n";
    out << "ABORT the rest of the test needs a clip on the timeline\n";
    out.flush();
    QCoreApplication::exit(1);
    return;
  }
  const timeline::Clip* first = ui.clip_at(0);
  ui.check("dropped clip landed on V1", first && first->track == 0);
  const int64_t full_duration = first ? first->duration : 0;

  // The ruler moves the playhead, and S splits there.
  QQuickItem* ruler = find_item(window->contentItem(), QStringLiteral("timelineRuler"));
  const int ruler_y = static_cast<int>(ruler->mapToScene(QPointF(0, 10)).y());
  const int64_t split_frame = first ? first->start + first->duration / 2 : 300;
  ui.click(QPoint(scene_x(split_frame), ruler_y));
  ui.key(Qt::Key_S);
  ui.check("S splits the clip at the playhead", timeline.project().clips.size() == 2);
  const timeline::Clip* left = ui.clip_at(0);
  const timeline::Clip* right = ui.clip_at(1);
  ui.check("split preserves total length", left && right && left->duration + right->duration == full_duration,
           describe(left) + " / " + describe(right));
  ui.check("split right side starts deeper in the source", right && left && std::abs(right->source_in - left->duration / timeline.fps()) < 1e-6);

  ui.key(Qt::Key_Z, Qt::ControlModifier);
  ui.check("Ctrl+Z undoes the split", timeline.project().clips.size() == 1);
  ui.key(Qt::Key_Y, Qt::ControlModifier);
  ui.check("Ctrl+Y redoes the split", timeline.project().clips.size() == 2);

  // Turn snapping off to test moving by an exact amount.
  ui.key(Qt::Key_N);
  ui.check("N turns snapping off", !timeline.snapping());
  right = ui.clip_at(1);
  const int64_t right_id = right->id;
  const int64_t move_frames = static_cast<int64_t>(5 * timeline.fps());
  const QPoint body = ui.center(QStringLiteral("clipBody_%1").arg(right_id));
  ui.drag(body, body + QPoint(100, 0));
  ui.check("dragging moves a clip", timeline::find(timeline.project(), right_id)->start >= split_frame + move_frames - 2,
           describe(timeline::find(timeline.project(), right_id)));

  // With snapping on, the clip jumps back against its neighbour when close enough.
  ui.key(Qt::Key_N);
  const QPoint body2 = ui.center(QStringLiteral("clipBody_%1").arg(right_id));
  const int gap_pixels = static_cast<int>((timeline::find(timeline.project(), right_id)->start - ui.clip_at(0)->duration - ui.clip_at(0)->start) * (20.0 / timeline.fps()));
  ui.drag(body2, body2 - QPoint(gap_pixels - 5, 0));
  const timeline::Clip* moved = timeline::find(timeline.project(), right_id);
  ui.check("snapping closes a small gap", moved->start == ui.clip_at(0)->start + ui.clip_at(0)->duration, describe(moved));

  // Move onto V2 and back.
  const QPoint body3 = ui.center(QStringLiteral("clipBody_%1").arg(right_id));
  ui.drag(body3, QPoint(body3.x(), track_v2_y));
  ui.check("dragging up changes track", timeline::find(timeline.project(), right_id)->track == 1);
  ui.key(Qt::Key_Z, Qt::ControlModifier);
  ui.check("a whole drag is one undo step", timeline::find(timeline.project(), right_id)->track == 0);

  // Trim the right-hand clip from both ends.
  const int64_t before_end = timeline::find(timeline.project(), right_id)->duration;
  const QPoint right_edge = ui.center(QStringLiteral("clipRight_%1").arg(right_id));
  ui.key(Qt::Key_N);
  ui.drag(right_edge, right_edge - QPoint(60, 0));
  const int64_t expected_end = before_end - static_cast<int64_t>(3 * timeline.fps());
  const int64_t trimmed = timeline::find(timeline.project(), right_id)->duration;
  ui.check("dragging the right edge trims", std::llabs(trimmed - expected_end) <= 2, QStringLiteral("duration=%1 expected=%2").arg(trimmed).arg(expected_end));

  const double before_in = timeline::find(timeline.project(), right_id)->source_in;
  const QPoint left_edge = ui.center(QStringLiteral("clipLeft_%1").arg(right_id));
  ui.drag(left_edge, left_edge + QPoint(40, 0));
  const timeline::Clip* head = timeline::find(timeline.project(), right_id);
  ui.check("dragging the left edge trims the source start", std::abs(head->source_in - (before_in + 2.0)) < 0.1, describe(head));
  ui.key(Qt::Key_N);

  // Ripple trimming pulls later clips along.
  const int64_t left_id = ui.clip_at(0)->id;
  const int64_t later_start = timeline::find(timeline.project(), right_id)->start;
  ui.key(Qt::Key_R);
  ui.check("R turns ripple on", timeline.ripple());
  ui.key(Qt::Key_N);
  const QPoint left_clip_edge = ui.center(QStringLiteral("clipRight_%1").arg(left_id));
  ui.drag(left_clip_edge, left_clip_edge - QPoint(40, 0));
  const int64_t later_after = timeline::find(timeline.project(), right_id)->start;
  ui.check("ripple trim moves later clips", std::llabs((later_start - later_after) - static_cast<int64_t>(2 * timeline.fps())) <= 2,
           QStringLiteral("moved %1 frames").arg(later_start - later_after));
  ui.key(Qt::Key_N);
  ui.key(Qt::Key_R);

  // Delete, with and without closing the gap.
  ui.click(ui.center(QStringLiteral("clipBody_%1").arg(left_id)));
  ui.check("clicking selects a clip", timeline.selected_clip() == left_id);
  ui.key(Qt::Key_Delete);
  ui.check("Delete leaves a gap", timeline.project().clips.size() == 1 && timeline::find(timeline.project(), right_id)->start == later_after);
  ui.key(Qt::Key_Z, Qt::ControlModifier);
  ui.click(ui.center(QStringLiteral("clipBody_%1").arg(left_id)));
  const int64_t removed_length = timeline::find(timeline.project(), left_id)->duration;
  ui.key(Qt::Key_Delete, Qt::ShiftModifier);
  ui.check("Shift+Delete closes the gap", timeline.project().clips.size() == 1 && timeline::find(timeline.project(), right_id)->start == later_after - removed_length);
  ui.key(Qt::Key_Z, Qt::ControlModifier);

  // The same two deletes from the right-click menu, which also selects the clip.
  timeline.select(0);
  const QPoint menu_target = ui.center(QStringLiteral("clipBody_%1").arg(left_id));
  ui.right_click(menu_target);
  ui.check("right-click selects the clip", timeline.selected_clip() == left_id);
  ui.click(ui.center(QStringLiteral("clipMenuDelete")));
  ui.check("menu Delete leaves a gap", timeline.project().clips.size() == 1 && timeline::find(timeline.project(), right_id)->start == later_after);
  ui.key(Qt::Key_Z, Qt::ControlModifier);
  ui.check("menu Delete can be undone", timeline.project().clips.size() == 2);
  const timeline::Project before_right_click = timeline.project();
  ui.right_click(ui.center(QStringLiteral("clipRight_%1").arg(left_id)));
  ui.check("right-clicking a clip's edge opens the menu without trimming", timeline.project().clips == before_right_click.clips && find_item(window->contentItem(), QStringLiteral("clipMenuRippleDelete")) != nullptr);
  ui.click(ui.center(QStringLiteral("clipMenuRippleDelete")));
  ui.check("menu Delete and close gap closes it", timeline.project().clips.size() == 1 && timeline::find(timeline.project(), right_id)->start == later_after - removed_length);
  ui.key(Qt::Key_Z, Qt::ControlModifier);

  // Effects. A slider drag changes the look and counts as one undo step.
  ui.click(ui.center(QStringLiteral("clipBody_%1").arg(left_id)));
  ui.reveal(QStringLiteral("effect_opacity"));
  const QPoint opacity_slider = ui.center(QStringLiteral("effect_opacity"));
  const timeline::Effects effects_before = timeline::find(timeline.project(), left_id)->effects;
  ui.drag(opacity_slider + QPoint(100, 0), opacity_slider);
  const double opacity_after = timeline::find(timeline.project(), left_id)->effects.opacity;
  ui.check("dragging the opacity slider changes the clip", opacity_after < effects_before.opacity, QStringLiteral("opacity=%1").arg(opacity_after));
  ui.key(Qt::Key_Z, Qt::ControlModifier);
  ui.check("a whole slider drag is one undo step", timeline::find(timeline.project(), left_id)->effects == effects_before);

  // Enhance voice shows for a clip with sound, with every preset and Off chosen. Cleaning
  // itself is tested by --enhance-test.
  for (int waited = 0; timeline.sound_preset_list().isEmpty() && timeline.sound_preset_error().isEmpty() && waited < 60000; waited += 50) QTest::qWait(50);
  ui.check("the sound presets are listed", timeline.sound_preset_list().size() >= 8, timeline.sound_preset_error());
  ui.reveal(QStringLiteral("enhance_off"));
  QQuickItem* enhance_off = find_item(window->contentItem(), QStringLiteral("enhance_off"));
  ui.check("Enhance voice shows with Off chosen", enhance_off && enhance_off->isVisible() && enhance_off->property("highlighted").toBool());
  QQuickItem* podcaster = find_item(window->contentItem(), QStringLiteral("enhance_Podcaster"));
  ui.check("each preset has a button", podcaster && podcaster->isVisible());
  QQuickItem* strength = find_item(window->contentItem(), QStringLiteral("effect_enhanceStrength"));
  ui.check("the strength slider waits for a preset", strength && !strength->isVisible());

  // Text, including typing that mustn't trigger the editor's letter shortcuts.
  const size_t clips_before_text = timeline.project().clips.size();
  ui.key(Qt::Key_T);
  ui.check("T adds a text clip", timeline.project().clips.size() == clips_before_text + 1);
  const int64_t text_id = timeline.selected_clip();
  const timeline::Clip* text_clip = timeline::find(timeline.project(), text_id);
  ui.check("text clip is on the top video track", text_clip && text_clip->kind == timeline::ClipKind::Text && text_clip->track == 2);
  ui.reveal(QStringLiteral("textContent"));
  ui.click(ui.center(QStringLiteral("textContent")));
  QTest::keyClick(window, Qt::Key_A, Qt::ControlModifier);
  for (const char letter : {'s', 't', 'a', 'r', 's'}) QTest::keyClick(window, letter);
  QTest::qWait(kStepWaitMs);
  ui.check("typing changes the text", timeline::find(timeline.project(), text_id)->text.text == "stars",
           QString::fromStdString(timeline::find(timeline.project(), text_id)->text.text));
  ui.check("typing an S doesn't split a clip", timeline.project().clips.size() == clips_before_text + 1);
  // Clicking the timeline gives keyboard focus back to the editor's shortcuts.
  ui.click(ui.center(QStringLiteral("clipBody_%1").arg(text_id)));
  ui.key(Qt::Key_Delete);
  ui.check("after typing, clicking the timeline lets Delete work", timeline::find(timeline.project(), text_id) == nullptr);

  // Hold and drag on empty timeline to box-select, here across V1 and V2.
  ui.key(Qt::Key_N);
  const std::vector<int64_t> ids_before_box = ui.sorted();
  const int box_left = scene_x(0) + 5;
  const int box_right = scene_x(timeline::length(timeline.project())) + 40;
  const int v3_y = static_cast<int>(content->mapToScene(QPointF(0, 40 * 0.5)).y());
  timeline.select(0);
  ui.drag(QPoint(box_left, v3_y), QPoint(box_right, track_v1_y));
  ui.check("dragging a box selects every clip it touches", timeline.selected_count() == static_cast<int>(ids_before_box.size()),
           QStringLiteral("%1 of %2").arg(timeline.selected_count()).arg(ids_before_box.size()));
  ui.check("a box over V3 and down to V1 changes no clips", ui.sorted() == ids_before_box);

  // The whole selection moves together, as one undo step.
  const timeline::Project before_group = timeline.project();
  const QPoint group_grab = ui.center(QStringLiteral("clipBody_%1").arg(ids_before_box.front()));
  ui.drag(group_grab, group_grab + QPoint(100, 0));
  bool all_moved = true;
  for (const timeline::Clip& clip : before_group.clips) {
    all_moved = all_moved && timeline::find(timeline.project(), clip.id)->start == clip.start + std::llround(5 * timeline.fps());
  }
  ui.check("dragging one selected clip moves them all", all_moved);
  ui.check("the selection survives a group move", timeline.selected_count() == static_cast<int>(ids_before_box.size()));
  ui.key(Qt::Key_Z, Qt::ControlModifier);
  ui.check("a group move is one undo step", timeline.project().clips == before_group.clips);

  // Clicking one clip in a group narrows the selection, and Ctrl+click adds to it.
  ui.click(ui.center(QStringLiteral("clipBody_%1").arg(ids_before_box.front())));
  ui.check("plain click narrows to one clip", timeline.selected_count() == 1);
  QTest::mouseClick(window, Qt::LeftButton, Qt::ControlModifier, ui.center(QStringLiteral("clipBody_%1").arg(ids_before_box.back())));
  QTest::qWait(kStepWaitMs);
  ui.check("Ctrl+click adds a clip", timeline.selected_count() == 2);
  ui.key(Qt::Key_Delete);
  ui.check("Delete removes every selected clip", timeline.project().clips.size() == before_group.clips.size() - 2);
  ui.key(Qt::Key_Z, Qt::ControlModifier);
  ui.check("deleting a group is one undo step", timeline.project().clips == before_group.clips);
  ui.click(QPoint(box_right, v3_y));
  ui.check("clicking empty timeline clears the selection", timeline.selected_count() == 0);
  ui.key(Qt::Key_N);

  // Picture shape.
  const int canvas_long = std::max(timeline.canvas_width(), timeline.canvas_height());
  const int canvas_short = std::min(timeline.canvas_width(), timeline.canvas_height());
  QQuickItem* preview = find_item(window->contentItem(), QStringLiteral("videoPreview"));
  ui.click(ui.center(QStringLiteral("aspect_9x16")));
  QTest::qWait(150);
  ui.check("9:16 makes a vertical picture", timeline.canvas_width() == canvas_short && timeline.canvas_height() == canvas_long);
  ui.check("preview turns vertical", preview && preview->height() > preview->width(), QStringLiteral("%1x%2").arg(preview ? preview->width() : 0).arg(preview ? preview->height() : 0));
  ui.click(ui.center(QStringLiteral("aspect_1x1")));
  QTest::qWait(150);
  ui.check("1:1 makes a square picture", timeline.canvas_width() == canvas_short && timeline.canvas_height() == canvas_short);
  ui.check("preview turns square", preview && std::abs(preview->height() - preview->width()) < 2);
  ui.key(Qt::Key_Z, Qt::ControlModifier);
  ui.check("changing shape can be undone", timeline.canvas_height() == canvas_long);
  ui.click(ui.center(QStringLiteral("aspect_16x9")));
  QTest::qWait(150);
  ui.check("16:9 makes a wide picture", timeline.canvas_width() == canvas_long && timeline.canvas_height() == canvas_short);

  // Fill frame covers a vertical picture with landscape video.
  ui.click(ui.center(QStringLiteral("aspect_9x16")));
  QTest::qWait(150);
  const int64_t fill_target = ids_before_box.front();
  ui.click(ui.center(QStringLiteral("clipBody_%1").arg(fill_target)));
  QTest::qWait(150);
  ui.click(ui.center(QStringLiteral("fillFrame")));
  const double filled_scale = timeline::find(timeline.project(), fill_target)->effects.scale;
  ui.check("Fill frame zooms by the right amount", std::abs(filled_scale - 3.16) < 0.05, QStringLiteral("scale=%1").arg(filled_scale));
  ui.key(Qt::Key_Z, Qt::ControlModifier);
  QTest::qWait(150);

  // Moving and resizing directly on the picture, still in 9:16.
  const auto target_effects = [&] { return timeline::find(timeline.project(), fill_target)->effects; };
  const timeline::Clip* on_screen = timeline::find(timeline.project(), fill_target);
  ui.click(QPoint(scene_x(on_screen->start + on_screen->duration / 2), ruler_y));
  QTest::qWait(300);
  timeline.select(0);
  QTest::qWait(100);
  const QPoint picture_centre = ui.center(QStringLiteral("previewCanvasArea"));
  ui.click(picture_centre);
  ui.check("clicking the picture selects the clip there", timeline.selected_clip() == fill_target);
  const QPoint canvas_size(static_cast<int>(preview->width()), static_cast<int>(preview->height()));
  ui.drag(picture_centre, picture_centre + QPoint(canvas_size.x() / 4, canvas_size.y() / 4));
  ui.check("dragging the picture moves the clip", std::abs(target_effects().x - 0.25) < 0.03 && std::abs(target_effects().y - 0.25) < 0.03,
           QStringLiteral("x=%1 y=%2").arg(target_effects().x).arg(target_effects().y));
  ui.key(Qt::Key_Z, Qt::ControlModifier);
  ui.check("a picture drag is one undo step", target_effects().x == 0 && target_effects().y == 0);

  const QPoint corner = ui.center(QStringLiteral("scaleHandle_3"));
  const QPoint centre_to_corner = corner - picture_centre;
  ui.drag(corner, corner + centre_to_corner);
  ui.check("dragging a corner handle makes the clip bigger", std::abs(target_effects().scale - 2.0) < 0.1, QStringLiteral("scale=%1").arg(target_effects().scale));
  // Zoomed well past the picture, a corner must still be in reach to shrink it again.
  timeline.setSelectedProperty(QStringLiteral("scale"), 6.0);
  QTest::qWait(150);
  QQuickItem* editor = find_item(window->contentItem(), QStringLiteral("previewEditor"));
  const QPoint far_corner = ui.center(QStringLiteral("scaleHandle_3"));
  const QPointF inside = editor->mapFromScene(far_corner);
  ui.check("handles stay in view when zoomed far in", inside.x() >= 0 && inside.x() <= editor->width() && inside.y() >= 0 && inside.y() <= editor->height());
  ui.drag(far_corner, far_corner - (far_corner - picture_centre) / 2);
  ui.check("a corner handle can shrink it again", target_effects().scale < 4.0, QStringLiteral("scale=%1").arg(target_effects().scale));
  window->grabWindow().save(QFileInfo(report_path).absolutePath() + QStringLiteral("/ui_preview_handles.png"));
  ui.key(Qt::Key_Z, Qt::ControlModifier);
  ui.key(Qt::Key_Z, Qt::ControlModifier);
  ui.key(Qt::Key_Z, Qt::ControlModifier);
  ui.check("resizing can be undone", target_effects().scale == 1.0, QStringLiteral("scale=%1").arg(target_effects().scale));

  // Resizing locks at exactly edge to edge, here about 3.16 for wide video in 9:16.
  const double fill_size = timeline.selected_properties().value(QStringLiteral("fillScale")).toDouble();
  ui.check("fill size is known", std::abs(fill_size - 3.16) < 0.05, QStringLiteral("fill=%1").arg(fill_size));
  const QPoint lock_corner = ui.center(QStringLiteral("scaleHandle_3"));
  const QPointF to_corner = QPointF(lock_corner - picture_centre);
  const auto pull_to = [&](double times) { return picture_centre + (to_corner * times).toPoint(); };
  // Drags stay held so the grid can be seen partway through.
  QTest::mouseMove(window, lock_corner);
  QTest::qWait(kStepWaitMs);
  QTest::mousePress(window, Qt::LeftButton, Qt::NoModifier, lock_corner);
  QTest::qWait(kStepWaitMs);
  QTest::mouseMove(window, pull_to(3.1));
  QTest::qWait(kStepWaitMs);
  ui.check("resizing near the fill size locks to exactly edge to edge", std::abs(target_effects().scale - fill_size) < 1e-6, QStringLiteral("scale=%1").arg(target_effects().scale));
  QQuickItem* grid = find_item(window->contentItem(), QStringLiteral("previewGrid"));
  ui.check("the grid shows while resizing", grid && grid->isVisible());
  window->grabWindow().save(QFileInfo(report_path).absolutePath() + QStringLiteral("/ui_edge_lock.png"));
  QTest::mouseMove(window, pull_to(3.5));
  QTest::qWait(kStepWaitMs);
  ui.check("pulling a little further stays locked", std::abs(target_effects().scale - fill_size) < 1e-6, QStringLiteral("scale=%1").arg(target_effects().scale));
  QTest::mouseMove(window, pull_to(4.5));
  QTest::qWait(kStepWaitMs);
  ui.check("pulling much further zooms past it", target_effects().scale > fill_size + 0.3, QStringLiteral("scale=%1").arg(target_effects().scale));
  QTest::mouseMove(window, pull_to(3.2));
  QTest::qWait(kStepWaitMs);
  ui.check("coming back locks again", std::abs(target_effects().scale - fill_size) < 1e-6, QStringLiteral("scale=%1").arg(target_effects().scale));
  QTest::mouseRelease(window, Qt::LeftButton, Qt::NoModifier, pull_to(3.2));
  QTest::qWait(kStepWaitMs);
  ui.check("the grid hides afterwards", grid && !grid->isVisible());
  ui.key(Qt::Key_Z, Qt::ControlModifier);
  ui.check("the whole resize is one undo step", target_effects().scale == 1.0, QStringLiteral("scale=%1").arg(target_effects().scale));

  // The scroll wheel stops there too, and needs extra steps to carry on.
  const auto scroll = [&](int steps) {
    for (int step = 0; step < steps; ++step) {
      QWheelEvent event(QPointF(picture_centre), window->mapToGlobal(QPointF(picture_centre)), QPoint(), QPoint(0, 120), Qt::NoButton,
                        Qt::NoModifier, Qt::NoScrollPhase, false);
      QCoreApplication::sendEvent(window, &event);
      QTest::qWait(30);
    }
  };
  double previous_scale = 0;
  int scrolls = 0;
  while (std::abs(target_effects().scale - fill_size) > 1e-6 && scrolls < 40 && target_effects().scale != previous_scale) {
    previous_scale = target_effects().scale;
    scroll(1);
    ++scrolls;
  }
  ui.check("scrolling stops at exactly edge to edge", std::abs(target_effects().scale - fill_size) < 1e-6, QStringLiteral("scale=%1 after %2 steps").arg(target_effects().scale).arg(scrolls));
  scroll(3);
  ui.check("three more steps stay locked", std::abs(target_effects().scale - fill_size) < 1e-6, QStringLiteral("scale=%1").arg(target_effects().scale));
  scroll(2);
  ui.check("scrolling on deliberately zooms past it", target_effects().scale > fill_size, QStringLiteral("scale=%1").arg(target_effects().scale));
  timeline.select(fill_target);
  timeline.setSelectedProperty(QStringLiteral("scale"), 1.0);
  QTest::qWait(100);

  // A filled clip stops with its edge against the frame's edge when moved.
  ui.click(ui.center(QStringLiteral("fillFrame")));
  QTest::qWait(150);
  const double room_x = (target_effects().scale - 1.0) / 2.0;  // At 9:16, fill leaves room sideways only.
  ui.drag(picture_centre, picture_centre + QPoint(static_cast<int>(canvas_size.x() * room_x + 10), 0));
  ui.check("a filled clip has room to move sideways", room_x > 0.5, QStringLiteral("room=%1").arg(room_x));
  ui.check("moving stops at the frame's edge", std::abs(target_effects().x - room_x) < 0.001, QStringLiteral("x=%1 limit=%2").arg(target_effects().x).arg(room_x));
  ui.drag(picture_centre, picture_centre + QPoint(0, 25));
  ui.check("no gap opens from a small pull up or down", std::abs(target_effects().y) < 0.001, QStringLiteral("y=%1").arg(target_effects().y));
  ui.drag(picture_centre, picture_centre + QPoint(0, canvas_size.y() / 4));
  ui.check("a deliberate pull can still open a gap", target_effects().y > 0.1, QStringLiteral("y=%1").arg(target_effects().y));
  timeline.setSelectedProperty(QStringLiteral("scale"), 1.0);
  timeline.setSelectedProperty(QStringLiteral("x"), 0.0);
  timeline.setSelectedProperty(QStringLiteral("y"), 0.0);
  QTest::qWait(100);

  // Backspace deletes like Delete, but not while typing.
  const size_t clips_before_backspace = timeline.project().clips.size();
  timeline.select(fill_target);
  ui.click(ui.center(QStringLiteral("clipBody_%1").arg(fill_target)));
  ui.key(Qt::Key_Backspace);
  ui.check("Backspace deletes the selected clip", timeline.project().clips.size() == clips_before_backspace - 1);
  ui.key(Qt::Key_Z, Qt::ControlModifier);
  ui.check("deleting with Backspace can be undone", timeline.project().clips.size() == clips_before_backspace);
  ui.key(Qt::Key_T);
  const int64_t typing_id = timeline.selected_clip();
  ui.reveal(QStringLiteral("textContent"));
  ui.click(ui.center(QStringLiteral("textContent")));
  QTest::keyClick(window, Qt::Key_A, Qt::ControlModifier);
  for (const char letter : {'a', 'b', 'c'}) QTest::keyClick(window, letter);
  QTest::keyClick(window, Qt::Key_Backspace);
  QTest::qWait(kStepWaitMs);
  ui.check("Backspace while typing only erases a letter", timeline::find(timeline.project(), typing_id) && timeline::find(timeline.project(), typing_id)->text.text == "ab");
  ui.click(ui.center(QStringLiteral("clipBody_%1").arg(typing_id)));
  ui.key(Qt::Key_Backspace);
  ui.check("after typing, clicking the timeline lets Backspace delete", timeline::find(timeline.project(), typing_id) == nullptr);

  ui.click(ui.center(QStringLiteral("aspect_16x9")));
  QTest::qWait(150);

  // The guide opens from both the button and F1, and closes again.
  QObject* guide = window->findChild<QObject*>(QStringLiteral("shortcutsDialog"));
  ui.key(Qt::Key_F1);
  QTest::qWait(150);
  ui.check("F1 opens the shortcut guide", guide && guide->property("visible").toBool());
  if (guide) QMetaObject::invokeMethod(guide, "close");
  QTest::qWait(150);
  ui.click(ui.center(QStringLiteral("shortcutsButton")));
  QTest::qWait(150);
  ui.check("the button opens the shortcut guide", guide && guide->property("visible").toBool());
  window->grabWindow().save(QFileInfo(report_path).absolutePath() + QStringLiteral("/ui_shortcuts.png"));
  if (guide) QMetaObject::invokeMethod(guide, "close");
  QTest::qWait(150);

  // The export button opens the dialog. The system's file picker can't be driven from here.
  QObject* export_dialog = window->findChild<QObject*>(QStringLiteral("exportDialog"));
  ui.check("found export dialog", export_dialog != nullptr);
  ui.click(ui.center(QStringLiteral("exportButton")));
  QTest::qWait(150);
  ui.check("Export button opens the dialog", export_dialog && export_dialog->property("visible").toBool());
  ui.check("dialog has a start button", find_item(window->contentItem(), QStringLiteral("exportStart")) != nullptr);
  if (export_dialog) QMetaObject::invokeMethod(export_dialog, "close");
  QTest::qWait(150);

  // The transcript panel, on a fresh edit of the first file with a made-up transcript: the
  // words show, a click moves the playhead, shift-click and drag select, Delete cuts and
  // undo brings the words back, and the filler and pause buttons cut.
  {
    const QString folder = QFileInfo(report_path).absolutePath();
    const QString holding = folder + QStringLiteral("/ui_before_transcript.vidz");
    timeline.saveAs(QUrl::fromLocalFile(holding));
    timeline.newProject();
    timeline.addFromMediaBin(0, 0, 0);
    const QString media = timeline.project().clips.empty() ? QString() : QString::fromStdString(timeline.project().clips.front().path);
    const QString words_file = folder + QStringLiteral("/ui_transcript_words.json");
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
    ui.check("a transcript can be given to the file", timeline.use_transcript_file(media, words_file));
    ui.click(ui.center(QStringLiteral("panelTab_transcript")));
    QTest::qWait(200);
    QQuickItem* panel = find_item(window->contentItem(), QStringLiteral("transcriptPanel"));
    ui.check("the Transcript tab shows the panel", panel && panel->isVisible());
    ui.check("the panel lists every word", timeline.transcript_words().size() == 9 && find_item(window->contentItem(), QStringLiteral("transcriptWord_8")));
    QObject* player = window->property("player").value<QObject*>();
    ui.click(ui.center(QStringLiteral("transcriptWord_7")));
    QTest::qWait(300);
    const double position = player ? player->property("position").toDouble() : -1;
    ui.check("clicking a word moves the playhead to it", std::abs(position - 6.0) < 0.05, QStringLiteral("position=%1").arg(position));
    ui.check("the word at the playhead is lit", panel && panel->property("litIndex").toInt() == 7, QStringLiteral("lit=%1").arg(panel ? panel->property("litIndex").toInt() : -9));
    ui.click(ui.center(QStringLiteral("transcriptWord_3")));
    QTest::mouseClick(window, Qt::LeftButton, Qt::ShiftModifier, ui.center(QStringLiteral("transcriptWord_4")));
    QTest::qWait(kStepWaitMs);
    ui.check("shift-click selects a run of words", panel && panel->property("selectionStart").toInt() == 3 && panel->property("selectionEnd").toInt() == 4);
    const qint64 length_before = timeline.length_frames();
    ui.key(Qt::Key_Delete);
    QStringList left;
    for (const timeline::TranscriptWord& word : timeline.transcript_words()) left << QString::fromStdString(word.text);
    // At 60 FPS "is a" takes frames 144 to 171, up to 50 ms before "test.".
    ui.check("Delete cuts the selected words from the timeline", timeline.length_frames() == length_before - 27 && left.join(' ') == QStringLiteral("So um, this test. Uh then more"),
             QStringLiteral("length %1 -> %2, words \"%3\"").arg(length_before).arg(timeline.length_frames()).arg(left.join(' ')));
    ui.key(Qt::Key_Z, Qt::ControlModifier);
    ui.check("undo brings the cut words back", timeline.length_frames() == length_before && timeline.transcript_words().size() == 9);
    ui.drag(ui.center(QStringLiteral("transcriptWord_0")), ui.center(QStringLiteral("transcriptWord_2")));
    ui.check("dragging across words selects them", panel && panel->property("selectionStart").toInt() == 0 && panel->property("selectionEnd").toInt() == 2);
    ui.check("the filler button counts the filler words", timeline.transcript_fillers() == 2);
    ui.click(ui.center(QStringLiteral("removeFillers")));
    ui.check("Remove filler words cuts um and uh", timeline.transcript_fillers() == 0 && timeline.transcript_words().size() == 7);
    ui.key(Qt::Key_Z, Qt::ControlModifier);
    ui.check("the pause button finds the long pauses", timeline.transcript_pauses() == 3);
    ui.click(ui.center(QStringLiteral("shortenPauses")));
    ui.check("Shorten pauses leaves none longer than 0.75 s", timeline.transcript_pauses() == 0 && timeline.transcript_words().size() == 9 && timeline.length_frames() < length_before / 2,
             QStringLiteral("length=%1").arg(timeline.length_frames()));
    window->grabWindow().save(folder + QStringLiteral("/ui_transcript.png"));
    ui.click(ui.center(QStringLiteral("panelTab_media")));
    QTest::qWait(150);
    ui.check("the Media tab comes back", panel && !panel->isVisible() && find_item(window->contentItem(), QStringLiteral("binTile_0"))->isVisible());
    // The made-up transcript must not stay in the user's data folder.
    QFile::remove(timeline.transcript_file(media));
    timeline.open(QUrl::fromLocalFile(holding));
  }

  // Saving and reopening gives back the same edit.
  const timeline::Project before_save = timeline.project();
  const QString project_path = QFileInfo(report_path).absolutePath() + QStringLiteral("/ui_test_project.vidz");
  ui.check("project saves", timeline.saveAs(QUrl::fromLocalFile(project_path)));
  ui.check("saving clears the unsaved marker", !timeline.dirty());
  timeline.newProject();
  ui.check("new project is empty", timeline.project().clips.empty());
  ui.check("project reopens", timeline.open(QUrl::fromLocalFile(project_path)));
  ui.check("reopened project matches", timeline.project().clips == before_save.clips && timeline.project().fps == before_save.fps);

  // An unsaved edit, to be recovered after this process is killed.
  ui.click(QPoint(scene_x(ui.clip_at(0)->start + ui.clip_at(0)->duration / 2), ruler_y));
  ui.key(Qt::Key_S);
  const size_t clip_count = timeline.project().clips.size();
  ui.check("unsaved edit for the crash test was made", timeline.dirty());
  QTest::qWait(3000);
  window->grabWindow().save(QFileInfo(report_path).absolutePath() + QStringLiteral("/ui_test_final.png"));

  out << "RESULT passed=" << ui.passed() << " failed=" << ui.failed() << " focus_recoveries=" << ui.focus_recoveries() << "\n";
  out << "CRASH_TEST clips=" << clip_count << " dirty=" << (timeline.dirty() ? "yes" : "no") << "\n";
  out << "WAITING\n";
  out.flush();
  file->close();
}

void run_mask_flow_test(QQuickWindow* window, MediaBinModel& media_bin, TimelineModel& timeline, const QString& report_path) {
  QFile file(report_path);
  if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
    QCoreApplication::exit(1);
    return;
  }
  QTextStream out(&file);
  Driver ui(window, timeline, out);
  window->requestActivate();
  QTest::qWaitForWindowActive(window, 5000);
  for (int waited = 0; media_bin.busy() && waited < 15000; waited += 50) QTest::qWait(50);
  QTest::qWait(500);

  QQuickItem* content = find_item(window->contentItem(), QStringLiteral("timelineContent"));
  const int track_v1_y = static_cast<int>(content->mapToScene(QPointF(0, 40 * 2.5)).y());
  const int left = static_cast<int>(content->mapToScene(QPointF(40, 0)).x());
  ui.drag(ui.center(QStringLiteral("binTile_0")), QPoint(left, track_v1_y));
  ui.check("clip added", timeline.project().clips.size() == 1);
  const int64_t id = timeline.project().clips.front().id;
  const QString source = QString::fromStdString(timeline.project().clips.front().path);

  ui.click(ui.center(QStringLiteral("clipBody_%1").arg(id)));
  QTest::qWait(200);
  ui.click(ui.center(QStringLiteral("removeBackground")));
  ui.check("button turns removal on", timeline::find(timeline.project(), id)->effects.remove_background);
  const MaskManager::State first_state = timeline.masks().status(source).state;
  ui.check("processing starts right away", first_state == MaskManager::State::Processing || first_state == MaskManager::State::Waiting);

  // The interface must stay responsive while the model works.
  const auto started = QDateTime::currentMSecsSinceEpoch();
  int longest_stall = 0;
  qint64 last_tick = started;
  while (timeline.masks().status(source).state != MaskManager::State::Ready &&
         timeline.masks().status(source).state != MaskManager::State::Failed &&
         QDateTime::currentMSecsSinceEpoch() - started < 300000) {
    QTest::qWait(20);
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    longest_stall = std::max(longest_stall, static_cast<int>(now - last_tick));
    last_tick = now;
  }
  const MaskManager::Status finished = timeline.masks().status(source);
  ui.check("mask finishes", finished.state == MaskManager::State::Ready, finished.error);
  ui.check("mask file exists", QFile::exists(finished.mask_path));
  ui.check("interface stayed responsive", longest_stall < 200, QStringLiteral("longest stall %1 ms").arg(longest_stall));
  out << "mask_seconds=" << (QDateTime::currentMSecsSinceEpoch() - started) / 1000.0 << "\n";

  // Off and on again finds the saved mask, without processing anything.
  ui.click(ui.center(QStringLiteral("removeBackground")));
  ui.check("button turns removal off", !timeline::find(timeline.project(), id)->effects.remove_background);
  ui.click(ui.center(QStringLiteral("removeBackground")));
  ui.check("saved mask is ready immediately", timeline.masks().status(source).state == MaskManager::State::Ready);
  timeline.setSelectedProperty(QStringLiteral("backgroundColor"), QStringLiteral("#00B140"));

  out << "RESULT passed=" << ui.passed() << " failed=" << ui.failed() << "\n";
  out.flush();
  file.close();
  QCoreApplication::exit(0);
}

void run_photo_test(QQuickWindow* window, MediaBinModel& media_bin, TimelineModel& timeline, const QString& report_path) {
  QFile file(report_path);
  if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
    QCoreApplication::exit(1);
    return;
  }
  QTextStream out(&file);
  Driver ui(window, timeline, out);
  window->requestActivate();
  QTest::qWaitForWindowActive(window, 5000);
  for (int waited = 0; media_bin.busy() && waited < 15000; waited += 50) QTest::qWait(50);
  QTest::qWait(500);
  ui.check("photo reads as a photo", media_bin.get(0).value(QStringLiteral("isImage")).toBool());

  QQuickItem* content = find_item(window->contentItem(), QStringLiteral("timelineContent"));
  const int left = static_cast<int>(content->mapToScene(QPointF(40, 0)).x());
  const int track_v2_y = static_cast<int>(content->mapToScene(QPointF(0, 40 * 1.5)).y());
  ui.drag(ui.center(QStringLiteral("binTile_0")), QPoint(left, track_v2_y));
  ui.check("drag adds the photo", timeline.project().clips.size() == 1);
  if (timeline.project().clips.empty()) {
    out.flush();
    QCoreApplication::exit(1);
    return;
  }
  const int64_t id = timeline.project().clips.front().id;
  const auto clip = [&] { return timeline::find(timeline.project(), id); };
  ui.check("photo is on the track it was dropped on", clip()->track == 1);
  ui.check("photo fills five seconds", clip()->duration == std::llround(5 * timeline.fps()), describe(clip()));

  // Snapping would pull the edges to other things, and this test wants exact amounts.
  ui.key(Qt::Key_N);
  const QPoint right_edge = ui.center(QStringLiteral("clipRight_%1").arg(id));
  ui.drag(right_edge, right_edge + QPoint(200, 0));
  ui.check("photo stretches by its right edge", std::llabs(clip()->duration - std::llround(15 * timeline.fps())) <= 2, describe(clip()));
  const QPoint left_edge = ui.center(QStringLiteral("clipLeft_%1").arg(id));
  ui.drag(left_edge, left_edge + QPoint(20, 0));
  ui.check("photo trims from its left edge", std::llabs(clip()->duration - std::llround(14 * timeline.fps())) <= 2, describe(clip()));
  ui.key(Qt::Key_Z, Qt::ControlModifier);
  ui.key(Qt::Key_Z, Qt::ControlModifier);
  ui.key(Qt::Key_N);

  // Even the shortest clip must be big enough to grab.
  timeline.beginGesture();
  timeline.trimClipEnd(id, clip()->start + 1, 1.0);
  timeline.endGesture();
  QTest::qWait(100);
  QQuickItem* tiny = find_item(window->contentItem(), QStringLiteral("clip_%1").arg(id));
  ui.check("a one-frame clip stays wide enough to grab", tiny && tiny->width() >= 14, QStringLiteral("width=%1").arg(tiny ? tiny->width() : 0));
  ui.key(Qt::Key_N);
  const QPoint tiny_edge = ui.center(QStringLiteral("clipRight_%1").arg(id));
  ui.drag(tiny_edge, tiny_edge + QPoint(100, 0));
  ui.check("a one-frame clip can be stretched out again", clip()->duration > std::llround(4 * timeline.fps()), describe(clip()));
  ui.key(Qt::Key_N);

  // The scroll bar is on show even at rest, and dragging it moves along the timeline.
  QQuickItem* bar = find_item(window->contentItem(), QStringLiteral("timelineScrollBar"));
  ui.check("scroll bar exists and is visible", bar && bar->isVisible() && bar->height() > 8 && bar->width() > 100);
  ui.check("scroll bar is always showing", bar && bar->property("policy").toInt() == 2);
  // Make the timeline much longer than the view, so that there is somewhere to scroll.
  timeline.beginGesture();
  timeline.trimClipEnd(id, std::llround(600 * timeline.fps()), 1.0);
  timeline.endGesture();
  QTest::qWait(150);
  if (bar) {
    const double before = bar->property("position").toDouble();
    const double size = bar->property("size").toDouble();
    const QPoint start = bar->mapToScene(QPointF(bar->width() * (before + size / 2), bar->height() / 2)).toPoint();
    ui.drag(start, start + QPoint(static_cast<int>(bar->width() / 3), 0));
    const double after = bar->property("position").toDouble();
    ui.check("dragging the scroll bar scrolls the timeline", after > before + 0.1, QStringLiteral("position %1 to %2").arg(before).arg(after));
    window->grabWindow().save(QFileInfo(report_path).absolutePath() + QStringLiteral("/ui_photo_scrolled.png"));
  }

  out << "RESULT passed=" << ui.passed() << " failed=" << ui.failed() << "\n";
  out.flush();
  file.close();
  QCoreApplication::exit(0);
}

void run_copy_test(QQuickWindow* window, MediaBinModel& media_bin, TimelineModel& timeline, Player& player, const QString& report_path) {
  QFile file(report_path);
  if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
    QCoreApplication::exit(1);
    return;
  }
  QTextStream out(&file);
  Driver ui(window, timeline, out);
  window->requestActivate();
  QTest::qWaitForWindowActive(window, 5000);
  for (int waited = 0; media_bin.busy() && waited < 15000; waited += 50) QTest::qWait(50);
  QTest::qWait(300);
  const QString source = QDir::toNativeSeparators(media_bin.get(0).value(QStringLiteral("path")).toString());
  ui.check("this format is recognised as needing a copy", needs_editing_copy(source));

  // In Source view it reports that it's being prepared, then simply starts working.
  ui.click(ui.center(QStringLiteral("binTile_0")));
  QTest::qWait(200);
  // A copy left by an earlier session is simply ready, with nothing to wait for.
  const bool still_preparing = timeline.copies().status(source).state != DerivedMediaStore::State::Ready;
  ui.check("Source view says when it's preparing", !still_preparing || player.error().contains(QStringLiteral("prepared")), player.error());
  for (int waited = 0; !player.loaded() && waited < 120000; waited += 50) QTest::qWait(50);
  ui.check("Source view shows the clip once prepared", player.loaded() && player.error().isEmpty(), player.error());
  player.seek(3.0);
  for (int waited = 0; !player.is_ready_at(3.0) && waited < 5000; waited += 20) QTest::qWait(20);
  ui.check("the prepared clip seeks to an exact frame", player.is_exact_at(3.0));
  player.togglePlay();
  QTest::qWait(1000);
  const double played_to = player.position();
  player.pause();
  ui.check("the prepared clip plays", played_to > 3.5, QStringLiteral("position=%1").arg(played_to));
  window->grabWindow().save(QFileInfo(report_path).absolutePath() + QStringLiteral("/ui_prepared_source.png"));

  // On the timeline, it reaches the exporter through its copy too.
  timeline.addFromMediaBin(0, 0, 0);
  player.showTimeline(&timeline);
  const timeline::Project playable = timeline.playable_project(true);
  ui.check("export uses the copy for this format", playable.clips.size() == 1 && !playable.clips.front().playback_path.empty());

  // Relinking points every clip that used the old file at the new one.
  const int64_t id = timeline.project().clips.front().id;
  timeline.select(id);
  timeline.splitAt(30);
  const QString other = media_bin.get(1).value(QStringLiteral("path")).toString();
  const bool relinked = timeline.relinkSelected(QUrl::fromLocalFile(other));
  const std::string expected = QDir::toNativeSeparators(other).toStdString();
  bool all_moved = relinked && timeline.project().clips.size() == 2;
  for (const timeline::Clip& clip : timeline.project().clips) all_moved = all_moved && clip.path == expected;
  ui.check("relinking updates every clip using that file", all_moved);
  timeline.undo();
  ui.check("relinking can be undone", QString::fromStdString(timeline.project().clips.front().path) == source);

  out << "RESULT passed=" << ui.passed() << " failed=" << ui.failed() << "\n";
  out.flush();
  file.close();
  QCoreApplication::exit(0);
}

void run_recovery_check(QQuickWindow* window, TimelineModel& timeline, const QString& report_path) {
  QFile file(report_path);
  if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
    QCoreApplication::exit(1);
    return;
  }
  QTextStream out(&file);
  QTest::qWait(500);
  QObject* dialog = window->findChild<QObject*>(QStringLiteral("recoveryDialog"));
  out << "recovery_offered=" << (timeline.recovery_available() ? "yes" : "no") << "\n";
  out << "dialog_visible=" << (dialog && dialog->property("visible").toBool() ? "yes" : "no") << "\n";
  timeline.restoreRecovery();
  QTest::qWait(300);
  out << "recovered_clips=" << timeline.project().clips.size() << "\n";
  out << "marked_unsaved=" << (timeline.dirty() ? "yes" : "no") << "\n";
  out.flush();
  file.close();
  QCoreApplication::exit(0);
}

namespace {

// A 32-bit float stereo WAV as enhance_audio.py writes it, as interleaved samples.
std::vector<float> read_float_wav(const QString& path) {
  QFile file(path);
  if (!file.open(QIODevice::ReadOnly)) return {};
  const QByteArray bytes = file.readAll();
  const qsizetype data = bytes.indexOf("data");
  if (data < 0 || bytes.size() < data + 8) return {};
  std::vector<float> samples(static_cast<size_t>(bytes.size() - data - 8) / sizeof(float));
  std::memcpy(samples.data(), bytes.constData() + data + 8, samples.size() * sizeof(float));
  return samples;
}

// What the mixer plays for these sounds, from the first one's start, interleaved.
std::vector<float> mixed(const std::vector<timeline::AudioClip>& sounds, double seconds) {
  if (sounds.empty()) return {};
  AudioSequenceReader reader(sounds, sounds.front().start);
  std::vector<float> out;
  std::vector<float> chunk;
  const auto wanted = static_cast<size_t>(seconds * kAudioSampleRate) * kAudioChannels;
  while (out.size() < wanted && reader.read(chunk)) out.insert(out.end(), chunk.begin(), chunk.end());
  out.resize(std::min(out.size(), wanted));
  return out;
}

// The largest difference between a and expected(i) over their shared length.
template <typename Expected>
double largest_difference(const std::vector<float>& a, Expected expected) {
  double worst = 0;
  for (size_t i = 0; i < a.size(); ++i) worst = std::max(worst, std::abs(static_cast<double>(a[i]) - expected(i)));
  return worst;
}

// The lag, in samples, at which b best matches a (left channel), within +-range.
int best_lag(const std::vector<float>& a, const std::vector<float>& b, size_t first, size_t count, int range) {
  double best = -1e300;
  int lag_at = 0;
  for (int lag = -range; lag <= range; ++lag) {
    double sum = 0;
    for (size_t i = first; i < first + count; ++i) {
      const auto j = static_cast<std::ptrdiff_t>(i) + lag;
      if (j < 0 || static_cast<size_t>(j) * 2 >= b.size() || i * 2 >= a.size()) continue;
      sum += static_cast<double>(a[i * 2]) * b[static_cast<size_t>(j) * 2];
    }
    if (sum > best) {
      best = sum;
      lag_at = lag;
    }
  }
  return lag_at;
}

}  // namespace

void run_enhance_flow_test(QQuickWindow* window, MediaBinModel& media_bin, TimelineModel& timeline, const QString& report_path) {
  QFile file(report_path);
  if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
    QCoreApplication::exit(1);
    return;
  }
  QTextStream out(&file);
  Driver ui(window, timeline, out);
  window->requestActivate();
  QTest::qWaitForWindowActive(window, 5000);
  for (int waited = 0; media_bin.busy() && waited < 15000; waited += 50) QTest::qWait(50);
  for (int waited = 0; timeline.sound_preset_list().isEmpty() && waited < 60000; waited += 50) QTest::qWait(50);
  QTest::qWait(500);
  ui.check("the sound presets are listed", timeline.sound_preset_list().size() >= 8, timeline.sound_preset_error());

  QQuickItem* content = find_item(window->contentItem(), QStringLiteral("timelineContent"));
  const int track_v1_y = static_cast<int>(content->mapToScene(QPointF(0, 40 * 2.5)).y());
  const int left = static_cast<int>(content->mapToScene(QPointF(40, 0)).x());
  ui.drag(ui.center(QStringLiteral("binTile_0")), QPoint(left, track_v1_y));
  ui.check("clip added", timeline.project().clips.size() == 1);
  if (timeline.project().clips.empty()) {
    out << "RESULT passed=" << ui.passed() << " failed=" << ui.failed() << "\n";
    QCoreApplication::exit(1);
    return;
  }
  const int64_t id = timeline.project().clips.front().id;
  ui.click(ui.center(QStringLiteral("clipBody_%1").arg(id)));
  QTest::qWait(200);
  const auto look = [&] { return timeline.selected_properties(); };
  ui.check("the Inspector offers Enhance voice", look().value(QStringLiteral("canEnhance")).toBool());

  // Choosing a preset starts the cleaned sound in the background.
  ui.reveal(QStringLiteral("enhance_Light touch"));
  ui.click(ui.center(QStringLiteral("enhance_Light touch")));
  ui.check("the preset is set on the clip", timeline::find(timeline.project(), id)->effects.enhance == "Light touch");
  const QString first_state = look().value(QStringLiteral("enhanceState")).toString();
  ui.check("cleaning starts at once", first_state == QStringLiteral("processing") || first_state == QStringLiteral("waiting"), first_state);
  const auto wait_ready = [&](const QString& what) {
    const auto started = QDateTime::currentMSecsSinceEpoch();
    int longest_stall = 0;
    qint64 last_tick = started;
    QString state;
    while (QDateTime::currentMSecsSinceEpoch() - started < 600000) {
      state = look().value(QStringLiteral("enhanceState")).toString();
      if (state == QStringLiteral("ready") || state == QStringLiteral("failed") || state == QStringLiteral("missing")) break;
      QTest::qWait(20);
      const qint64 now = QDateTime::currentMSecsSinceEpoch();
      longest_stall = std::max(longest_stall, static_cast<int>(now - last_tick));
      last_tick = now;
    }
    ui.check(what + " finishes", state == QStringLiteral("ready"), look().value(QStringLiteral("enhanceError")).toString());
    ui.check(what + ": the interface stayed responsive", longest_stall < 250, QStringLiteral("longest stall %1 ms").arg(longest_stall));
    out << "enhance_seconds=" << (QDateTime::currentMSecsSinceEpoch() - started) / 1000.0 << "\n";
  };
  wait_ready(QStringLiteral("Light touch"));
  window->grabWindow().save(QFileInfo(report_path).absolutePath() + QStringLiteral("/enhance_inspector.png"));

  // Playback and export read the cleaned file in place of the clip's own sound.
  timeline::Project playable = timeline.playable_project(true);
  const timeline::Clip* played = timeline::find(playable, id);
  ui.check("the cleaned file is used", played && !played->sound_path.empty() && QFile::exists(QString::fromStdString(played->sound_path)));
  if (!played || played->sound_path.empty()) {
    out << "RESULT passed=" << ui.passed() << " failed=" << ui.failed() << "\n";
    QCoreApplication::exit(1);
    return;
  }
  const std::vector<float> wav = read_float_wav(QString::fromStdString(played->sound_path));
  const double gain = played->original_gain;
  ui.check("the original's matching gain is known", std::isfinite(gain) && gain > 0.01 && gain < 100, QString::number(gain));
  const auto source_offset = static_cast<size_t>(std::llround(played->source_in * kAudioSampleRate)) * kAudioChannels;

  const std::vector<float> full = mixed(timeline::audio_clips(playable), 8);
  ui.check("at full strength the mixer plays the cleaned file sample for sample",
           full.size() > 1000 && largest_difference(full, [&](size_t i) { return i + source_offset < wav.size() ? wav[i + source_offset] : 0.0f; }) < 1e-6);

  // The original as Vidz decodes it must line up with the cleaned file to the sample.
  timeline::Project plain = playable;
  for (timeline::Clip& clip : plain.clips) clip.effects.enhance.clear();
  const std::vector<float> original = mixed(timeline::audio_clips(plain), 8);
  const int lag = best_lag(original, full, 2 * kAudioSampleRate, kAudioSampleRate, 1200);
  ui.check("Vidz's decode of the original lines up with the cleaned file", lag == 0, QStringLiteral("lag %1 samples").arg(lag));

  // Strength blends the two, at matched loudness, as one sound.
  timeline.setSelectedProperty(QStringLiteral("enhanceStrength"), 0.5);
  const std::vector<float> half = mixed(timeline::audio_clips(timeline.playable_project(true)), 8);
  ui.check("strength 50% plays half of each",
           largest_difference(half, [&](size_t i) {
             const double clean = i + source_offset < wav.size() ? wav[i + source_offset] : 0.0;
             return std::clamp(0.5 * clean + 0.5 * gain * original[std::min(i, original.size() - 1)], -1.0, 1.0);
           }) < 1e-4);
  ui.check("strength needs no new cleaning", look().value(QStringLiteral("enhanceState")).toString() == QStringLiteral("ready"));

  // Hear original: the preview plays the original at the cleaned loudness; exports do not.
  ui.reveal(QStringLiteral("hearOriginal"));
  ui.click(ui.center(QStringLiteral("hearOriginal")));
  ui.check("the button turns Hear original on", timeline.hear_original());
  const std::vector<float> compare = mixed(timeline::audio_clips(timeline.playable_project(false)), 8);
  ui.check("Hear original plays the original at the cleaned loudness",
           largest_difference(compare, [&](size_t i) { return std::clamp(gain * original[std::min(i, original.size() - 1)], -1.0, 1.0); }) < 1e-4);
  ui.check("exports keep the cleaned sound while comparing",
           timeline::find(timeline.playable_project(true), id)->sound_path != timeline::find(timeline.playable_project(true), id)->path);
  ui.click(ui.center(QStringLiteral("hearOriginal")));
  ui.check("the button turns Hear original off", !timeline.hear_original());
  timeline.setSelectedProperty(QStringLiteral("enhanceStrength"), 1.0);

  // An adjustment makes a new cleaned sound; saving it as a preset reuses that sound.
  timeline.setSelectedProperty(QStringLiteral("enhanceClarity"), 3.0);
  ui.check("an adjustment shows the save row", look().value(QStringLiteral("enhanceAdjusted")).toBool());
  const QString adjusted_state = look().value(QStringLiteral("enhanceState")).toString();
  ui.check("an adjustment starts new cleaning", adjusted_state == QStringLiteral("processing") || adjusted_state == QStringLiteral("waiting"), adjusted_state);
  wait_ready(QStringLiteral("Light touch with clarity"));
  const QString preset_name = QStringLiteral("UI test preset");
  ui.reveal(QStringLiteral("soundPresetName"));
  ui.click(ui.center(QStringLiteral("soundPresetName")));
  for (const QChar letter : preset_name) QTest::keyClick(window, letter.toLatin1());
  ui.click(ui.center(QStringLiteral("saveSoundPreset")));
  QTest::qWait(200);
  const timeline::Clip* saved = timeline::find(timeline.project(), id);
  ui.check("saving switches the clip to the new preset", saved->effects.enhance == preset_name.toStdString() && saved->effects.enhance_clarity == 0);
  ui.check("the saved preset is listed", std::any_of(timeline.sound_preset_list().begin(), timeline.sound_preset_list().end(),
                                                     [&](const QVariant& item) { return item.toMap().value(QStringLiteral("name")).toString() == preset_name; }));
  ui.check("the saved preset's sound is ready at once", look().value(QStringLiteral("enhanceState")).toString() == QStringLiteral("ready"));
  ui.check("a built-in name cannot be reused", !timeline.saveSoundPreset(QStringLiteral("Podcaster")).isEmpty());

  // Undo walks back through the preset change and the adjustment.
  timeline.undo();
  const timeline::Clip* undone = timeline::find(timeline.project(), id);
  ui.check("undo brings back the adjusted preset", undone->effects.enhance == "Light touch" && undone->effects.enhance_clarity == 3);
  timeline.undo();
  ui.check("undo again removes the adjustment", timeline::find(timeline.project(), id)->effects.enhance_clarity == 0);
  timeline.redo();
  timeline.redo();

  // The settings are saved with the project and come back on opening it.
  const QString project_file = QFileInfo(report_path).absolutePath() + QStringLiteral("/enhance_test.vidz");
  timeline.setSelectedProperty(QStringLiteral("enhanceStrength"), 0.75);
  timeline.setSelectedProperty(QStringLiteral("enhanceNoise"), 0.4);
  ui.check("the project saves", timeline.saveAs(QUrl::fromLocalFile(project_file)));
  timeline.newProject();
  ui.check("the project opens", timeline.open(QUrl::fromLocalFile(project_file)));
  const timeline::Clip* reopened = timeline.project().clips.empty() ? nullptr : &timeline.project().clips.front();
  ui.check("Enhance voice settings come back", reopened && reopened->effects.enhance == preset_name.toStdString() &&
                                                  std::abs(reopened->effects.enhance_strength - 0.75) < 1e-9 &&
                                                  std::abs(reopened->effects.enhance_noise - 0.4) < 1e-9);
  QFile project(project_file);
  ui.check("the file is format version 13", project.open(QIODevice::ReadOnly) &&
                                                QJsonDocument::fromJson(project.readAll()).object().value(QStringLiteral("version")).toInt() == 13);
  project.close();

  // Off plays the clip's own sound again.
  if (reopened) timeline.select(reopened->id);
  QTest::qWait(200);
  ui.reveal(QStringLiteral("enhance_off"));
  ui.click(ui.center(QStringLiteral("enhance_off")));
  const timeline::Project off = timeline.playable_project(true);
  ui.check("Off plays the clip's own sound", !off.clips.empty() && timeline::audio_clips(off).front().path == off.clips.front().path);

  out << "RESULT passed=" << ui.passed() << " failed=" << ui.failed() << "\n";
  out.flush();
  file.close();
  QCoreApplication::exit(0);
}

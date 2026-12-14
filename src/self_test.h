#pragma once

#include <QString>

class MediaBinModel;
class Player;
class TimelineModel;

// Drives real playback in the running app and writes measurements to a file:
// seek accuracy and speed, playback smoothness, and picture-to-audio offset.
// The app exits when the run finishes.
void start_self_test(Player& player, const QString& clip_path, const QString& report_path);

// Stacks the first media file on several tracks, as a filled picture and inset ones,
// each with its own effects.
void build_layered_edit(TimelineModel& timeline, int layers);

// Builds three layers and measures whether they play in real time.
void start_layers_test(Player& player, MediaBinModel& media_bin, TimelineModel& timeline, const QString& report_path);

// Cuts the timeline's only clip into an out-of-order edit with a one second gap.
void build_test_edit(TimelineModel& timeline);

// Builds that edit, then checks every frame around each cut.
void start_timeline_test(Player& player, MediaBinModel& media_bin, TimelineModel& timeline, const QString& report_path);

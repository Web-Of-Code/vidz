#pragma once

#include <QString>

class MediaBinModel;
class Player;
class QQuickWindow;
class TimelineModel;

// Drives the real interface with mouse and keyboard events and reports each result.
// Afterwards it makes an unsaved edit and waits to be killed, to set up a crash test.
void run_ui_test(QQuickWindow* window, MediaBinModel& media_bin, TimelineModel& timeline, const QString& report_path);

// Clicks Remove background on the first file, waits for it to finish, and checks the
// mask comes back instantly the second time. Frames go to the report's directory.
void run_mask_flow_test(QQuickWindow* window, MediaBinModel& media_bin, TimelineModel& timeline, const QString& report_path);

// Drags a photo (the first file) to the timeline, then stretches it and scrolls.
void run_photo_test(QQuickWindow* window, MediaBinModel& media_bin, TimelineModel& timeline, const QString& report_path);

// With a clip the GPU can't decode as the first file and any other as the second, checks
// that it's prepared and shown automatically, and that a clip can be relinked.
void run_copy_test(QQuickWindow* window, MediaBinModel& media_bin, TimelineModel& timeline, Player& player, const QString& report_path);

// Reports whether a crash was detected, then restores the work and reports that.
void run_recovery_check(QQuickWindow* window, TimelineModel& timeline, const QString& report_path);

// Chooses an Enhance voice preset on the first file, waits for the cleaned sound, and
// checks what the mixer plays at full and half strength and with Hear original, then an
// adjustment, saving it as a preset, undo, and saving and opening the project.
void run_enhance_flow_test(QQuickWindow* window, MediaBinModel& media_bin, TimelineModel& timeline, const QString& report_path);

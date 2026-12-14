#pragma once

#include <QString>

class ExportController;
class MediaBinModel;
class Player;
class TimelineModel;

// Builds an edit, exports it in each format, and tests cancelling. Results go to
// report.txt in the output directory, for comparing against an independent render.
void start_export_test(Player& player, MediaBinModel& media_bin, TimelineModel& timeline, ExportController& exporter,
                       const QString& output_directory);

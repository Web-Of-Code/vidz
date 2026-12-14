#include <windows.h>
#include <dwmapi.h>

#include <QCommandLineParser>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QIcon>
#include <QImage>
#include <QMessageLogger>
#include <QQmlApplicationEngine>
#include <QQuickGraphicsDevice>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QTextStream>
#include <QTimer>

#include <exception>
#include <future>
#include <memory>

#include "crash_log.h"
#include "engine/gpu_device.h"
#include "export_controller.h"
#include "export_test.h"
#include "language_manager.h"
#include "media_bin_model.h"
#include "player.h"
#include "self_test.h"
#include "timeline_model.h"
#include "ui_test.h"
#include "video_preview.h"

namespace {

constexpr COLORREF kCaptionColor = RGB(0x0A, 0x0E, 0x1F);

// Matches the Windows title bar to the app's theme.
void style_title_bar(QQuickWindow* window) {
  const HWND handle = reinterpret_cast<HWND>(window->winId());
  const BOOL dark = TRUE;
  DwmSetWindowAttribute(handle, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
  DwmSetWindowAttribute(handle, DWMWA_CAPTION_COLOR, &kCaptionColor, sizeof(kCaptionColor));
}

// Time since Windows created this process, so library loading is included.
double milliseconds_since_process_start() {
  FILETIME created, exited, kernel, user, now;
  GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user);
  GetSystemTimeAsFileTime(&now);
  const auto ticks = [](FILETIME time) {
    return (static_cast<unsigned long long>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
  };
  return static_cast<double>(ticks(now) - ticks(created)) / 10000.0;
}

}  // namespace

int main(int argc, char* argv[]) {
  QString startup_stages;
  const auto mark_stage = [&startup_stages](const char* name) {
    startup_stages += QStringLiteral("%1=%2 ").arg(QLatin1String(name)).arg(milliseconds_since_process_start(), 0, 'f', 0);
  };
  mark_stage("main");
  install_crash_log();
  QQuickWindow::setGraphicsApi(QSGRendererInterface::Direct3D11);
  QQuickStyle::setStyle(QStringLiteral("Basic"));

  QGuiApplication app(argc, argv);
  QGuiApplication::setApplicationName(QStringLiteral("Vidz"));
  QGuiApplication::setWindowIcon(QIcon(QStringLiteral(":/qt/qml/Vidz/assets/vidz_icon.png")));

  // These options exist so that automated checks can drive the app.
  QCommandLineParser parser;
  QCommandLineOption screenshot_option(QStringLiteral("screenshot"), QStringLiteral("Save a screenshot, then exit."), QStringLiteral("png"));
  QCommandLineOption seek_option(QStringLiteral("seek"), QStringLiteral("Seek to this time before the screenshot."), QStringLiteral("seconds"));
  QCommandLineOption metrics_option(QStringLiteral("metrics"), QStringLiteral("Write startup time to a file, then exit."), QStringLiteral("txt"));
  QCommandLineOption self_test_option(QStringLiteral("self-test"), QStringLiteral("Measure playback of the first file, write a report, then exit."), QStringLiteral("txt"));
  parser.addOption(screenshot_option);
  parser.addOption(seek_option);
  parser.addOption(metrics_option);
  parser.addOption(self_test_option);
  QCommandLineOption timeline_test_option(QStringLiteral("timeline-test"), QStringLiteral("Check playback of an edit of the first file, write a report, then exit."), QStringLiteral("txt"));
  QCommandLineOption ui_test_option(QStringLiteral("ui-test"), QStringLiteral("Test the interface with mouse and keyboard events, write a report, then wait."), QStringLiteral("txt"));
  QCommandLineOption recovery_option(QStringLiteral("recovery-check"), QStringLiteral("Report on crash recovery, then exit."), QStringLiteral("txt"));
  QCommandLineOption export_test_option(QStringLiteral("export-test"), QStringLiteral("Export an edit of the first file in every format to a directory, then exit."), QStringLiteral("directory"));
  QCommandLineOption layers_test_option(QStringLiteral("layers-test"), QStringLiteral("Measure playback of three layers of the first file, write a report, then exit."), QStringLiteral("txt"));
  QCommandLineOption mask_flow_option(QStringLiteral("mask-flow-test"), QStringLiteral("Test the Remove background button on the first file, then exit."), QStringLiteral("txt"));
  QCommandLineOption enhance_flow_option(QStringLiteral("enhance-test"), QStringLiteral("Test Enhance voice on the first file, then exit."), QStringLiteral("txt"));
  QCommandLineOption photo_test_option(QStringLiteral("photo-test"), QStringLiteral("Test photo clips and scrolling with the first file, then exit."), QStringLiteral("txt"));
  QCommandLineOption copy_test_option(QStringLiteral("copy-test"), QStringLiteral("Test editing copies and relinking with the first two files, then exit."), QStringLiteral("txt"));
  parser.addOption(copy_test_option);
  parser.addOption(photo_test_option);
  parser.addOption(mask_flow_option);
  parser.addOption(enhance_flow_option);
  parser.addOption(layers_test_option);
  parser.addOption(export_test_option);
  parser.addOption(timeline_test_option);
  parser.addOption(ui_test_option);
  parser.addOption(recovery_option);
  parser.addPositionalArgument(QStringLiteral("files"), QStringLiteral("Media files to import."));
  parser.process(app);

  // Setting up the GPU is one of the slowest parts of starting, and it doesn't depend on
  // the interface, so the two run side by side.
  std::future<std::unique_ptr<GpuDevice>> gpu_setup = std::async(std::launch::async, [] { return std::make_unique<GpuDevice>(); });
  Player player;

  auto thumbnails = std::make_shared<ThumbnailStore>();
  MediaBinModel media_bin(thumbnails);
  TimelineModel timeline(media_bin);
  // Overlays kept in a folder show in the Media panel's second tab and drop onto the timeline.
  MediaBinModel overlay_library(thumbnails);
  timeline.setLibrary(&overlay_library);
  overlay_library.scanFolder(default_overlay_folder());
  ExportController exporter(timeline);
  mark_stage("models");

  QQmlApplicationEngine engine;
  LanguageManager languages(engine);
  languages.apply(LanguageManager::initial_language(), false);
  engine.addImageProvider(QStringLiteral("thumbs"), new ThumbnailProvider(thumbnails));
  engine.setInitialProperties({{QStringLiteral("mediaBin"), QVariant::fromValue(&media_bin)},
                               {QStringLiteral("overlayLibrary"), QVariant::fromValue(&overlay_library)},
                               {QStringLiteral("player"), QVariant::fromValue(&player)},
                               {QStringLiteral("timeline"), QVariant::fromValue(&timeline)},
                               {QStringLiteral("exporter"), QVariant::fromValue(&exporter)},
                               {QStringLiteral("languages"), QVariant::fromValue(&languages)}});
  QObject::connect(&engine, &QQmlApplicationEngine::objectCreationFailed, &app, [] { QCoreApplication::exit(1); }, Qt::QueuedConnection);
  engine.loadFromModule("Vidz", "Main");
  if (engine.rootObjects().isEmpty()) return 1;
  mark_stage("qml");

  std::unique_ptr<GpuDevice> gpu;
  try {
    gpu = gpu_setup.get();
  } catch (const std::exception& failure) {
    qCritical("Could not set up the GPU: %s", failure.what());
    return 1;
  }
  mark_stage("gpu");
  VideoPreview::set_gpu(gpu.get());
  player.set_gpu(gpu.get());

  auto* window = qobject_cast<QQuickWindow*>(engine.rootObjects().first());
  // Qt must be on the same GPU as the engine for the two to share textures.
  window->setGraphicsDevice(QQuickGraphicsDevice::fromAdapter(gpu->adapter_luid().LowPart, gpu->adapter_luid().HighPart));
  style_title_bar(window);
  window->show();

  player.set_editing_copies(&timeline.copies());

  // A project file opens as a project, as when double-clicked. Anything else is media.
  QStringList files;
  for (const QString& path : parser.positionalArguments()) {
    if (path.endsWith(QStringLiteral(".vidz"), Qt::CaseInsensitive)) {
      if (timeline.open_path(path)) QMetaObject::invokeMethod(window, "showTimeline");
    } else {
      files.append(path);
      media_bin.addPath(path);
    }
  }

  if (parser.isSet(metrics_option)) {
    const QString path = parser.value(metrics_option);
    QObject::connect(window, &QQuickWindow::frameSwapped, &app, [path, &startup_stages] {
      QFile file(path);
      if (file.open(QIODevice::WriteOnly | QIODevice::Text)) {
        QTextStream(&file) << "first_frame_ms=" << milliseconds_since_process_start() << " " << startup_stages << "\n";
      }
      QCoreApplication::exit(0);
    }, Qt::SingleShotConnection);
  } else if (parser.isSet(copy_test_option) && files.size() >= 2) {
    QTimer::singleShot(1000, &app, [window, &media_bin, &timeline, &player, report = parser.value(copy_test_option)] {
      run_copy_test(window, media_bin, timeline, player, report);
    });
  } else if (parser.isSet(self_test_option) && !files.isEmpty()) {
    // Optionally measures through an editing copy, to compare with the original.
    if (qEnvironmentVariableIsSet("VIDZ_TEST_USE_COPY")) {
      timeline.copies().request(QFileInfo(files.first()).absoluteFilePath());
    }
    auto* wait_for_copy = new QTimer(&app);
    QObject::connect(wait_for_copy, &QTimer::timeout, &app, [wait_for_copy, &timeline, &player, files, report = parser.value(self_test_option)] {
      if (timeline.copies().any_pending()) return;
      wait_for_copy->stop();
      start_self_test(player, QFileInfo(files.first()).absoluteFilePath(), report);
    });
    wait_for_copy->start(1000);
  } else if (parser.isSet(timeline_test_option) && !files.isEmpty()) {
    QTimer::singleShot(1000, &app, [&player, &media_bin, &timeline, report = parser.value(timeline_test_option)] {
      start_timeline_test(player, media_bin, timeline, report);
    });
  } else if (parser.isSet(photo_test_option) && !files.isEmpty()) {
    QTimer::singleShot(1000, &app, [window, &media_bin, &timeline, report = parser.value(photo_test_option)] {
      run_photo_test(window, media_bin, timeline, report);
    });
  } else if (parser.isSet(enhance_flow_option) && !files.isEmpty()) {
    QTimer::singleShot(1000, &app, [window, &media_bin, &timeline, report = parser.value(enhance_flow_option)] {
      run_enhance_flow_test(window, media_bin, timeline, report);
    });
  } else if (parser.isSet(mask_flow_option) && !files.isEmpty()) {
    QTimer::singleShot(1000, &app, [window, &media_bin, &timeline, report = parser.value(mask_flow_option)] {
      run_mask_flow_test(window, media_bin, timeline, report);
    });
  } else if (parser.isSet(layers_test_option) && !files.isEmpty()) {
    QTimer::singleShot(1000, &app, [&player, &media_bin, &timeline, report = parser.value(layers_test_option)] {
      start_layers_test(player, media_bin, timeline, report);
    });
  } else if (parser.isSet(export_test_option) && !files.isEmpty()) {
    QTimer::singleShot(1000, &app, [&player, &media_bin, &timeline, &exporter, directory = parser.value(export_test_option)] {
      start_export_test(player, media_bin, timeline, exporter, directory);
    });
  } else if (parser.isSet(ui_test_option)) {
    QTimer::singleShot(1000, &app, [window, &media_bin, &timeline, report = parser.value(ui_test_option)] {
      run_ui_test(window, media_bin, timeline, report);
    });
  } else if (parser.isSet(recovery_option)) {
    QTimer::singleShot(500, &app, [window, &timeline, report = parser.value(recovery_option)] {
      run_recovery_check(window, timeline, report);
    });
  } else if (parser.isSet(screenshot_option)) {
    const QString path = parser.value(screenshot_option);
    const double seek_seconds = parser.value(seek_option).toDouble();
    const bool should_seek = parser.isSet(seek_option);
    auto* poll = new QTimer(&app);
    QObject::connect(poll, &QTimer::timeout, &app, [poll, window, &media_bin, &player, path, seek_seconds, should_seek] {
      if (media_bin.busy()) return;
      if (media_bin.count() > 0 && !player.loaded()) return;
      poll->stop();
      if (should_seek) player.seek(seek_seconds);
      QTimer::singleShot(800, window, [window, path] {
        window->grabWindow().save(path);
        QCoreApplication::exit(0);
      });
    });
    poll->start(100);
  }

  const int result = app.exec();
  // The window draws through the player, so it has to go first.
  player.close();
  return result;
}

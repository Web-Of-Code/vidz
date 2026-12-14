cmake_minimum_required(VERSION 3.25)
project(Vidz LANGUAGES CXX RC)

# Keep the build machine's folder out of the exe: store only the .pdb file name.
if(MSVC)
  add_link_options(/PDBALTPATH:%_PDB%)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT FFMPEG_ROOT)
  file(GLOB FFMPEG_CANDIDATES
    "$ENV{LOCALAPPDATA}/Microsoft/WinGet/Packages/Gyan.FFmpeg.Shared_*/ffmpeg-*-shared")
  list(GET FFMPEG_CANDIDATES 0 FFMPEG_ROOT)
endif()
file(TO_CMAKE_PATH "${FFMPEG_ROOT}" FFMPEG_ROOT)
message(STATUS "FFmpeg: ${FFMPEG_ROOT}")
file(GLOB FFMPEG_DLLS "${FFMPEG_ROOT}/bin/*.dll")

# Phase 0 performance probe, kept for regression benchmarks.
add_executable(vidz_probe src/probe_main.cpp)
target_include_directories(vidz_probe PRIVATE "${FFMPEG_ROOT}/include")
target_link_directories(vidz_probe PRIVATE "${FFMPEG_ROOT}/lib")
target_link_libraries(vidz_probe PRIVATE
  avformat avcodec avutil d3d11 dxgi d3dcompiler winmm avrt)
target_compile_definitions(vidz_probe PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(vidz_probe PRIVATE /W4 /utf-8)
add_custom_command(TARGET vidz_probe POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different ${FFMPEG_DLLS} $<TARGET_FILE_DIR:vidz_probe>)

# Tests for the edit logic, which needs no GPU or window.
add_executable(timeline_tests tests/timeline_tests.cpp src/timeline/project.cpp src/timeline/project.h
  src/engine/beat_detect.cpp src/engine/beat_detect.h src/engine/loudness.cpp src/engine/loudness.h
  src/engine/time_stretch.cpp src/engine/time_stretch.h)
target_include_directories(timeline_tests PRIVATE src)
target_compile_options(timeline_tests PRIVATE /W4 /utf-8)
enable_testing()
add_test(NAME timeline_tests COMMAND timeline_tests)

# The matting model's runtime and its files, which are downloaded into third_party.
set(ORT_ROOT "${CMAKE_SOURCE_DIR}/third_party/ort_pkg/ort")
set(DIRECTML_ROOT "${CMAKE_SOURCE_DIR}/third_party/ort_pkg/directml")
set(MATTING_RUNTIME_FILES
  "${ORT_ROOT}/runtimes/win-x64/native/onnxruntime.dll"
  "${DIRECTML_ROOT}/bin/x64-win/DirectML.dll")

add_executable(mask_tool tests/mask_tool.cpp src/engine/frame_reader.h src/engine/mask_generator.cpp src/engine/mask_generator.h)
target_include_directories(mask_tool PRIVATE src "${FFMPEG_ROOT}/include" "${ORT_ROOT}/build/native/include")
target_link_directories(mask_tool PRIVATE "${FFMPEG_ROOT}/lib")
target_link_libraries(mask_tool PRIVATE avformat avcodec avutil swscale dxgi
  "${ORT_ROOT}/runtimes/win-x64/native/onnxruntime.lib")
target_compile_definitions(mask_tool PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(mask_tool PRIVATE /W3 /utf-8)
add_custom_command(TARGET mask_tool POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different ${FFMPEG_DLLS} ${MATTING_RUNTIME_FILES} $<TARGET_FILE_DIR:mask_tool>
  COMMAND ${CMAKE_COMMAND} -E make_directory $<TARGET_FILE_DIR:mask_tool>/models
  COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_SOURCE_DIR}/third_party/models/rvm_mobilenetv3_fp32.onnx" $<TARGET_FILE_DIR:mask_tool>/models)

# The Vidz application.
find_package(Qt6 6.8 REQUIRED COMPONENTS Quick QuickControls2 Test LinguistTools)
qt_standard_project_setup(REQUIRES 6.8 I18N_SOURCE_LANGUAGE en I18N_TRANSLATED_LANGUAGES fr es)

qt_add_executable(vidz WIN32
  src/caption_generator.cpp
  src/caption_generator.h
  src/crash_log.cpp
  src/crash_log.h
  src/language_manager.cpp
  src/language_manager.h
  src/main.cpp
  src/mask_manager.cpp
  src/mask_manager.h
  src/engine/frame_reader.h
  src/engine/mask_generator.cpp
  src/engine/mask_generator.h
  src/engine/proxy_generator.cpp
  src/engine/proxy_generator.h
  src/engine/audio_output.cpp
  src/engine/audio_output.h
  src/engine/audio_sequence.cpp
  src/engine/audio_sequence.h
  src/engine/beat_detect.cpp
  src/engine/beat_detect.h
  src/engine/exporter.cpp
  src/engine/exporter.h
  src/engine/loudness.cpp
  src/engine/loudness.h
  src/engine/time_stretch.cpp
  src/engine/time_stretch.h
  src/export_controller.cpp
  src/export_controller.h
  src/export_test.cpp
  src/export_test.h
  src/engine/clip_decoder.cpp
  src/engine/clip_decoder.h
  src/engine/compositor.cpp
  src/engine/compositor.h
  src/engine/gpu_device.cpp
  src/engine/gpu_device.h
  src/media_bin_model.cpp
  src/media_bin_model.h
  src/media_probe.cpp
  src/media_probe.h
  src/player.cpp
  src/player.h
  src/self_test.cpp
  src/sound_enhancer.cpp
  src/sound_enhancer.h
  src/self_test.h
  src/timeline/project.cpp
  src/timeline/project.h
  src/timeline_model.cpp
  src/timeline_model.h
  src/ui_test.cpp
  src/ui_test.h
  src/video_preview.cpp
  src/video_preview.h
  assets/vidz.rc)

set_source_files_properties(qml/Theme.qml PROPERTIES QT_QML_SINGLETON_TYPE TRUE)

qt_add_qml_module(vidz
  URI Vidz
  VERSION 1.0
  QML_FILES
    qml/Main.qml
    qml/Theme.qml
    qml/ChoiceDialog.qml
    qml/ExportDialog.qml
    qml/ShortcutsDialog.qml
    qml/IconButton.qml
    qml/PanelHeader.qml
    qml/MediaBinPanel.qml
    qml/PreviewPanel.qml
    qml/InspectorPanel.qml
    qml/TimelinePanel.qml
    qml/TranscriptPanel.qml
  RESOURCES
    assets/vidz_icon.png)

# Strings are translated with Qt Linguist. Run the update_translations target after changing any text.
qt_add_translations(vidz TS_FILE_DIR "${CMAKE_SOURCE_DIR}/i18n")

target_include_directories(vidz PRIVATE src "${FFMPEG_ROOT}/include" "${ORT_ROOT}/build/native/include")
target_link_directories(vidz PRIVATE "${FFMPEG_ROOT}/lib")
target_link_libraries(vidz PRIVATE
  Qt6::Quick Qt6::QuickControls2 Qt6::Test avformat avcodec avutil swscale swresample
  d3d11 dxgi d3dcompiler dwmapi avrt ole32 dbghelp
  "${ORT_ROOT}/runtimes/win-x64/native/onnxruntime.lib")
target_compile_definitions(vidz PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN
  $<$<CONFIG:Debug>:VIDZ_FFMPEG_BIN_DIR=\"${FFMPEG_ROOT}/bin\">)  # dev builds only: keeps this PC's FFmpeg folder out of release exes
# Debug symbols stay on in Release so that crash logs name the failing code.
target_compile_options(vidz PRIVATE /W4 /utf-8 /Zi)
# The AI runtime is large, so it only loads when background removal actually runs.
target_link_options(vidz PRIVATE /DEBUG /OPT:REF /OPT:ICF /DELAYLOAD:onnxruntime.dll)
target_link_libraries(vidz PRIVATE delayimp)

get_target_property(QT_QMAKE_PATH Qt6::qmake IMPORTED_LOCATION)
get_filename_component(QT_BIN_DIR "${QT_QMAKE_PATH}" DIRECTORY)
add_custom_command(TARGET vidz POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different ${FFMPEG_DLLS} ${MATTING_RUNTIME_FILES} $<TARGET_FILE_DIR:vidz>
  COMMAND ${CMAKE_COMMAND} -E make_directory $<TARGET_FILE_DIR:vidz>/models
  COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_SOURCE_DIR}/third_party/models/rvm_mobilenetv3_fp32.onnx" $<TARGET_FILE_DIR:vidz>/models
  COMMAND ${CMAKE_COMMAND} -E make_directory $<TARGET_FILE_DIR:vidz>/scripts
  COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_SOURCE_DIR}/scripts/transcribe_words.py" "${CMAKE_SOURCE_DIR}/scripts/enhance_audio.py" $<TARGET_FILE_DIR:vidz>/scripts
  COMMAND "${QT_BIN_DIR}/windeployqt.exe" --release --no-translations --no-opengl-sw
          --no-system-d3d-compiler --qmldir "${CMAKE_SOURCE_DIR}/qml" $<TARGET_FILE:vidz>)

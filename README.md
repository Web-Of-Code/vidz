# Vidz

A timeline video editor with captions, effects, transitions and blend modes.

**Download:** [latest release](https://github.com/Web-Of-Code/vidz/releases/latest) · **Platform:** Windows · **Licence:** GPL-3.0 · **More apps:** [Web of Code](https://github.com/Web-Of-Code)

> The Windows builds are not code-signed yet. If SmartScreen warns, choose **More info**, then **Run anyway**.

## Built with

C++ 17, Qt 6, CMake.

## Build from source

1. Install Qt 6 (MSVC 2022 64-bit), CMake and Visual Studio 2022.
2. Put ONNX Runtime with DirectML (NuGet packages `Microsoft.ML.OnnxRuntime.DirectML` and `Microsoft.AI.DirectML`) in `third_party\ort_pkg\ort` and `third_party\ort_pkg\directml`, and the Robust Video Matting model `rvm_mobilenetv3_fp32.onnx` in `third_party\models`.
3. Run `scripts\build.cmd`, or configure with CMake and build the `vidz` target.
4. Installer: compile `installer\vidz.iss` with Inno Setup 6.

## Notes

- Captions and Enhance voice need a separate WhisperX Python environment (not included). Point Vidz at it in Settings; the default is `C:\whisperx_env`.
- Screenshots in promos use *Tears of Steel* (© Blender Foundation, CC BY 3.0).
- Third-party projects and their licences: `THIRD-PARTY-NOTICES.md`.

## Licence

GPL-3.0. Free, as-is, no warranty.

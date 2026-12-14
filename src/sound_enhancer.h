#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QString>

#include <atomic>
#include <functional>
#include <string>

// Enhance voice: runs scripts/enhance_audio.py with the WhisperX environment's Python to
// make a cleaned copy of a file's sound, lined up sample for sample with the original.
// Presets are the script's {name, music_safe, blocks}; Vidz adds three adjustments on top.
namespace sound {

// Noise removal as a 0-1 amount and the denoise block's attenuation limit in dB. 1 is
// unlimited (stored as 0 dB, as DeepFilterNet takes it); 0 is no denoise block at all.
double noise_from_atten(double atten_db);
double atten_from_noise(double noise);

// The noise removal amount a preset has of its own: 0 if it has no denoise block.
double preset_noise(const QJsonObject& preset);

// The preset to run: base with noise removal set (noise below 0 keeps the preset's own),
// and warmth (a low shelf at 150 Hz) and clarity (a peak at 3.5 kHz) inserted before the
// first compressor, so compression evens out what they add. Zero dB inserts nothing.
QJsonObject adjusted_preset(const QJsonObject& base, double noise, double clarity_db, double warmth_db);

// A short name for what a preset does, the same for presets that differ only in name, so
// results are shared and an edited preset gets a new one.
QString preset_hash(const QJsonObject& preset);

// Where the cleaned sound's levels are kept, beside the cleaned file.
QString levels_file(const QString& sound_file);
// The gain that brings the original sound to the cleaned sound's loudness, from the
// levels file. 1 if unknown.
double original_gain(const QString& sound_file);

// Makes the cleaned sound for one media file with the preset kept at preset_file, as a
// DerivedMediaStore job. Returns false if cancelled and throws on failure.
bool run(const std::string& media, const std::string& output, const QString& preset_file,
         const std::atomic<bool>& cancelled, const std::function<void(double)>& on_progress);

// The built-in presets and the user's saved ones, as the script lists them, or throws.
QJsonArray list_presets(const QString& user_directory);

// Saves a user preset as <name>.json. Returns an error message, or an empty string.
QString save_preset(const QString& user_directory, const QString& name, const QJsonObject& preset);

}  // namespace sound

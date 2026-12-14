"""Makes a cleaned-up copy of a media file's sound, as an audio engineer would.

Run by Vidz as an external process, using the WhisperX environment's python.exe:
  python enhance_audio.py <media file> <output wav> <preset> [--strength 0..1] [--presets-dir DIR]
  python enhance_audio.py --list-presets [--presets-dir DIR]

<preset> is a built-in preset name ("Podcaster"), a user preset name found in --presets-dir,
or a path to a preset .json file.

The output is a 48 kHz stereo 32-bit float WAV. Sample 0 is the moment Vidz calls 0 s in the
media file (the video stream's start time, as audio_sequence.cpp counts it), and the WAV covers
the whole of the file's sound, so it can replace the file's sound sample for sample. Every step
adds no delay: filters and compressors run forward without look-ahead, DeepFilterNet pads for
its own delay, Demucs keeps its stems aligned, and the limiter's look-ahead is applied offline
to the same samples it measured.

Progress is reported on stdout as lines that start with PROGRESS (0 to 1) or STATUS (text).
The last line is RESULT followed by JSON: preset, strength, loudness before and after (LUFS),
peak after (dBFS), length in samples.

Models must already be on disk unless VIDZ_ALLOW_DOWNLOAD is set (one-time setup).
"""
import argparse
import json
import os
import subprocess
import sys
import types
from pathlib import Path

import numpy as np

RATE = 48000
CHANNELS = 2
TARGET_LUFS = -16.0
CEILING_DB = -1.0

# --- presets ------------------------------------------------------------------
# A preset is {"name": str, "music_safe": bool, "blocks": [...]}. Block types are those of
# RecordME's chains (highpass, lowpass, lowshelf, highshelf, peak, compressor, deess,
# saturation, gain) plus:
#   denoise  {"atten_db": max noise reduction in dB (0 = unlimited), "post_filter": bool}
#   level    {"target_db": speech RMS, "max_gain_db": most boost or cut, "window_s": smoothing}
# "music_safe" splits voice from music with Demucs, runs the blocks on the voice only and
# adds the music back unchanged. Loudness (-16 LUFS) and the -1 dBFS ceiling are applied to
# every preset at the end, so presets are compared at equal loudness.

BUILT_IN = [
    {"name": "Podcaster", "music_safe": False, "blocks": [
        {"type": "denoise", "atten_db": 0, "post_filter": True},
        {"type": "highpass", "freq": 80},
        {"type": "lowshelf", "freq": 140, "gain_db": 2.0, "q": 0.7},
        {"type": "peak", "freq": 320, "gain_db": -3.0, "q": 1.0},
        {"type": "peak", "freq": 4000, "gain_db": 3.0, "q": 0.9},
        {"type": "highshelf", "freq": 11000, "gain_db": 1.5, "q": 0.7},
        {"type": "compressor", "threshold_db": -22, "ratio": 3.0, "attack_ms": 10, "release_ms": 120,
         "makeup_db": 4.0},
        {"type": "compressor", "threshold_db": -12, "ratio": 6.0, "attack_ms": 2, "release_ms": 60,
         "makeup_db": 0.0},
        {"type": "deess", "freq": 6500, "threshold_db": -30, "ratio": 5.0},
    ]},
    {"name": "YouTuber", "music_safe": False, "blocks": [
        {"type": "denoise", "atten_db": 40, "post_filter": False},
        {"type": "highpass", "freq": 90},
        {"type": "peak", "freq": 260, "gain_db": -3.0, "q": 1.0},
        {"type": "peak", "freq": 3500, "gain_db": 2.5, "q": 0.9},
        {"type": "highshelf", "freq": 10000, "gain_db": 2.0, "q": 0.7},
        {"type": "compressor", "threshold_db": -20, "ratio": 3.0, "attack_ms": 8, "release_ms": 120,
         "makeup_db": 3.0},
        {"type": "deess", "freq": 6500, "threshold_db": -28, "ratio": 4.0},
    ]},
    {"name": "Outdoor vlog", "music_safe": False, "blocks": [
        {"type": "denoise", "atten_db": 0, "post_filter": True},
        {"type": "highpass", "freq": 120},
        {"type": "peak", "freq": 300, "gain_db": -2.0, "q": 1.0},
        {"type": "peak", "freq": 3000, "gain_db": 3.0, "q": 0.9},
        {"type": "compressor", "threshold_db": -20, "ratio": 2.5, "attack_ms": 15, "release_ms": 200,
         "makeup_db": 3.0},
        {"type": "deess", "freq": 6500, "threshold_db": -28, "ratio": 4.0},
    ]},
    {"name": "Interview", "music_safe": False, "blocks": [
        {"type": "denoise", "atten_db": 40, "post_filter": False},
        {"type": "highpass", "freq": 80},
        {"type": "level", "target_db": -20, "max_gain_db": 12, "window_s": 0.4},
        {"type": "peak", "freq": 300, "gain_db": -2.0, "q": 1.0},
        {"type": "peak", "freq": 3500, "gain_db": 2.0, "q": 0.9},
        {"type": "compressor", "threshold_db": -18, "ratio": 2.5, "attack_ms": 10, "release_ms": 150,
         "makeup_db": 2.0},
        {"type": "deess", "freq": 6500, "threshold_db": -30, "ratio": 3.0},
    ]},
    {"name": "Music-safe", "music_safe": True, "blocks": [
        {"type": "denoise", "atten_db": 30, "post_filter": False},
        {"type": "highpass", "freq": 80},
        {"type": "peak", "freq": 3500, "gain_db": 2.0, "q": 0.9},
        {"type": "compressor", "threshold_db": -20, "ratio": 2.5, "attack_ms": 10, "release_ms": 150,
         "makeup_db": 2.0},
        {"type": "deess", "freq": 6500, "threshold_db": -28, "ratio": 4.0},
    ]},
    {"name": "Rap vocal", "music_safe": False, "blocks": [
        {"type": "denoise", "atten_db": 30, "post_filter": False},
        {"type": "highpass", "freq": 90},
        {"type": "peak", "freq": 280, "gain_db": -2.0, "q": 1.0},
        {"type": "peak", "freq": 3200, "gain_db": 2.0, "q": 0.8},
        {"type": "highshelf", "freq": 10000, "gain_db": 2.5, "q": 0.7},
        {"type": "compressor", "threshold_db": -18, "ratio": 3.0, "attack_ms": 8, "release_ms": 120,
         "makeup_db": 3.0},
        {"type": "compressor", "threshold_db": -10, "ratio": 6.0, "attack_ms": 2, "release_ms": 60,
         "makeup_db": 0.0},
        {"type": "deess", "freq": 6500, "threshold_db": -28, "ratio": 4.0},
        {"type": "saturation", "drive_db": 3.0},
    ]},
    {"name": "Phone / old recording", "music_safe": False, "blocks": [
        {"type": "denoise", "atten_db": 0, "post_filter": True},
        {"type": "highpass", "freq": 70},
        {"type": "lowshelf", "freq": 180, "gain_db": 4.0, "q": 0.7},
        {"type": "peak", "freq": 1000, "gain_db": -2.0, "q": 0.7},
        {"type": "peak", "freq": 3000, "gain_db": 2.0, "q": 0.9},
        {"type": "lowpass", "freq": 10000},
        {"type": "compressor", "threshold_db": -22, "ratio": 3.0, "attack_ms": 10, "release_ms": 150,
         "makeup_db": 3.0},
    ]},
    {"name": "Light touch", "music_safe": False, "blocks": [
        {"type": "denoise", "atten_db": 15, "post_filter": False},
        {"type": "highpass", "freq": 70},
        {"type": "compressor", "threshold_db": -24, "ratio": 1.8, "attack_ms": 20, "release_ms": 200,
         "makeup_db": 2.0},
    ]},
]

BLOCK_TYPES = {"denoise", "level", "highpass", "lowpass", "lowshelf", "highshelf", "peak",
               "compressor", "deess", "saturation", "gain"}


def say(kind, value):
    print(f"{kind} {value}", flush=True)


def list_presets(presets_dir):
    presets = [dict(p, built_in=True) for p in BUILT_IN]
    if presets_dir and Path(presets_dir).is_dir():
        for path in sorted(Path(presets_dir).glob("*.json")):
            try:
                presets.append(dict(read_preset_file(path), built_in=False))
            except (ValueError, OSError, json.JSONDecodeError):
                continue
    return presets


def read_preset_file(path):
    preset = json.loads(Path(path).read_text(encoding="utf-8"))
    blocks = preset.get("blocks")
    if not isinstance(blocks, list) or not all(isinstance(b, dict) and b.get("type") in BLOCK_TYPES
                                               for b in blocks):
        raise ValueError(f"{path} is not a valid preset")
    return {"name": str(preset.get("name") or Path(path).stem), "music_safe": bool(preset.get("music_safe")),
            "blocks": blocks}


def find_preset(name, presets_dir):
    if name.lower().endswith(".json") and Path(name).is_file():
        return read_preset_file(name)
    # A user preset with a built-in's name replaces the built-in.
    for preset in reversed(list_presets(presets_dir)):
        if preset["name"].lower() == name.lower():
            return preset
    raise SystemExit(f"Unknown preset: {name}")


# --- reading the media file ---------------------------------------------------

def probe_start(media, selector):
    out = subprocess.run(["ffprobe", "-v", "error", "-select_streams", selector, "-show_entries",
                          "stream=start_time", "-of", "csv=p=0", media],
                         capture_output=True, text=True).stdout.split()
    try:
        return float(out[0])
    except (IndexError, ValueError):
        return None


def read_sound(media):
    """The first audio stream as (2, n) float32 at 48 kHz, sample 0 at Vidz's 0 s."""
    # Mono is copied to both channels at full level, as Vidz's own decoder does, so the
    # loudness measured here matches what Vidz plays.
    channels = subprocess.run(["ffprobe", "-v", "error", "-select_streams", "a:0", "-show_entries",
                               "stream=channels", "-of", "csv=p=0", media], capture_output=True, text=True).stdout.split()
    filters = "aresample=async=1" + (",pan=stereo|c0=c0|c1=c0" if channels[:1] == ["1"] else "")
    command = ["ffmpeg", "-v", "error", "-nostdin", "-i", media, "-map", "0:a:0", "-vn",
               "-af", filters, "-ac", str(CHANNELS), "-ar", str(RATE),
               "-f", "f32le", "-"]
    result = subprocess.run(command, capture_output=True)
    if result.returncode != 0 or not result.stdout:
        raise SystemExit("Could not read sound: " + result.stderr.decode(errors="replace").strip())
    audio = np.frombuffer(result.stdout, dtype=np.float32).reshape(-1, CHANNELS).T.copy()
    # Vidz counts from the video stream's start when there is one, else the audio stream's.
    audio_start = probe_start(media, "a:0") or 0.0
    video_start = probe_start(media, "v:0")
    offset = round(((audio_start - video_start) if video_start is not None else 0.0) * RATE)
    if offset > 0:
        audio = np.concatenate([np.zeros((CHANNELS, offset), np.float32), audio], axis=1)
    elif offset < 0:
        audio = audio[:, -offset:]
    return audio


def write_wav(path, audio):
    """32-bit float WAV (format 3), so nothing clips on the way to Vidz."""
    import struct
    data = np.ascontiguousarray(audio.T, dtype="<f4").tobytes()
    header = b"RIFF" + struct.pack("<I", 36 + len(data)) + b"WAVE"
    header += b"fmt " + struct.pack("<IHHIIHH", 16, 3, CHANNELS, RATE, RATE * CHANNELS * 4, CHANNELS * 4, 32)
    header += b"data" + struct.pack("<I", len(data))
    tmp = Path(str(path) + ".part")
    with open(tmp, "wb") as f:
        f.write(header)
        f.write(data)
    os.replace(tmp, path)


# --- loudness (ITU-R BS.1770-4, 48 kHz) ---------------------------------------

def loudness(audio):
    from scipy.signal import lfilter
    shelf_b, shelf_a = [1.53512485958697, -2.69169618940638, 1.19839281085285], [1.0, -1.69065929318241, 0.73248077421585]
    high_b, high_a = [1.0, -2.0, 1.0], [1.0, -1.99004745483398, 0.99007225036621]
    weighted = lfilter(high_b, high_a, lfilter(shelf_b, shelf_a, audio, axis=-1), axis=-1)
    block, step = int(0.4 * RATE), int(0.1 * RATE)
    if weighted.shape[1] < block:
        return float("-inf")
    squares = np.cumsum(np.concatenate([np.zeros((weighted.shape[0], 1)), weighted ** 2], axis=1), axis=1)
    starts = np.arange(0, weighted.shape[1] - block + 1, step)
    power = ((squares[:, starts + block] - squares[:, starts]) / block).sum(axis=0)
    with np.errstate(divide="ignore"):
        levels = -0.691 + 10 * np.log10(power)
    gated = power[levels > -70]
    if gated.size == 0:
        return float("-inf")
    relative = -0.691 + 10 * np.log10(gated.mean()) - 10
    gated = power[levels > max(-70, relative)]
    return float(-0.691 + 10 * np.log10(gated.mean()))


def limit(audio, ceiling_db=CEILING_DB, lookahead_ms=5.0, release_ms=80.0):
    """Peak limiter with look-ahead, applied offline to the samples it measured (no delay).

    Peaks are measured on a 4x oversampled copy, so the true peak stays near the ceiling."""
    from scipy.ndimage import minimum_filter1d, uniform_filter1d
    from scipy.signal import resample_poly
    ceiling = 10 ** (ceiling_db / 20)
    n = audio.shape[1]
    hop = 48  # gain is worked out per millisecond, then interpolated per sample
    peaks = np.abs(resample_poly(audio, 4, 1, axis=-1)).max(axis=0)[: n * 4]
    peaks = np.pad(peaks, (0, (-len(peaks)) % (hop * 4))).reshape(-1, hop * 4).max(axis=1)
    need = np.minimum(1.0, ceiling / np.maximum(peaks, 1e-12))
    if need.min() >= 1.0:
        return audio
    ahead = max(1, int(round(lookahead_ms)))
    held = minimum_filter1d(need, size=2 * ahead + 1, mode="nearest")
    release = np.exp(-1.0 / max(release_ms, 1.0))
    smooth = np.empty_like(held)
    level = 1.0
    for i, target in enumerate(held):
        level = target if target < level else target + (level - target) * release
        smooth[i] = level
    smooth = np.minimum(uniform_filter1d(smooth, size=ahead, mode="nearest"), held)
    gain = np.interp(np.arange(n), np.arange(len(smooth)) * hop + hop / 2, smooth)
    return np.clip(audio * gain.astype(np.float32), -ceiling, ceiling)


# --- processing blocks --------------------------------------------------------

def models_allowed():
    return bool(os.environ.get("VIDZ_ALLOW_DOWNLOAD"))


def deepfilter():
    """DeepFilterNet3, loaded once. DeepFilterNet 0.5.6 imports a module that newer torchaudio
    no longer has; it is only used for type hints, so a stand-in is provided."""
    if "_df" in deepfilter.__dict__:
        return deepfilter._df
    if "torchaudio.backend.common" not in sys.modules:
        backend = types.ModuleType("torchaudio.backend")
        common = types.ModuleType("torchaudio.backend.common")
        common.AudioMetaData = object
        backend.common = common
        sys.modules["torchaudio.backend"] = backend
        sys.modules["torchaudio.backend.common"] = common
    from df.utils import get_cache_dir
    model_dir = Path(get_cache_dir()) / "DeepFilterNet3"
    if not model_dir.is_dir() and not models_allowed():
        raise SystemExit(f"DeepFilterNet3 is not on disk ({model_dir}). Run once with VIDZ_ALLOW_DOWNLOAD=1.")
    from df.enhance import init_df
    model, state, _ = init_df(post_filter=False, log_level="ERROR", log_file=None)
    deepfilter._df = (model, state)
    return deepfilter._df


def denoise(audio, atten_db, post_filter, progress):
    import torch
    model, state = deepfilter()  # first, so the torchaudio stand-in is in place before df loads
    from df.enhance import enhance
    model.run_df = True
    if hasattr(model, "post_filter"):
        model.post_filter = bool(post_filter)
    # Long files go through in pieces with a crossfaded overlap, so GPU memory stays small.
    piece, overlap = 30 * RATE, RATE
    n = audio.shape[1]
    out = np.zeros_like(audio)
    weight = np.zeros(n, np.float32)
    fade = np.linspace(0, 1, overlap, dtype=np.float32)
    start = 0
    with torch.no_grad():
        while start < n:
            end = min(n, start + piece)
            chunk = torch.from_numpy(np.ascontiguousarray(audio[:, start:end]))
            cleaned = enhance(model, state, chunk, pad=True, atten_lim_db=atten_db or None).cpu().numpy()
            w = np.ones(end - start, np.float32)
            if start > 0:
                w[:overlap] = fade[: min(overlap, end - start)]
            if end < n:
                w[-overlap:] = np.minimum(w[-overlap:], fade[::-1])
            out[:, start:end] += cleaned[:, : end - start] * w
            weight[start:end] += w
            progress(end / n)
            if end == n:
                break
            start = end - overlap
    return out / np.maximum(weight, 1e-6)


def level(audio, target_db=-20.0, max_gain_db=12.0, window_s=0.4):
    """Slow speech leveller: brings each moment's RMS toward target_db, within max_gain_db.
    Quiet gaps (more than 30 dB under target) are left alone, so room noise is not pulled up."""
    from scipy.ndimage import uniform_filter1d
    hop = 480
    n = audio.shape[1]
    power = np.pad((audio ** 2).mean(axis=0), (0, (-n) % hop)).reshape(-1, hop).mean(axis=1)
    rms_db = 10 * np.log10(uniform_filter1d(power, size=max(1, int(window_s * RATE / hop))) + 1e-12)
    gain_db = np.clip(target_db - rms_db, -max_gain_db, max_gain_db)
    gain_db[rms_db < target_db - 30] = 0.0
    gain_db = uniform_filter1d(gain_db, size=max(1, int(0.2 * RATE / hop)))
    gain = 10 ** (np.interp(np.arange(n), np.arange(len(gain_db)) * hop + hop / 2, gain_db) / 20)
    return audio * gain.astype(np.float32)


def deess(audio, freq=6500, threshold_db=-28, ratio=4.0, width=0.5):
    """Split-band de-esser from RecordME (recordme/chains.py): reduces only the sibilant band."""
    from scipy.signal import butter, sosfilt
    nyq = RATE / 2
    lo, hi = freq * (1 - width), min(freq * (1 + width), nyq * 0.95)
    band = sosfilt(butter(2, [lo / nyq, hi / nyq], btype="band", output="sos"), audio, axis=-1)
    env = np.maximum(sosfilt(butter(1, 60 / nyq, output="sos"), np.abs(band), axis=-1) * 1.57, 1e-9)
    over = np.maximum(20 * np.log10(env) - threshold_db, 0.0)
    gain = 10 ** (-(over * (1 - 1 / max(ratio, 1.0))) / 20)
    return (audio - band + band * gain).astype(np.float32)


def pedal(block):
    import pedalboard as pb
    t = block["type"]
    if t == "highpass":
        return [pb.HighpassFilter(block["freq"])]
    if t == "lowpass":
        return [pb.LowpassFilter(block["freq"])]
    if t == "lowshelf":
        return [pb.LowShelfFilter(block["freq"], block["gain_db"], block.get("q", 0.7))]
    if t == "highshelf":
        return [pb.HighShelfFilter(block["freq"], block["gain_db"], block.get("q", 0.7))]
    if t == "peak":
        return [pb.PeakFilter(block["freq"], block["gain_db"], block.get("q", 1.0))]
    if t == "compressor":
        return [pb.Compressor(block["threshold_db"], max(block["ratio"], 1.0), max(block["attack_ms"], 0.1),
                              max(block["release_ms"], 5.0)), pb.Gain(block.get("makeup_db", 0.0))]
    if t == "saturation":
        drive = block.get("drive_db", 3.0)
        return [pb.Distortion(drive), pb.Gain(-drive * 0.7)]
    if t == "gain":
        return [pb.Gain(block["gain_db"])]
    raise SystemExit(f"Unknown block type: {t}")


INPUT_LUFS = -20.0  # gain staging: the level the preset thresholds are set for


def run_blocks(blocks, audio, progress):
    import pedalboard as pb
    pending = []

    def stage_gain(x):
        # Input gain, so compressor and de-esser thresholds act the same way on a quiet phone
        # recording and a hot podcast mic (within 24 dB either way). Done again after noise
        # removal, which can take most of a noisy recording's level away.
        current = loudness(x)
        if np.isfinite(current):
            x = x * np.float32(10 ** (np.clip(INPUT_LUFS - current, -24, 24) / 20))
        return x

    audio = stage_gain(audio)

    def flush(x):
        if pending:
            x = pb.Pedalboard(list(pending))(np.ascontiguousarray(x, dtype=np.float32), RATE)
            pending.clear()
        return x

    for block in blocks:
        t = block["type"]
        if t == "denoise":
            audio = flush(audio)
            say("STATUS", "Removing noise")
            audio = stage_gain(denoise(audio, float(block.get("atten_db", 0)), bool(block.get("post_filter")),
                                       progress))
        elif t == "level":
            audio = level(flush(audio), block.get("target_db", -20), block.get("max_gain_db", 12),
                          block.get("window_s", 0.4))
        elif t == "deess":
            audio = deess(flush(audio), block.get("freq", 6500), block.get("threshold_db", -28),
                          block.get("ratio", 4.0), block.get("width", 0.5))
        else:
            pending.extend(pedal(block))
    return np.nan_to_num(flush(audio)).astype(np.float32)


def split_voice(audio, progress):
    """(voice, music) with Demucs htdemucs; the two add back up to the input."""
    import torch
    from demucs.apply import apply_model
    from demucs.pretrained import get_model
    # This Demucs loads from the Hugging Face cache; HF_HUB_OFFLINE (set in main) stops downloads.
    try:
        model = get_model("htdemucs")
    except Exception as error:  # noqa: BLE001 - any failure here means the model is missing
        raise SystemExit(f"Demucs htdemucs could not be loaded ({error}). Run once with VIDZ_ALLOW_DOWNLOAD=1.")
    model.eval()
    device = "cuda" if torch.cuda.is_available() else "cpu"
    # htdemucs runs at 44.1 kHz. resample_poly is a centred linear-phase filter, so going
    # there and back keeps every sample where it was.
    from math import gcd
    from scipy.signal import resample_poly
    g = gcd(model.samplerate, RATE)
    up, down = model.samplerate // g, RATE // g
    mix = torch.from_numpy(resample_poly(audio, up, down, axis=-1).astype(np.float32))
    ref = mix.mean(0)
    centre, scale = ref.mean(), ref.std() + 1e-8
    with torch.no_grad():
        stems = apply_model(model, ((mix - centre) / scale)[None], device=device, split=True,
                            overlap=0.25, progress=False)[0]
    voice = (stems[model.sources.index("vocals")] * scale).cpu().numpy()
    voice = resample_poly(voice, down, up, axis=-1)[:, : audio.shape[1]]
    voice = np.pad(voice, ((0, 0), (0, audio.shape[1] - voice.shape[1]))).astype(np.float32)
    progress(1.0)
    return voice, (audio - voice).astype(np.float32)


# --- main ---------------------------------------------------------------------

def db(value):
    return None if not np.isfinite(value) else round(float(value), 2)


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("media", nargs="?")
    parser.add_argument("output", nargs="?")
    parser.add_argument("preset", nargs="?", default="YouTuber")
    parser.add_argument("--strength", type=float, default=1.0)
    parser.add_argument("--presets-dir")
    parser.add_argument("--list-presets", action="store_true")
    args = parser.parse_args()

    if args.list_presets:
        print(json.dumps(list_presets(args.presets_dir), indent=2))
        return
    if not args.media or not args.output:
        parser.error("media and output are needed")
    if not models_allowed():
        os.environ["HF_HUB_OFFLINE"] = "1"

    preset = find_preset(args.preset, args.presets_dir)
    strength = min(1.0, max(0.0, args.strength))
    stage = {"from": 0.0, "to": 0.1}

    def progress(fraction):
        say("PROGRESS", round(stage["from"] + (stage["to"] - stage["from"]) * fraction, 3))

    def next_stage(to, status):
        stage["from"], stage["to"] = stage["to"], to
        say("STATUS", status)

    say("STATUS", "Reading sound")
    original = read_sound(args.media)
    progress(1.0)
    before = loudness(original)

    if preset["music_safe"]:
        next_stage(0.45, "Separating voice from music")
        voice, music = split_voice(original, progress)
        next_stage(0.85, "Cleaning the voice")
        processed = run_blocks(preset["blocks"], voice, progress)
        # The voice chain changes the voice's level; the music keeps its level next to the
        # original voice, so the voice is matched back before the two are added.
        v_before, v_after = loudness(voice), loudness(processed)
        if np.isfinite(v_before) and np.isfinite(v_after):
            processed *= np.float32(10 ** ((v_before - v_after) / 20))
        processed = processed + music
    else:
        next_stage(0.85, "Cleaning the sound")
        processed = run_blocks(preset["blocks"], original, progress)

    next_stage(1.0, "Setting loudness")
    if strength < 1.0:
        # Mix at matched loudness, so the strength only changes how processed it sounds.
        p, o = loudness(processed), loudness(original)
        if np.isfinite(p) and np.isfinite(o):
            processed = processed * np.float32(10 ** ((o - p) / 20))
        processed = strength * processed + (1 - strength) * original
    # The limiter takes some level off peaky sound, so the gain into it is searched for until
    # the result lands within 0.2 LU of the target. Output loudness only rises with gain, so a
    # bisection always closes in. At most 6 dB more than plain normalising is pushed into the
    # limiter: when one loud moment carries most of a clip's energy, squashing it harder to hit
    # the number sounds worse than ending a little under (the export sets loudness again).
    unlimited = processed
    after, capped = loudness(processed), False
    if np.isfinite(after):
        def attempt(gain_db):
            out = limit(unlimited * np.float32(10 ** (gain_db / 20)))
            return out, loudness(out)

        low = TARGET_LUFS - after
        processed, after = attempt(low)
        if after < TARGET_LUFS - 0.2:
            high = low + 6
            best = (processed, after)
            top, top_loudness = attempt(high)
            if top_loudness < TARGET_LUFS - 0.2:
                best, capped = (top, top_loudness), True
            else:
                for _ in range(8):
                    middle = (low + high) / 2
                    trial, level_now = attempt(middle)
                    if abs(TARGET_LUFS - level_now) < abs(TARGET_LUFS - best[1]):
                        best = (trial, level_now)
                    if abs(TARGET_LUFS - level_now) <= 0.2:
                        break
                    low, high = (middle, high) if level_now < TARGET_LUFS else (low, middle)
            processed, after = best
    else:
        processed = limit(processed)
    peak = float(np.abs(processed).max()) if processed.size else 0.0
    write_wav(args.output, processed)
    progress(1.0)
    say("RESULT", json.dumps({
        "preset": preset["name"], "strength": strength, "loudness_before": db(before),
        "loudness_after": db(after), "loudness_capped": capped, "peak_after": db(20 * np.log10(max(peak, 1e-12))),
        "samples": int(processed.shape[1]), "original_samples": int(original.shape[1])}))


if __name__ == "__main__":
    main()

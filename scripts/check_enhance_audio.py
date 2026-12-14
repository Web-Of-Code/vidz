"""Checks scripts/enhance_audio.py on the clips in testclips/. Run with the WhisperX environment:
  python scripts/check_enhance_audio.py [work folder]

For every built-in preset: the cleaned sound is as long as the original, lines up with it
(speech envelope cross-correlation at 0 lag, within 1 ms), sits at -16 LUFS (or a little
under when the script reports that its limiter push limit was reached) and peaks at or under
-1 dBFS. Also: a copy whose sound starts 0.5 s after its picture gives the same result
moved 0.5 s later; a 44.1 kHz mono file comes out at 48 kHz stereo and the right length;
strength 0.5 works; and nothing is downloaded (the models must already be on disk).
"""
import json
import os
import subprocess
import sys
import tempfile
from pathlib import Path

import numpy as np

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
CLIPS = ROOT / "testclips"
sys.path.insert(0, str(HERE))
import enhance_audio as ea  # noqa: E402

failures = []


def check(ok, text):
    print(("PASS " if ok else "FAIL ") + text, flush=True)
    if not ok:
        failures.append(text)


def run(media, output, preset, *extra):
    env = dict(os.environ)
    env.pop("VIDZ_ALLOW_DOWNLOAD", None)
    result = subprocess.run([sys.executable, str(HERE / "enhance_audio.py"), str(media), str(output), preset,
                             *extra], capture_output=True, text=True, env=env)
    lines = [l for l in result.stdout.splitlines() if l.startswith("RESULT ")]
    if result.returncode != 0 or not lines:
        raise SystemExit(f"{preset} on {media.name} failed:\n{result.stdout[-2000:]}\n{result.stderr[-2000:]}")
    return json.loads(lines[-1][7:])


def read_wav(path):
    data = Path(path).read_bytes()
    return np.frombuffer(data[44:], dtype="<f4").reshape(-1, 2).T


def envelope(audio, hop=48):
    """Loudness envelope per millisecond of the speech band (300 Hz to 3 kHz)."""
    from scipy.signal import butter, sosfiltfilt
    band = sosfiltfilt(butter(4, [300, 3000], btype="band", fs=ea.RATE, output="sos"), audio.mean(axis=0))
    n = len(band) // hop * hop
    return np.sqrt((band[:n] ** 2).reshape(-1, hop).mean(axis=1))


def lag_ms(a, b, most=200):
    """How many ms b is late compared with a (positive = late)."""
    ea_, eb = envelope(a), envelope(b)
    n = min(len(ea_), len(eb))
    ea_, eb = ea_[:n] - ea_[:n].mean(), eb[:n] - eb[:n].mean()
    lags = range(-most, most + 1)
    scores = [np.dot(ea_[max(0, -k): n - max(0, k)], eb[max(0, k): n - max(0, -k)]) for k in lags]
    return lags[int(np.argmax(scores))]


def main():
    work = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(tempfile.mkdtemp(prefix="vidz_enhance_"))
    work.mkdir(parents=True, exist_ok=True)
    speech = CLIPS / "person_tears_of_steel.mp4"
    original = ea.read_sound(str(speech))

    for preset in ea.BUILT_IN:
        name = preset["name"]
        out = work / (name.replace("/", "_").replace(" ", "_") + ".wav")
        result = run(speech, out, name)
        cleaned = read_wav(out)
        check(cleaned.shape == original.shape, f"{name}: length {cleaned.shape[1]} = original {original.shape[1]}")
        lag = lag_ms(original, cleaned)
        check(lag == 0, f"{name}: lines up with the original (lag {lag} ms)")
        # Within 0.5 LU, or under it by at most 1.5 LU when the limiter push limit was reached.
        gap = ea.TARGET_LUFS - result["loudness_after"]
        ok = abs(gap) <= 0.5 or (result["loudness_capped"] and 0 < gap <= 1.5)
        check(ok, f"{name}: loudness {result['loudness_after']} LUFS"
                  + (" (limiter push limit reached)" if result["loudness_capped"] else ""))
        check(result["peak_after"] <= ea.CEILING_DB + 0.01, f"{name}: peak {result['peak_after']} dBFS")

    # Sound that starts 0.5 s after the picture.
    late = work / "late_sound.mp4"
    subprocess.run(["ffmpeg", "-v", "error", "-y", "-i", str(speech), "-itsoffset", "0.5", "-i", str(speech),
                    "-map", "0:v", "-map", "1:a", "-c", "copy", str(late)], check=True)
    run(late, work / "late.wav", "Light touch")
    # Both outputs come from the same chain, so their waveforms can be matched to the sample.
    # (The remuxed copy's sound runs a little past the original's end, so lengths differ.)
    from scipy.signal import correlate
    on_time, moved = read_wav(work / "Light_touch.wav"), read_wav(work / "late.wav")
    piece = on_time[0, 5 * ea.RATE: 10 * ea.RATE]
    first = 5 * ea.RATE + ea.RATE // 2 - 2000
    window = moved[0, first: first + len(piece) + 4000]
    shift = first + int(np.argmax(correlate(window, piece, mode="valid"))) - 5 * ea.RATE
    check(shift == ea.RATE // 2, f"late sound: output is {shift} samples late (expected exactly 24000)")

    # 44.1 kHz mono input.
    mono = CLIPS / "mixed_4x3_30fps.mp4"
    result = run(mono, work / "mono.wav", "YouTuber")
    cleaned = read_wav(work / "mono.wav")
    check(cleaned.shape[0] == 2 and abs(cleaned.shape[1] - 6 * ea.RATE) <= ea.RATE // 100,
          f"44.1 kHz mono: {cleaned.shape[0]} channels, {cleaned.shape[1]} samples (expected about 288000)")

    # Strength.
    result = run(speech, work / "half.wav", "Podcaster", "--strength", "0.5")
    check(result["strength"] == 0.5 and read_wav(work / "half.wav").shape == original.shape,
          "strength 0.5: runs and keeps the length")

    print(f"\n{len(failures)} failed" if failures else "\nall passed")
    sys.exit(1 if failures else 0)


if __name__ == "__main__":
    main()

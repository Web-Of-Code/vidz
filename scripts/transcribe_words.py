"""Transcribes part of a media file with WhisperX and writes the words and their times as JSON.

Run by Vidz as an external process, using the WhisperX environment's python.exe:
  python transcribe_words.py <media file> <output json> <start seconds> <length seconds> [model] [language]

Progress is reported on stdout as lines that start with PROGRESS (0 to 1) or STATUS (text).
Times in the output are seconds in the media file, not in the excerpt.
"""
import json
import os
import sys


def say(kind, value):
    print(f"{kind} {value}", flush=True)


def main():
    media, output = sys.argv[1], sys.argv[2]
    start, length = float(sys.argv[3]), float(sys.argv[4])
    model_name = sys.argv[5] if len(sys.argv) > 5 else "medium"
    language = sys.argv[6] if len(sys.argv) > 6 and sys.argv[6] != "auto" else None

    # Only models that are already on disk are used, unless downloads are allowed.
    if not os.environ.get("VIDZ_WHISPER_ALLOW_DOWNLOAD"):
        os.environ["HF_HUB_OFFLINE"] = "1"

    say("STATUS", "Loading WhisperX")
    import torch
    import whisperx

    device = "cuda" if torch.cuda.is_available() else "cpu"
    compute = "float16" if device == "cuda" else "int8"
    say("PROGRESS", 0.05)

    audio = whisperx.load_audio(media)
    rate = 16000
    first = max(0, int(start * rate))
    last = min(len(audio), int((start + length) * rate)) if length > 0 else len(audio)
    audio = audio[first:last]
    offset = first / rate
    say("PROGRESS", 0.10)

    say("STATUS", f"Transcribing on {device}")
    model = whisperx.load_model(model_name, device, compute_type=compute, language=language, download_root=None)
    result = model.transcribe(audio, batch_size=8 if device == "cuda" else 1)
    language = result.get("language", language or "en")
    say("PROGRESS", 0.70)

    aligned = False
    try:
        say("STATUS", "Aligning words")
        align_model, metadata = whisperx.load_align_model(language_code=language, device=device)
        result = whisperx.align(result["segments"], align_model, metadata, audio, device, return_char_alignments=False)
        aligned = True
    except Exception as error:  # No alignment model on disk for this language.
        say("STATUS", f"No alignment model for '{language}', spreading words across each phrase ({type(error).__name__})")
    say("PROGRESS", 0.95)

    words = []
    for segment in result["segments"]:
        if aligned and segment.get("words"):
            previous_end = segment["start"]
            for word in segment["words"]:
                # A few words come back without times. They take the neighbouring word's.
                begin = word.get("start", previous_end)
                end = word.get("end", begin)
                previous_end = end
                words.append({"word": word["word"], "start": begin + offset, "end": end + offset})
        else:
            pieces = segment["text"].split()
            if not pieces:
                continue
            step = (segment["end"] - segment["start"]) / len(pieces)
            for index, piece in enumerate(pieces):
                words.append({"word": piece, "start": segment["start"] + index * step + offset,
                              "end": segment["start"] + (index + 1) * step + offset})

    with open(output, "w", encoding="utf-8") as handle:
        json.dump({"media": media, "language": language, "device": device, "model": model_name,
                   "aligned": aligned, "words": words}, handle, ensure_ascii=False, indent=1)
    say("PROGRESS", 1.0)


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Render the generator's voice-ident word clips (cpp/assets/voice/words.bin).

Run once, offline, when the vocabulary or the voice changes; the .bin is
committed and compiled into `valid`, so the program itself needs no speech
engine and no network.

Voice: Kokoro-82M (Apache-2.0 weights and voices) through kokoro-onnx (MIT),
British English. The phonemizer it uses at render time (espeak-ng) is not
shipped; only the rendered audio is.

  python3 -m venv venv && venv/bin/pip install kokoro-onnx soundfile
  curl -LO https://github.com/thewh1teagle/kokoro-onnx/releases/download/model-files-v1.0/kokoro-v1.0.onnx
  curl -LO https://github.com/thewh1teagle/kokoro-onnx/releases/download/model-files-v1.0/voices-v1.0.bin
  venv/bin/python render_voice.py --model kokoro-v1.0.onnx --voices voices-v1.0.bin \
      --out ../assets/voice/words.bin

File format (little-endian): "VWD1", u32 sample rate, u32 entry count, then
per entry: u8 key length, key (lower-case ASCII, words separated by one
space), u32 sample count, u32 byte count, IMA ADPCM nibbles (low nibble
first, predictor and step index start at 0).
"""
import argparse
import struct

import numpy as np

LETTERS = [chr(c) for c in range(ord("a"), ord("z") + 1)]
NUMBERS = ["zero", "one", "two", "three", "four", "five", "six", "seven", "eight", "nine", "ten",
           "eleven", "twelve", "thirteen", "fourteen", "fifteen", "sixteen", "seventeen",
           "eighteen", "nineteen", "twenty", "thirty", "forty", "fifty", "sixty", "seventy",
           "eighty", "ninety", "hundred"]
WORDS = ["left", "right", "centre", "surround", "front", "rear", "back", "side", "top", "height",
         "wide", "stereo", "mono", "main", "group", "channel", "pair", "track", "point", "and",
         "dot", "music", "effects", "dialogue", "commentary", "description", "described", "audio",
         "english", "french", "german", "spanish", "italian", "portuguese", "dutch", "welsh",
         "international", "mix", "programme", "clean", "feed", "sound", "test", "tone", "ident",
         "language", "original", "version", "minus", "full", "dolby", "atmos", "sub", "bass",
         "home", "away", "crowd", "ambience", "natural", "spare", "silence", "and", "presentation",
         "studio", "line", "up", "signal", "reference", "valid", "glits", "blits", "lip", "sync",
         "analyzer", "generator", "pre", "post", "fader", "downmix", "upmix", "lt", "rt"]
# Multi-word phrases spoken as one clip, so they sound joined up.
PHRASES = {"left surround": "left surround", "right surround": "right surround",
           "left rear": "left rear", "right rear": "right rear",
           "left front": "left front", "right front": "right front",
           "left height": "left height", "right height": "right height",
           "left side": "left side", "right side": "right side",
           "left top": "left top", "right top": "right top",
           "l f e": "L F E", "m and e": "M and E", "five point one": "five point one",
           "seven point one": "seven point one", "stereo main": "stereo main"}
SPOKEN = {"glits": "glits", "blits": "blits", "lt": "L T", "rt": "R T", "valid": "valid",
          "centre": "centre", "z": "zed", "a": "A", "i": "I", "dot": "dot"}


def ima_encode(x):
    steps = [7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55,
             60, 66, 73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307,
             337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876, 963, 1060, 1166, 1282, 1411,
             1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358,
             5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500,
             20350, 22385, 24623, 27086, 29794, 32767]
    adj = [-1, -1, -1, -1, 2, 4, 6, 8]
    pred, idx, out = 0, 0, []
    for s in x:
        step = steps[idx]
        d = int(s) - pred
        code = 0
        if d < 0:
            code, d = 8, -d
        diff = step >> 3
        if d >= step: code |= 4; d -= step; diff += step
        if d >= step >> 1: code |= 2; d -= step >> 1; diff += step >> 1
        if d >= step >> 2: code |= 1; diff += step >> 2
        pred = pred - diff if code & 8 else pred + diff
        pred = max(-32768, min(32767, pred))
        idx = max(0, min(88, idx + adj[code & 7]))
        out.append(code)
    if len(out) % 2:
        out.append(0)
    return bytes(out[i] | (out[i + 1] << 4) for i in range(0, len(out), 2))


def trim(y, sr):
    # Keep the voiced run around the loudest 10 ms frame: walk out from it
    # until 80 ms in a row sit 38 dB under it. Drops the model's lead-in
    # breath, its decay tail and the click it sometimes leaves at the end.
    n = int(0.010 * sr)
    frames = len(y) // n
    rms = np.sqrt(np.mean(y[: frames * n].reshape(frames, n) ** 2, axis=1)) + 1e-12
    loud = 20 * np.log10(rms / rms.max()) > -38
    quiet_run = 8
    top = int(np.argmax(rms))
    a, run = top, 0
    for i in range(top, -1, -1):
        run = 0 if loud[i] else run + 1
        if loud[i]: a = i
        if run >= quiet_run: break
    b, run = top, 0
    for i in range(top, frames):
        run = 0 if loud[i] else run + 1
        if loud[i]: b = i
        if run >= quiet_run: break
    pad = int(0.010 * sr)
    y = y[max(0, a * n - pad): min(len(y), (b + 1) * n + pad)].copy()
    f = int(0.008 * sr)
    ramp = 0.5 - 0.5 * np.cos(np.linspace(0, np.pi, f))
    y[:f] *= ramp
    y[-f:] *= ramp[::-1]
    return y


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--model", required=True)
    ap.add_argument("--voices", required=True)
    ap.add_argument("--voice", default="bf_emma")
    ap.add_argument("--out", required=True)
    ap.add_argument("--wav-dir", help="also write each clip as a .wav for listening")
    a = ap.parse_args()

    from kokoro_onnx import Kokoro
    k = Kokoro(a.model, a.voices)
    entries = {}
    for w in LETTERS:
        entries[w] = SPOKEN.get(w, w.upper())
    for w in NUMBERS + WORDS:
        entries[w] = SPOKEN.get(w, w)
    entries.update(PHRASES)

    clips, sr = {}, None
    for key, text in sorted(entries.items()):
        y, sr = k.create(text + ".", voice=a.voice, speed=1.0, lang="en-gb")
        clips[key] = trim(np.asarray(y, dtype=np.float64), sr)
    # Same loudness for every clip (RMS of the voiced part), then one gain
    # for all so the loudest peak sits at -1 dBFS.
    for key, y in clips.items():
        v = y[np.abs(y) > 0.02 * np.abs(y).max()]
        clips[key] = y / np.sqrt(np.mean(v * v))
    g = 10 ** (-1 / 20) / max(np.abs(y).max() for y in clips.values())

    blob = bytearray(b"VWD1" + struct.pack("<II", sr, len(clips)))
    total = 0.0
    for key, y in sorted(clips.items()):
        s16 = np.round(y * g * 32767).astype(np.int32)
        enc = ima_encode(s16)
        kb = key.encode("ascii")
        blob += struct.pack("<B", len(kb)) + kb + struct.pack("<II", len(s16), len(enc)) + enc
        total += len(s16) / sr
        if a.wav_dir:
            import os, soundfile as sf
            os.makedirs(a.wav_dir, exist_ok=True)
            sf.write(os.path.join(a.wav_dir, key.replace(" ", "_") + ".wav"), y * g, sr)
    with open(a.out, "wb") as f:
        f.write(blob)
    print(f"{len(clips)} clips, {total:.1f} s of speech, {len(blob)} bytes, {sr} Hz, voice {a.voice}")


if __name__ == "__main__":
    main()

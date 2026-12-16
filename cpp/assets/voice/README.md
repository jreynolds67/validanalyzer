# Voice-ident word clips

`words.bin` holds the spoken words the generator's voice idents are built
from (`src/gen/voice.cpp`). It is compiled into `valid` at build time
(`cmake/embed_bin.cmake`), so the program needs no speech engine.

- Voice: Kokoro-82M, voice `bf_emma` (British English), by hexgrad,
  Apache License 2.0 (https://github.com/hexgrad/kokoro). Run through
  kokoro-onnx (MIT, https://github.com/thewh1teagle/kokoro-onnx) with its
  v1.0 model files. The espeak-ng phonemizer kokoro-onnx uses at render time
  is not part of the program; only the rendered audio is.
- Made by `cpp/tools/render_voice.py` (vocabulary, trimming, loudness and
  the file format are described there). 153 entries: letters, numbers,
  channel and programme words, and a few phrases ("left surround", "L F E",
  "five point one") rendered whole so they sound joined up. 24 kHz IMA
  ADPCM, about 1.4 MB.

To change the voice or the vocabulary, edit and re-run the script, then
commit the new `words.bin`.

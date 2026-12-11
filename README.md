# VALID / Matchbox Glass Lip-Sync Analyzer

Measures audio-to-video timing offset per channel (16 channels) from
VALID/GLITS-family SDI test signals and Hitomi Matchbox Glass camera feeds,
captured via a Blackmagic DeckLink.

- **Specification:** [`docs/ANALYZER_SPEC.md`](docs/ANALYZER_SPEC.md)
- **Measured findings:** [`docs/FINDINGS.md`](docs/FINDINGS.md) — where the
  reference material confirms the spec, and where it contradicts it

Target: 0.1 ms display resolution, ±1 ms accuracy on the SDI path.

**Format tolerance is a hard requirement** (spec §1.1). Deployment priority
is 1080p59.94 SDR, but 720p and 50 Hz sources occur and must work. No
frame-rate or raster constant is hard-coded — geometry comes from source
profiles and runtime measurement. In particular this makes hand tracking
mandatory rather than optional: at 50 Hz a 4.000 s cycle is exactly 200
frames, so a flash-only decoder can never resolve better than ±half a frame.

Available reference material is 720p59.94, so the 1080-line geometry cannot
be validated until hardware arrives.

## Status

| Milestone | State |
|---|---|
| M2 characterization — audio | Done. Reproduces the spec's frequency table, cycle period, gap geometry and leg assignment from the reference recording. |
| M2 characterization — video | Done. Auto-acquires clock geometry, detects the flash vertex, tracks the hand at 1.5000°/frame, and verifies the §3.4 decode rule to 0.47 ms. |
| M1 capture + recorder | Blocked on DeckLink hardware |
| M3 decoders — Python reference | Done. Recovers injected offsets to 0.0021 ms; hand-tracking epoch phase-independent to 0.0248 ms. |
| User interface (file mode) | Done. Qt/PySide6 window: §9 channel overlay, geometry overlay, scrubbing, warnings. |
| File input mode | Done. Renders and measures files with baked-in offsets; differential round trip 0.0002 ms. |
| M3 decoders — C++ port | Not started |
| M4+ | Not started |
| M8 generator — C++ (file output) | Started. `src/generator`: 16-ch tone sequence, clock/flash, RP 198 pathological background, ident text from a font file, deliberate offsets. Verified against the Python decoder (differential error 0.0002 ms at 59.94 and 0.0004 ms at 50). DeckLink output, genlock and loopback calibration wait on hardware. |

## Setup

Full instructions — **[INSTALL.md](INSTALL.md)** — covering Linux (the
appliance target) and macOS (development/testing; runs natively, no port).

Quick version — requires `ffmpeg`/`ffprobe` on PATH and Python 3.10+:

```sh
git clone <repo-url> && cd valid-analyzer
python3 -m venv .venv && source .venv/bin/activate
pip install -e '.[gui]'        # or: pip install -e .   (headless, no Qt)
```

Install editable from a clone: the tool reads source profiles from
`docs/profiles/` and media from `media/`, which live in the working tree.

Reference media is **not** tracked in git (the VALID reference is ~336 MB);
copy it into `media/` separately, or generate test files with `valid-synth`.

Commands once installed: `valid-gui`, `valid-analyze`, `valid-characterize`,
`valid-synth`. Each is also runnable as `python -m tools.<name>`.

## Characterization toolkit

Re-derives the signal specification from a recording. Nothing in it reads
expected values as input — spec figures appear in the report only as
deltas, so the tool can disagree with the spec, which it does.

```sh
# Audio: per-channel frequency, cycle period, leg identity, gap geometry,
# gate shape, tone level.
./.venv/bin/python -m tools.characterize audio media/valid_ref_720p5994.mov \
    --json out/audio_char.json \
    --profile docs/profiles/valid8_720p5994.json

# Video: clock geometry, flash vertices, hand rate — and the audio/video
# cross-check that verifies the decode rule.
./.venv/bin/python -m tools.characterize video media/valid_ref_720p5994.mov \
    --profile docs/profiles/valid8_720p5994.json
```

Both passes merge into one profile. The video pass cross-checks the §3.4
decode rule (tone-gap start ≡ flash vertex) and reports the disagreement in
milliseconds — currently 0.47 ms on the reference.

## User interface

```sh
./.venv/bin/python -m tools.gui                       # then open or drag a file
./.venv/bin/python -m tools.gui media/valid_ref_720p5994.mov
```

Qt (PySide6), so the layout and display rules port to the C++ Qt app the
appliance will run. Shows the §9 overlay — 16 channels with the sign
convention banner, colour thresholds and status glyphs — beside a scrubable
video preview with the decoder's **acquired geometry drawn over it** (clock
centre and radius, sampling band, event angle). That overlay is the fastest
way to diagnose a bad reading: a mislocated clock or a band sitting off the
hand is obvious there and invisible in a table of numbers.

The window opens on a flash frame, labels the source `UNCAL`, and surfaces
warnings (missing profile, degraded hand fit, fallback to flash) rather
than quietly producing a confident-looking number.

## Validation

```sh
./.venv/bin/python tests/test_offset_recovery.py
```

Synthesizes VALID audio and video with a known injected A/V offset and
checks the decoder recovers it. This is the only test that can falsify the
pipeline — the reference recording's true offset is unknown, so
measurements against it are self-consistent by construction.

Two sweeps, both needed: **linearity** (video fixed, audio offset varied)
and **sub-frame phase** (epoch moved across one frame period). The first
alone rates the flash-vertex method as highly as hand tracking; the second
shows it is 67× worse, because a phase-dependent video error looks like a
constant when the video never moves.

## File input mode

The analyzer accepts a media file as an input source, not only a DeckLink
(spec §5.2a). This is the regression path, the development path (no
hardware needed), and the acceptance path — an operator can prove the
instrument reads a known offset before trusting it on air.

```sh
# Render a file with a deliberately baked-in A/V offset
./.venv/bin/python -m tools.synth --offset-ms 12.5 --cycles 3 out.mov

# Measure a file (pass --profile: see below)
./.venv/bin/python -m tools.decode analyze out.mov \
    --profile docs/profiles/valid8_720p5994.json

# Differential validation between two known files (the real verdict)
./.venv/bin/python -m tools.decode compare a.mov b.mov --expect-delta-ms 19.8
```

**Validate differentially, not absolutely.** A single file's reading carries
the decoder's constant bias plus the file's own intrinsic A/V relationship
— exactly what K_cal absorbs on hardware. Differencing two files cancels
both and isolates whether a *change* in offset is tracked correctly.
Measured round-trip error on rendered ProRes: **0.0002 ms**.

`K_cal` derived from a file is invalid for live capture and vice versa: a
file source cannot observe DeckLink A/V skew or frame-timestamp semantics,
which are the terms K_cal exists to absorb. A file reading 0.0 ms proves
the decoder is correct, not that the instrument is calibrated.

### Always pass `--profile`

The profile supplies the **event hand angle** — where the clock's hand sits
at the epoch. That is a property of the generator's artwork, not of the
transmission path. Without a profile the decoder re-derives it from the
file in front of it, which makes the reading inherit the flash vertex's
sensitivity to non-linear video processing:

| Plant processing | Angle from file | Angle from profile |
|---|---|---|
| Gamma 2.2 | +1.01 ms error | **−0.002 ms** |
| Gamma 0.45 | −1.10 ms error | **+0.004 ms** |
| Contrast 0.5× | +0.70 ms error | **−0.025 ms** |
| Lift +25% (linear) | −0.008 ms | −0.022 ms |

Audio level needs no such care: readings are identical to four decimals
across a 40 dB range.

## C++ generator

The first piece of the C++20 tree (spec §5.1, §14): the VALID generator of
spec §15, writing files until DeckLink hardware arrives. It is separate
from `tools/synth`, which stays the decoder's test fixture.

```sh
cmake -S . -B build -G Ninja      # FreeType is optional; needed for text
cmake --build build
ctest --test-dir build            # C++ unit tests

./build/src/app/valid-gen --offset-ms 12.5 out.mov
./build/src/app/valid-gen --format 1080p50 --background bars out.mov
./build/src/app/valid-gen --font MyFont.ttf \
    --text "0.05,0.05,0.06,#FFFFFF,STUDIO 3 VALID" out.mov
```

- **Background** defaults to the SMPTE RP 198 SDI checkfield
  ("pathological"): equalizer field Y 198h / C 300h over the top half, PLL
  field Y 110h / C 200h over the bottom. The clock and idents are
  composited on top; every other pixel keeps the exact RP 198 words. That
  only holds through a lossless path, so the default codec is FFV1
  (`--codec v210` for uncompressed); ProRes does not keep the codes.
  `--background bars|grey|black` are alternatives (black defeats the
  decoder's flash normalization).
- **Text** comes from any TTF/OTF font via FreeType. `--font` alone draws
  default idents (title, format and level, `UNCAL SOURCE`, and an
  `OFFSETS ACTIVE` banner when offsets are set); `--text
  "x,y,size,#RRGGBB,TEXT"` (repeatable) places lines explicitly, with x, y
  and size as fractions of the picture. Text may sit inside or outside the
  ring; a line crossing the ring produces a warning.
- **Audio:** one 192 192-sample cycle per channel (192 000 on integer
  rates), integer carrier cycles, hard-mute gates; `--offset-ms` and
  `--channel-offset CH=MS` apply exact fractional delays.
- **Video:** 10-bit 4:2:2, modelled on the 1080p59.94 reference. The
  clock is a ring with an open centre, white borders with a soft glow on
  both edges, and a white hand whose tail dissolves over ~105° behind it,
  circling once per cycle with no reset (leading edge at 12 o'clock on the
  epoch frame). The epoch is a black crosshair: a soft four-point star
  (fitted to the reference, RMS alpha error ≤ 0.013) that grows and shrinks
  over seven frames around the epoch, plus a horizontal
  line across the whole picture on the epoch frame and one frame either
  side. 4× supersampled with analytic edge anti-aliasing. The reference's
  coloured ring segments (an opaque data channel, spec §3.4) are not drawn.
- **Formats:** 720p59.94/50, 1080p59.94/50/29.97/25/23.98/24 progressive.
  50 Hz carrier counts are rescaled from the 59.94 integers and are
  unverified against a real 50 Hz source.

Verify a render with the Python decoder:

```sh
python -m tools.decode compare a.mov b.mov --expect-delta-ms 19.8
pytest tests/test_cpp_generator.py      # builds, renders, decodes (~1 min)
```

## Source profiles

`docs/profiles/*.json` hold per-source, per-format signal geometry. Decoders
load these rather than embedding constants, so a new format or generator
configuration is a new profile, not a code change (spec §13). A profile
records whether it was `derived_from` measurement or prediction; predicted
profiles are marked `verified: false` and must not be trusted in
production.

`k_cal` stays null until the calibration wizard (spec §8.1) populates it
against real hardware. Absolute offsets are not displayable before then —
the app shows `UNCAL` and relative readings only.

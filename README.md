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
| M3 decoders — C++ port | Not started |
| M4+ | Not started |

The generator subsystem (spec §15) is deferred until the analyzer works.

## Setup

Requires `ffmpeg`/`ffprobe` on PATH.

```sh
python3 -m venv .venv
./.venv/bin/pip install numpy scipy
```

Reference media lives in `media/` and is **not** tracked in git (the VALID
reference is ~336 MB).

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

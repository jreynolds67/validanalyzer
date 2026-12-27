# VALID / Phone Lip-Sync Analyzer

Measures audio-to-video timing offset per channel (16 channels) from
VALID/GLITS-family SDI test signals and phone app camera feeds,
captured via a Blackmagic DeckLink.

- **Specification:** [`docs/ANALYZER_SPEC.md`](docs/ANALYZER_SPEC.md)
- **Measured findings:** [`docs/FINDINGS.md`](docs/FINDINGS.md) — where the
  reference material confirms the spec, and where it contradicts it

Target: 0.1 ms display resolution, ±1 ms accuracy on the SDI path.

**Format tolerance is a hard requirement** (spec §1.1). Deployment priority
is 1080p59.94 SDR, but 720p and 1080i59.94 sources must work too. 25 and 50 Hz
are not supported for now (Jack, 2026-12-25). No
frame-rate or raster constant is hard-coded — geometry comes from source
profiles and runtime measurement. In particular this makes hand tracking
mandatory rather than optional: at 50 Hz a 4.000 s cycle is exactly 200
frames, so a flash-only decoder can never resolve better than ±half a frame.

The reference material is a 720p59.94 capture and two 1080p re-renders of it
(measured in FINDINGS §6.3); a native 1080p capture is still missing, so the
1080p profile remains unverified.

## Status

| Milestone | State |
|---|---|
| M2 characterization — audio | Done. Reproduces the spec's frequency table, cycle period, gap geometry and leg assignment from the reference recording. |
| M2 characterization — video | Done. Auto-acquires clock geometry, detects the flash vertex, tracks the hand at 1.5000°/frame, and verifies the §3.4 decode rule to 0.47 ms. |
| M1 capture + recorder | Capture and generator playout written against the DeckLink SDK 16.6 (`cpp/src/decklink`), tested end to end through a software mock card, and run on a DeckLink IP HD Optical (ST 2110 in, generator out) since 2026-12-23; not yet calibrated. Recorder not started. |
| M3 decoders — Python reference | Done and **frozen** (2026-12-05, spec §5.2c). Kept as the oracle for the C++ port and as the file toolkit; not extended further. |
| User interface | Web UI served by `valid run` (spec §9.1–9.2): live channel view, events, UNCAL handling, live preview with geometry overlay, and a controls framework (restart, log marker, coherence reference), with every page choosing its own input. The Python desktop GUI (`python_deprecated/filemode/gui`) is retired. |
| File input mode | Done in C++ (`valid run` with a file input, `valid analyze`). The Python file tools are kept, frozen, in `python_deprecated/filemode/`. |
| M3 decoders — C++ port | Done (`cpp/`): audio decoder, video decoder (clock acquisition, per-frame features, flash, hand tracking) and offset assembly. Every channel reading matches the frozen Python reference to the printed precision on the production reference and synthetic cases. |
| M4 — live loop (C++) | In progress. Done: profile/format check (refuses a mismatched input), the live measurement loop (`valid::live::Analyzer`: acquisition → per-frame features → sliding-window hand fit → per-cycle pairing → rolling median with step reset; resets on any timestamp discontinuity), replay-tested against the batch reference (every cycle reproduced, per-cycle delta within 13 µs). Hand fit now models clock eccentricity (spec §6.6 step 4). 1080p59.94: profile scaled from 720p (unverified); the upscaled reference measures from raw pixels within 0.05 ms of 720p (spec §3.5). CLI service `valid run` with JSON-lines log, K_cal store (UNCAL until calibrated), file input (realtime/loop), DeckLink input (in use on a DeckLink IP HD Optical since 2026-12-23), embedded web UI. Next: `valid calibrate`. |
| M8 — generator (C++) | In progress (`cpp/src/gen`, `valid::gen`). Done: 16-channel tone sequence with keyable global and per-channel offsets, clock (open ring, white glowing borders, hand with a dissolving tail) and the seven-frame black crosshair epoch flash, both fitted to the 1080p reference; SMPTE RP 198 pathological background by default; ident text from any TTF/OTF font; file output (`valid generate`); in-app loopback into the reader (`"input": {"type": "generator"}`). The C++ analyzer recovers injected offsets to ≤ 0.021 ms differentially, from files and through the loopback. Also done: DeckLink playout (in use on the card since 2026-12-23), loopback self-calibration at start, BLITS roles, voice idents and a QR beacon in the hardware generators' format. Next: show whether the output is locked to house reference. |
| M5–M7 | Not started |

### Known issues and next steps

- **Not calibrated on the card.** Looped from output to input, the DeckLink
  IP HD Optical reads 0.73 to 0.79 ms in every format. That is the card's own
  and stays in every reading until `K_cal` is measured (`docs/FINDINGS.md`
  6.11).
- **The card disturbs received sound in several ways** and reports none of
  them: a repeated packet two to three times a second, sound put out of place
  by a short break, by a badly timed picture copy, by the other input joining the
  same stream or from the launch, and
  once in a while a slip of about a second (6.16), which VALID is now built to
  catch but has not met again on the card. The picture can hold a few old rows
  as well (6.20).
  `docs/FINDINGS.md` 6.8 to 6.23 has what was measured, what VALID does about
  each, and what is still not explained.
- **Two inputs leave the appliance PC little room** (Xeon E5-1650 v3). A
  heavy program beside VALID makes it withhold both readings until it stops.
- **Latency on the card is low for a source off house timing,** by up to one
  frame and without a warning; lip sync is right (`docs/FINDINGS.md` 6.11).
- **The card's own output carries RTP timestamps about 4 s old** (6.11). VALID
  does not use them; a receiver that goes by them may have trouble. On this
  card, do not mix that output's sound or picture with another source in one
  input: such a reading is roughly 16 to 45 ms off (6.22). Two plant sources mix
  correctly.
- **No long run on the card yet.** The 24 h soak (spec §11 item 1) is still
  to do.
- **Brief NO TONE on channels 13 and 15 after a file loop.** Seen once.
  Likely cause (fixed Dec 2026): silence was decided on the first audio
  packet after a reset, which can fall inside a gap. Not reproduced since.
- **1080p59.94 profile** is scaled from 720p and not yet checked against a
  native 1080p capture.
- **Range is ±2.002 s (half a VALID cycle), by design.** VALID audio is
  identical every 4.004 s, so an offset of a whole cycle reads as about 0 and
  anything past ±2 s wraps. Only the picture changes from cycle to cycle (the
  clock ring's 12 s BLITS map), so the cycle can't be resolved from VALID
  alone. BLITS channels are timed against the ring, so they read to about
  ±6 s (Dec 2026).

Next steps (not yet prioritized):

1. **`valid calibrate`**: measure and store K_cal per format and input type,
   with a web UI page, so the UI shows real offsets instead of UNCAL.
2. **A long run on the card**, a day or more, one and two inputs.
3. **Reference status**: show whether the card's output is locked to house
   reference (spec §15.3).

## Setup

Full instructions are in **[INSTALL.md](INSTALL.md)**. In short, with CMake,
a C++20 compiler and `ffmpeg` on PATH:

```sh
cmake -S cpp -B build/cpp -DCMAKE_BUILD_TYPE=Release && cmake --build build/cpp -j
build/cpp/valid run --config config/valid.loopback.example.json   # then http://127.0.0.1:8080/
```

Reference media is **not** tracked in git (the VALID reference is ~336 MB);
copy it into `media/` separately, or render test files with `valid generate`.

The retired Python tools (`valid-gui`, `valid-analyze`, `valid-characterize`,
`valid-synth`) are kept, frozen, in `python_deprecated/`; install them with
`pip install -e ./python_deprecated -e "./python_deprecated/filemode[gui]"`.

## Project layout

| Path | What | Installed by |
|---|---|---|
| `cpp/` | **The appliance** (spec §5.2c): C++20 core library, generator (`cpp/src/gen`) and tests. No installed third-party dependencies; `cpp/third_party/stb_truetype.h` (public domain/MIT) is vendored for ident text. All new algorithm work goes here. | CMake (below) |
| `python_deprecated/` | **Retired Python, kept frozen** (Dec 2026). Everything below lives here; none of it is part of the product. | — |
| `python_deprecated/tools/` | **Frozen Python reference**: decoder DSP, timing, profiles. Source-agnostic. The C++ port's acceptance oracle. | `pip install -e ./python_deprecated` |
| `python_deprecated/filemode/` | Offline file workbench: ffmpeg reader, file analyze/compare, characterization, GUI (retired), synthetic file renderer. Imports the reference; the reference never imports it. | `pip install -e ./python_deprecated/filemode` (optional) |
| `python_deprecated/tests/` | Python regression tests (synthetic, in-memory) and `export_vectors.py`, which writes the C++ acceptance vectors to `build/vectors/`. | — |
| `python_deprecated/filemode/tests/` | File round-trip and reference-profile tests (need ffmpeg; the latter needs `media/`). | — |

### Building and testing the C++ core

Needs CMake ≥ 3.20 and a C++20 compiler (Apple clang, MSVC 2022, GCC/Clang).

```sh
.venv/bin/python python_deprecated/tests/export_vectors.py   # once: reference vectors -> build/vectors
cmake -S cpp -B build/cpp -DCMAKE_BUILD_TYPE=Release
cmake --build build/cpp -j
ctest --test-dir build/cpp --output-on-failure
```

The tests need `ffmpeg` and `curl` on PATH. The full run takes about 10 minutes on a laptop, mostly the loopback, generator round trip and
vector tests. Media tests skip without `media/`; CI runs the rest on Linux
and Windows, shared out over several machines (`.github/workflows/ctest.yml`),
and builds for macOS after each merge (`decklink-build.yml`).

### The `valid` command

```sh
build/cpp/valid run --config config/valid.example.json   # the measurement service (Ctrl-C stops)
build/cpp/valid analyze "media/VALID 1080P 16 channels prores.mov" --log   # one recording, summary
build/cpp/valid profiles                                  # profiles and the format each declares
build/cpp/valid generate --offset-ms 12.5 out.mov         # render the generator signal to a file
build/cpp/valid run --config config/valid.loopback.example.json   # generator looped into the reader
```

`valid run` is the appliance service (spec §9.3). It reads the input named
in the config, picks the profile matching the input format (or the one
named), and writes the JSON-lines log to stdout and/or a file: `start`,
`event`, one `measurement` per channel per cycle, a periodic `status` with
every channel, and `stop`. Offsets are ms, + = audio late; `raw_ms` is the
uncorrected rolling median and `offset_ms` is `raw_ms − K_cal`, or `null`
(`"calibrated": false`, UNCAL) until the calibration store has an entry for
this format *and* source class. A K_cal measured from a file is never
applied to live capture. Exit codes: 0 ok, 1 error, 2 usage/config, 3 refused
(no matching profile, or on Windows another copy is already running: one
`valid run` at a time per PC, from any folder; `analyze` and `generate` are
not limited).

A file input (`"type": "file"`) is decoded with ffmpeg (on PATH);
`"realtime": true` paces it like a live feed and `"loop": true` replays it,
each pass logged as a discontinuity. Audio may be one multichannel track or
several mono tracks, merged in order. `config/valid.example.json` shows the
common settings. Settings it leaves out:

- `input.audio_path`: audio from a separate file (file input).
- Generator input (`"type": "generator"`) and `output`: `tones`
  (`"valid"`, `"blits"` or `"blits2"`), `channel_tones` (`{"3": "C"}`,
  `{"9": "C2"}` for BLITS2), `blits_variant` (`ring` or `ebu`), `circle`
  (`blits` default, `glits`, `blank`, `bounce`, `off`; the older
  `blits_ring: false` means `blank`), `edge_markers` (default true; older
  name `edge_dashes`), `invert_channels` (`[2, 5]`); `output.preroll_frames`
  (how many frames are queued ahead, at most half a second of them);
  `output.send` (`"auto"`, `"scheduled"` or `"timed"`): how pictures are handed
  to the card. `"auto"` times each one itself on an ST 2110 card, where
  scheduled playback can disturb the sound of a second input
  (`docs/FINDINGS.md` 6.8), and schedules them on others.
- Generator `voice`: spoken idents between runs of tone, as on a commercial generator
  (manual §7.2.2-7.2.4). `{"enabled": true, "tone_length_s": 48,
  "common_intro": true, "stagger": true, "lfe_sub": true, "intro": [4 texts], "group": [16 of
  0-4], "ident": [16 texts]}`; missing fields keep the defaults (the manual's
  figure 8 layout). See "Voice idents" below.
- `allow_profile_mismatch` (top level): measure even when the input format
  fails the profile check. Every reading is then marked; for bench work only.
- `phone.roi`: `[x, y, w, h]` to time the phone fade in a fixed region
  (default: found automatically).
- `web.ui_file` (where the page saves its default columns, default
  `config/web_ui.json`) and `web.columns.hidden` (the default hidden columns).

The rest, with their defaults:

| Setting | Default | What it does |
|---|---|---|
| `mode` | `"AUTO"` | Read VALID and the phone app and show whichever is there; `"VALID"` or `"PHONE"` reads only that one. |
| `profile` or `profile_dir` | none | One profile file, or the folder to pick from by the input's format. Needed for VALID. |
| `calibration` | none | The file with the `K_cal` values. |
| `status_interval_s` | 10 | Seconds between `status` lines in the log. |
| `log.stdout`, `log.file` | true, none | Where the log goes. |
| `log.retention_days`, `log.max_file_mb` | 30, 256 | When old logs are deleted (0: never) and when a file is closed early. See INSTALL. |
| `clock.ntp_server`, `clock.fallback_server` | `time.nist.gov`, `time.google.com` | Time servers for Latency and the QR code; `""` turns one off. Servers saved on the page win. |
| `clock.interval_s`, `clock.max_delay_ms` | 64, 250 | How often they are asked, and the slowest answer that is used. |
| `clock.settings_file` | `clock_settings.json` | Where the page saves the servers. |
| `phone.distance_m` | 0 | Phone to microphone, up to 50 m: the sound's way is taken off the reading. 0 leaves it in. |
| `phone.shutter_fraction` | 0.5 | The camera's shutter as a part of the frame time, 0 to 1. |
| `phone.phone_model` | `""` | Picks the `K_cal` for that phone. |
| `analyzer.filter_window` | 5 | Cycles in the rolling median. |
| `analyzer.analysis_interval_s` | 1.0 | Seconds between analysis passes. |
| `analyzer.video_window_cycles` | 4.0 | Cycles in the fit of the clock's hand. |
| `level_dbfs` (generator) | -20 | Tone level, -30 to -12 dBFS. |
| `offset_ms`, `channel_offsets_ms` (generator) | 0 | Delay for all channels and extra ones by channel (`{"3": 12.5}`), up to ±6000 ms together. |
| `default_idents`, `show_qr` (generator) | true | The built-in text lines (they need `font`) and the QR code. |
| `input.max_frames` (loopback) | 0 | Stop after so many frames; 0: never. For tests. |
| `mock_delay_frames`, `mock_audio_delay_ms` | 0 | Second input on device `"mock"` only: its picture and sound this late. |
| `mock_st2110` | false | Device `"mock"` only: it acts as an ST 2110 card. `true`, or an object with `ptp_locked`, `margin_ns`, `grandmaster`, `channel_order`, `ptime_ms` and `audio_sdp_files`. |

### DeckLink input and generator output (spec §5.2, §15.3)

`"input": {"type": "decklink", "device": "0", "mode": "1080p59.94", "channels": 16}`
captures from a card (the DeckLink IP HD Optical took 2, 8 and 16 channels
and refused 4, 32 and 64); a top-level `"output": {"type": "decklink", "device": "0", ...}`
plays the generator out (same generator settings as the loopback input).
`valid devices` lists the devices and their ids. The device `"mock"` is a
software card whose output is wired to its own input, so
`config/valid.decklink-mock.example.json` runs generator → card → reader with
no hardware, exercising everything but the SDK calls.

With a real card, VALID leaves it alone until the PC has been up for two
minutes, and reopens the inputs once, a minute after its own launch. The page
shows a booting screen with a countdown until the readings are back after that,
about 80 s in all; the status, the log and the output go on meanwhile. `"startup": {"boot_wait_s": 120, "reopen_s": 60}`
sets both, 0 turns either off. The up time does not restart when Windows is
shut down and switched on again with Fast Startup, only with Restart. On an
ST 2110 card every launch also sends about a second of black in another
format first (docs/FINDINGS.md 6.10).

An ST 2110 card comes back from a restart of Windows with its output off and
nothing connected to its inputs. VALID switches its output on at every start,
keeps what each input was last connected to in `input_routes.json` next to the
config, and connects it again if the card has nothing there. An input set to
NC before a restart of Windows is therefore connected again too.
`"startup": {"routes_file": ""}` turns that off (docs/FINDINGS.md 6.23).

`mode` is the format to start with. When the source changes its format and the
card is given the new stream description, the input follows by itself. When it
is not, the page says FORMAT_MISMATCH: route the source again
(docs/FINDINGS.md 6.14).

For two inputs, give `"inputs"`, a list, instead of `"input"`. Each is measured
in full; Video Timing compares them (Content), and the log has one line per
input. With an output on the same card as well:

```json
{
  "inputs": [
    { "type": "decklink", "device": "0", "mode": "1080p59.94", "channels": 16 },
    { "type": "decklink", "device": "1", "mode": "1080p59.94", "channels": 16 }
  ],
  "output": { "type": "decklink", "device": "0", "format": "1080p59.94" },
  "profile_dir": "../docs/profiles",
  "log": { "file": "../logs/valid.jsonl" },
  "web": { "enabled": true }
}
```

The two can also be files or, on device `"mock"`, one generator seen over two
paths. The in-app loopback (`"type": "generator"`) works alone only.

Modes: 1080p59.94, 29.97, 24 and 23.98, 720p59.94 and 1080i59.94. The 25 and 50 Hz
formats are refused in the config and by `valid generate` (`VideoFormat::offered`
says how to bring them back). In 1080i the generator draws each field for its own moment, half a
frame apart, upper field first, and the reader takes each field as a picture of
its own, so it measures 1080i59.94 as finely as 1080p59.94 and shows it as
59.94. Reading needs a profile for the format: there are profiles for 59.94 (720p,
1080p, 1080i). The other modes
can be sent, not read. Files work in 1080i too, written
upper field first and read by their field order tag. The in-app loopback is
progressive only.

The SDK binding (`cpp/src/decklink/sdk_card.cpp`, the only file that includes
Blackmagic headers) is built with `-DVALID_DECKLINK=ON`, the default on
Windows; the headers are vendored in `cpp/third_party/decklink` (see its
README for the licence). It also builds on macOS and Linux, where it loads
Desktop Video at run time and reports "no DeckLink driver" without it.
Capture is v210 + 16 × 32-bit audio at 48 kHz, stamped only with the card's
stream clock. A full queue is emptied at once and counts as one discontinuity,
rather than stalling the card; no-signal, format change, card frame drops,
longer audio gaps and PTP loss of lock are also discontinuities. The sound of
one or two pictures that the card leaves out is filled with silence instead
(docs/FINDINGS.md 6.13). Up to 10 s of input can
wait while the analysis is busy (acquiring 16 channels takes it several
seconds), within an eighth of the machine's memory; `"analyzer":
{"buffer_s": 20}` sets another length, within half of it. Readings run late
by whatever is waiting until the analysis has caught up; the preview does not.

On an ST 2110 card the received sound can shift by itself after a break of a
few milliseconds. So when every channel moves by the same 0.5 ms or more, the
new reading is shown at once with a CHECKING mark, and about 10 s after the
last change the reader switches the input's sound stream off and on. The last
reading stays on show for those few seconds. The log then says "the move is
real" or "the move was the card's doing", and in that case the reading is
corrected. When the sound comes back at neither value ("the sound came back out
of place"), or when all channels move by a multiple of 1.33 ms, as the card's
own slips do ("of the card's blocks of sound: the inputs are reopened"),
nothing is LOCKED until the inputs have been reopened, about 20 s later. That
is done once a minute at most; a second such move within the minute gets only
the check above (docs/FINDINGS.md 6.16).

When a clip jumps, a step of more than 100 ms right after it is shown at once
but LOCKED only one cycle (4 s) later (docs/FINDINGS.md 6.17).

Latency (QR T against the picture) times each captured frame from when its
first line came in: the card calls back once the whole frame is in, so a
frame duration is taken off the callback's host time. So is the handover,
the time from the end of the frame to the callback: the card's hardware clock
less its own time stamp of the frame (`first_line_ns()`, `card.hpp`), about
2.0 ms with one input on the DeckLink IP HD Optical at 1080p59.94, and 3.8 ms
on the second input when both run. It is left in on a card that gives no such
stamp. An ST 2110 card also holds each picture one frame longer before it
stamps it, and that frame comes off too. Packet captures of its own output in
1080p59.94, 1080p29.97, 720p59.94 and 1080i59.94 showed that it leaves at the QR's
T, so the frame is the input's; the loop read the same one frame in the other
formats. The generator's QR counts from the card's own stream clock, so a
loop reads about 0, and a source on house timing its real delay in whole
frames. A few hundredths of a ms below 0 are normal in the status and the log,
which keep the reading as measured; the page shows 0 for anything below 0. More
than 2 ms below 0 means the clocks disagree (`clocks_disagree`): the page then
shows 0 in amber with (0/5). The card puts the stamp
on its own frame boundary, so a source that is not on house timing reads low
by the time its pictures start after that boundary, up to one frame. Nothing
the card passes on shows this, so VALID can neither correct it nor warn
(`FINDINGS.md` 6.11). Lip sync is not affected. When an input loses its signal, the
source's name, Latency and Content are forgotten, since another source can come
back; they return once the new one has been timed.

**Transport timing** (`cpp/include/valid/transport.hpp`): on an ST 2110
card each captured frame's 90 kHz RTP timestamp (locked to PTP) is compared
with the SMPTE ST 2059 frame grid, and the web UI's Transport line shows
where the source's frames start against house timing, as lines + pixels and
µs (+ = late; resolution one 90 kHz tick, 11.1 µs). It does not include
network delay. Inputs with no PTP clock (file, in-app loopback, SDI card)
show "No PTP" with the reason on hover. The mock card models a 2110 card
with `"mock_ptp_offset_us"` in the input (the source's offset from the
grid). The DeckLink IP HD Optical (Desktop Video 16.6) returns no RTP
timestamps through the SDK, so on that card the line shows "No PTP" and
says why, even while the card is locked to PTP.

### Generator (spec §15)

`valid generate [options] OUTPUT` renders the VALID signal to a file
(default 1080p59.94, FFV1 10-bit 4:2:2 with 16 × 24-bit PCM); `valid
generate --help` lists every option. It needs no card.

- **Background:** SMPTE RP 198 check field ("pathological") by default —
  equalizer field Y 198h / C 300h over the top half, PLL field Y 110h /
  C 200h below — bit-exact outside the clock and idents through FFV1 or
  v210 (ProRes alters it). `--background bars|grey|black` also exist.
- **Clock and flash,** fitted to `media/VALID 1080P 16 channels.mov`: a ring
  with an open centre and white glowing borders; a white hand whose tail
  dissolves over ~105°, circling once per cycle with its leading edge at
  12 o'clock on the epoch frame; a soft black four-point star that grows and
  shrinks over the seven frames around the epoch, with a full-width line on
  the epoch frame and one frame either side. The ring's coloured blocks are
  drawn too, as the reference's 3-turn BLITS map (next bullet).
- **Offsets:** `--offset-ms` and `--channel-offset CH=MS` (±6000 ms total,
  + = audio late; VALID reads back within ±2000 ms, BLITS within ±6000), applied as exact fractional delays. An `OFFSETS ACTIVE`
  banner is drawn whenever any offset is non-zero, even over custom text.
- **BLITS tones (experimental):** `--tones blits` puts the EBU Tech 3304
  BLITS 5.1 ident on channels 1-6 (L R C LFE Ls Rs: 880/880/1320/82.5/660/660
  Hz idents, 1 kHz stereo section, 2 kHz phase check 6 dB down, looped
  from the first epoch); 7-16 stay VALID. The default timing is the
  12 s variant as the commercial generator's clock ring maps it (1.7 s of 2 kHz, exactly
  three cycles long, so it stays locked to the ring); `--blits-variant ebu`
  gives Tech 3304 as published (13.4 s). `--channel-tone CH=ROLE` sets one
  channel (`valid`, `L`, `R`, `C`, `LFE`, `Ls`, `Rs`, or `L2` .. `Rs2` for
  BLITS2, the commercial generator's variant whose last section is 1.5 kHz instead of
  2 kHz so two 5.1 groups can be told apart; preset `--tones blits2` puts
  BLITS1 on 1-6 and BLITS2 on 7-12); loopback config keys
  `tones` and `channel_tones`, live `set_tones`. The reader times BLITS
  against the ring's BLITS map, so it needs the `blits` circle and the 12 s
  variant; until the two are matched the channels show "BLITS, NO A/V YET"
  (`FAMILY_MISMATCH` in the log). How a commercial analyzer treats it is untested.
- **Circle modes** (commercial generator's manual 7.1.7), `--circle` / config `circle` /
  Settings → Generator → Circle:
  - `blits` (default): like the commercial generator's references, the ring band under the
    hand's tail shows coloured blocks that map the 12 s BLITS sequence over
    three turns (docs/FINDINGS.md §6.6), so the picture repeats every three
    cycles;
  - `glits`: the ring paints the GLITS gaps every turn (green while the left
    legs' gap is muted, red during the right legs' two gaps, black between);
  - `blank`: the plain comet band (`--no-blits-ring` still means this);
  - `bounce`: no ring; a small ball bounces round the picture for
    freeze-frame checks;
  - `off`: no circle. The epoch crosshair stays in every mode.
  The reader times the hand, so it measures video in `blits`, `glits` and
  `blank` only.
- **Edge markers:** a 1 px white dashed line round the picture edge (60 on,
  60 off at 1080). On by default; `--no-edge-markers` / config
  `edge_markers: false` / the Settings checkbox turns it off.
- **Text:** `--font` with any TTF/OTF font draws default idents (title,
  format, `UNCAL SOURCE`); `--text "x,y,size,#RRGGBB,TEXT"` places lines
  (fractions of the picture). Text crossing the ring is warned about.

**In-app loopback.** With `"input": {"type": "generator", ...}` (see
`config/valid.loopback.example.json`) `valid run` routes the generator
straight into the reader. The reader is blind to the generator's settings:
`valid::gen::LoopbackSource` hands it only luma frames, audio and
index-derived timestamps, like any other source, so every offset must be
measured from the signal. Offsets and text can be changed while running
(`set_offsets`, `set_text`); a change is built off-thread and applied at
the next epoch without telling the reader, as on a real wire: the reader
finds the step in the signal (its step reset). The
source class is `generator`, so no file or live K_cal is applied.

**Voice idents.** `--voice` (config `voice`, Settings › Generator › Voice
idents) adds spoken idents after each run of tone (`--voice-tone-s`, 24 to
120 s in 12 s steps, default 48). Every channel's tone then stops for an
ident block of whole 12 s BLITS lengths, so the clock ring's BLITS map stays
in step: the group intros play on all channels at once (`--voice-intro
G=TEXT`, `--voice-group CH=G`; skip with `--voice-no-intro`), then each
channel says its name (`--voice-ident CH=TEXT`), one after another in channel
order within its group (`--voice-no-stagger`: all at once). Each group starts
its channels as soon as its own intro ends, not when the longest intro does.
A channel whose ident says "L F E" also carries a 55 Hz tone that swells with
each word, so a subwoofer, which hears only the band under ~120 Hz, thumps
out L-F-E in time with the voice (`--voice-no-lfe-sub`: speech only). Speech sits about
4 dB over the tone's peak, as in the manual's figure 9. The voice is a set of
word clips compiled into the program (`cpp/assets/voice/`, Kokoro-82M,
Apache-2.0; re-rendered with `cpp/tools/render_voice.py`); words outside its
vocabulary are spelled out. The reader treats the block as a pause: it never
times speech or the tone stopping as a VALID gap, shows no LOCKED reading
during it, and resumes the channel's f0, leg and filter window when the same
tone comes back (LOCKED again a cycle or two later). 12 s of tone is not
offered: a reader starting cold needs more than that to lock a left leg.

Tests: `generator` (unit), `loopback` (differential recovery through the
loopback, and a live offset change re-measured from the signal), and
`generator_roundtrip` (file → `valid analyze`, needs ffmpeg).

### Web UI

With `"web": {"enabled": true}` (the default in the example config) `valid run`
serves the operator view and prints its address to stderr; open
http://127.0.0.1:8080/ in any browser. It shows the input, profile and
state, the 16 channels (label, group, leg, offset, status, σ, cycles, tone)
with the offset in white to 10 ms, amber to 15 ms and red beyond, the
live preview, the controls and the event list. Until K_cal exists for the
input it is marked UNCAL and each row shows its channel's *raw* reading, which
includes the capture path's own A/V offset until that is calibrated. The
built-in generator calibrates itself at start: its offsets go to 0, the
reader measures three locked cycles of the live stream, and their median is
the path's K_cal (about 20 s). Until then the page shows "VALID system is
booting" and offset/tone changes are refused (HTTP 409); the configured
offsets go back on air afterwards.

**Live preview.** The picture the analyzer is measuring (4:2:0 color, 1280 px
wide, 30 fps by default: every second frame of a 59.94 input), with the
acquired geometry drawn over it: clock ring, hand band and event angle. A
misplaced clock or a band off the hand is obvious there. Every input's
picture is encoded all the time, watched or not, on a low-priority thread of
its own, so opening a page adds no load beside the analyzer; all viewers of
an input share one encoding. The source attaches chroma only to the frames
the preview takes (the analysis never sees it), and the 709 picture is
converted to the 601 matrix browsers decode JPEG with. A browser tab in the
background stops its stream. Size, rate and quality are set in the
configuration only: `web.preview.width`, `web.preview.fps` (up to 60, 0 for no
preview) and `web.preview.quality`; 1920 at 60 fps is about four and a half
times the encoding of the default.

**Two inputs, several operators.** Every page looks at the input picked with
Video Timing's Ref (or the keys **1** and **2**), and that choice is the
browser's own: one operator can look at input 1 while another looks at
input 2. Tables, meters, picture and Listen follow it. Up to 16 pages can listen at
once. A browser allows six connections to one address and a visible, listening
page uses three, so two such windows of one browser leave none for buttons. Both inputs are
measured and encoded either way.

The full-screen button on
the picture (or **F**, or a double-click) shows the picture and overlay
together full screen; **Esc** leaves. **O** toggles the overlay at any time. The
keys do nothing while a field is being typed in.

The input is read on its own capture thread (spec §5.3) into a queue (about
1 s for a file, up to 10 s for a card),
and the 16 channels are analysed in parallel, so the per-second analysis
bursts never hold up the input or the preview.

**Controls.** The page draws whatever controls the analyzer declares
(buttons, toggles, choices, in groups), so adding one is a server-side
change only. Today: *Restart measurement* (re-acquires clock, band and
tones; asks first), *Insert log marker* and *Coherence reference*.
Each operation
is applied on the measurement thread between frames and written to the log
as a `control` line with the requesting address.

Any browser that can reach the page may operate them, and the settings
outside the Generator tab. Every request must be JSON and same-origin, so
another web site open in an operator's browser cannot press the buttons.
`"enabled": false` turns all changes from the page off. (`web.controls.token`
in older configs is ignored.)

**Channel names.** The Label column starts from `channel_labels` in the
config. Names saved in Settings › Analyzer replace them all
and are kept in `web.labels_file` (default `channel_labels.json` next to the
config; `""` turns saving off). Changing them asks for the password below, whatever
generator the input comes from.

**Generator password.** Everything that changes the generator is in
Settings › Generator, behind its own password (which the channel names
share), also on the appliance itself.
Choose it the first time that tab is opened, in a browser on the appliance.
A browser tab stays unlocked until *Lock*, until it is
closed, or until the analyzer restarts. Only a hash is stored, in
`generator.password_file` (default `generator_password.json` next to the
config). A security question can be set with the first password or later
(*Security question* on the tab); *Forgot password* then takes a new password
for the right answer, upper or lower case. Without a question, delete that file and restart the analyzer.
`"password_file": ""` turns the password off, and the generator then follows
the rules for the controls above.

**Channel table.** Each row has the 5.1 role slots (L C Ls over R LFE Rs),
the leg (L red, R green) and group letter, an AV timing bar (green in the
middle, then amber, then red; full scale ±30 ms is a guess, `AVBAR` in the
page), the offset, and the status. LOCKED stays green when a channel is out
of spec; only the offset number changes colour. Roles come from the signal
only: for VALID8, the measured tone picks the pair (980 Hz L/R, 432 Hz
C/LFE, 990 Hz Ls/Rs; the reader also reports 436 Hz as Lo/Ro, which the page
does not show) and the gap count picks the side; for
BLITS, the ident burst frequency picks the family, L vs R comes from the
1 kHz section (L is broken up, R is steady) and Ls vs Rs from the burst
order within a set. The BLITS reader does not assume the cycle length
(Tech 3304's 13.40 s and the 12 s ring variant both read); it reports the
measured period in the header and a set number (blue) per channel. BLITS
channels are timed once their 12 s sequence is matched to the clock ring in
the picture (range ±6 s), and show "BLITS, NO A/V YET" until then.
From video alone, the header also shows where the clock ring's BLITS map
is ("ring BLITS 6.0 s (turn 2/3)"), read from the ring's colour blocks.

**Audio levels.** At the top right of the picture, 16 meters show the level of
the audio the analyzer is reading: sample peak in dBFS on a −60…0 scale,
a peak hold (held 2 s, then falling at 20 dB/s, value printed under
each bar) and a clip light at full scale that clears 5 s after the last
clip. The −20 dBFS alignment level is marked; bars are green up to
it, amber to −9 dBFS and red above. Click a channel to reset its hold and
clip light at once. Levels are sent ~15 times a second over the event stream
(`meters` events) and are display only: nothing in the measurement uses
them. Sample peak, not true-peak or PPM ballistics.

**Generator text** (spec §15.6). With a `"generator"` block in the config,
the page has a *Generator text* card for the generator's ident lines: what
each line says, its colour, size and position, and the font. Lines can be
dragged and resized (corner handles) on a placement preview that snaps box
centers to the picture's and each other's centers (Shift: no snapping) and
marks the clock ring (text crossing it
is drawn over by the ring) and warns about text running off the picture.
Positions use the generator's own coordinates (x = left edge, y = top of
the line box, size = line height, all fractions of the picture), so the
preview matches where the generator draws. Fonts are the `.ttf`/`.otf`
files in `fonts_dir`; the browser picks one by name and never sends a path.
*Save* validates the text on the server, writes it to `text_file` and
updates every open page. A font file the generator cannot read is refused, and
any other change it turns down is shown on the card and logged; it then keeps
its old settings.

The same card keys **audio offsets** into the generator for testing: one
value for all channels plus one per channel (ms, + = audio late; each
channel's total within ±6000 ms, of which VALID reads back ±2000), with an OFFSETS ACTIVE badge. They are
not saved, so a restart always comes up at zero. With the loopback input
(`"input": {"type": "generator"}`, see `config/valid.loopback.example.json`)
saved text and applied offsets go to the running generator live (from the
next sequence epoch, up to ~4 s); the reader is told nothing and re-locks
on the new signal. *Channel tones* picks the tone on each channel: VALID, or a
BLITS 5.1 role (experimental; presets *All VALID* and *BLITS on 1–6*),
applied live to the loopback like the offsets. Test-signal files are made on
the command line only (`valid generate`).

Note: the loopback calibrates itself at start, so an offset keyed on *all*
channels shows in every row.

The server binds to `127.0.0.1` by default. To let operators on the plant
network open it, set `"host": "0.0.0.0"` (anyone there can then change
the settings outside the Generator tab); there is no TLS, so do that only on a
trusted management network. `"static_dir": "cpp/web"` serves the page from
disk instead of the compiled-in copy, so it can be edited with a browser
reload.

| Endpoint | What |
|---|---|
| `GET /api/status` | Everything the page shows, as JSON |
| `GET /api/events` | Server-Sent Events: status, measurements, events, meters |
| `GET /api/preview.mjpg`, `/api/preview.stream`, `/api/preview.jpg` | The picture: as a stream, the same as plain bytes, one frame |
| `GET /api/listen.stream?l=1&r=2` | Sound of two channels (`r` left out: one on both sides), or of all with `mix=all` |
| `GET /api/controls`, `POST /api/controls/<id>` | The controls; the body is `{"value": …}` |
| `GET`/`PUT`/`DELETE /api/clock` | Time servers: read, save, back to the config's |
| `GET`/`PUT /api/labels` | Channel names |
| `GET`/`PUT`/`DELETE /api/ui` | Default columns: read, save, back to the config's |
| `GET`/`PUT /api/generator` | Generator state; the `PUT` saves the text |
| `PUT /api/generator/offsets`, `tones`, `voice`, `qr`, `picture` | The generator's other settings, one address each |
| `POST /api/generator/layout` | Where draft text would be drawn |
| `GET /api/generator/fonts/<name>` | A font file |
| `POST /api/generator/unlock`, `lock`, `password`, `question`, `reset` | The password; `unlock` returns the token the changes need (`Authorization: Bearer …`) |

Status, events, preview and sound take `?input=2` for the second input. The
generator's own addresses answer only with a `"generator"` block in the config.
A change it accepts is answered with 202; whether the generator took it shows in
`warning` of `GET /api/generator`.

## Characterization toolkit

Re-derives the signal specification from a recording. Nothing in it reads
expected values as input — spec figures appear in the report only as
deltas, so the tool can disagree with the spec, which it does.

```sh
# Audio: per-channel frequency, cycle period, leg identity, gap geometry,
# gate shape, tone level.
PYTHONPATH=python_deprecated ./.venv/bin/python -m filemode.characterize audio media/valid_ref_720p5994.mov \
    --json out/audio_char.json \
    --profile docs/profiles/valid8_720p5994.json

# Video: clock geometry, flash vertices, hand rate — and the audio/video
# cross-check that verifies the decode rule.
PYTHONPATH=python_deprecated ./.venv/bin/python -m filemode.characterize video media/valid_ref_720p5994.mov \
    --profile docs/profiles/valid8_720p5994.json
```

Both passes merge into one profile. The video pass cross-checks the §3.4
decode rule (tone-gap start ≡ flash vertex) and reports the disagreement in
milliseconds — currently 0.47 ms on the reference.

## Python desktop GUI (retired)

```sh
PYTHONPATH=python_deprecated ./.venv/bin/python -m filemode.gui                       # then open or drag a file
PYTHONPATH=python_deprecated ./.venv/bin/python -m filemode.gui media/valid_ref_720p5994.mov
```

Qt (PySide6). Retired: the web UI served by `valid run` replaces it, and no
Qt app is planned. Shows the §9 overlay — 16 channels with the sign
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
./.venv/bin/python python_deprecated/tests/test_offset_recovery.py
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
PYTHONPATH=python_deprecated ./.venv/bin/python -m filemode.synth --offset-ms 12.5 --cycles 3 out.mov

# Measure a file (pass --profile: see below)
PYTHONPATH=python_deprecated ./.venv/bin/python -m filemode.decode analyze out.mov \
    --profile docs/profiles/valid8_720p5994.json

# Differential validation between two known files (the real verdict)
PYTHONPATH=python_deprecated ./.venv/bin/python -m filemode.decode compare a.mov b.mov --expect-delta-ms 19.8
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

| Plant processing | Angle from file (Python, Jul 2026) | Angle from profile (Python, Jul 2026) | C++ reader, reference file (Dec 2026) |
|---|---|---|---|
| Gamma 2.2 (darker mids) | +1.01 ms error | −0.002 ms | **−0.57 ms** |
| Gamma 0.45 (brighter mids) | −1.10 ms error | +0.004 ms | **+0.34 ms** |
| Contrast 0.5× | +0.70 ms error | −0.025 ms | ~0 ms |
| Lift +25% (linear) | −0.008 ms | −0.022 ms | −0.015 ms |

The last column is the shipping C++ reader, measured in the December 2026
audit by passing the 720p reference through a luma LUT. A non-linear
transfer (gamma) moves the hand's leading edge by about 0.1 px, which
reads as up to ~0.6 ms; the earlier near-zero gamma figures were for the
Python prototype and do not hold for the C++ reader. A linear change
(gain, lift, contrast) still cancels. Measure on a path with no gamma
change, or allow ±0.6 ms for one; the generator loopback shows the same
size (−0.53 / +0.36 ms).

Audio level needs no such care: readings are identical to four decimals
across a 40 dB range.

## Source profiles

`docs/profiles/*.json` hold per-source, per-format signal geometry. Decoders
load these rather than embedding constants, so a new format or generator
configuration is a new profile, not a code change (spec §13). A profile
records whether it was `derived_from` measurement or prediction; predicted
profiles are marked `verified: false` and must not be trusted in
production.

`k_cal` stays null until the calibration wizard (spec §8.1) populates it
against real hardware. Until then the app shows `UNCAL` and raw readings
(Jack, Dec 14, 2026: relative readings hid an offset common to every channel),
except from the built-in generator, which measures its own K_cal at start.

# valid: working notes for Claude Code

Lip-sync analyzer for VALID/GLITS test signals and MatchBox Glass. One C++20 program, `valid`, in `cpp/`: the measurement service with a built-in web UI, DeckLink capture and generator playout, file analysis and the generator. Target: Windows appliance with a Blackmagic DeckLink IP HD Optical (ST 2110). The Python in `python_deprecated/` is frozen; it is only the oracle that writes test vectors. Read `README.md`, `INSTALL.md`, `docs/ANALYZER_SPEC.md` and `docs/WINDOWS_DEPLOYMENT.md` first.

## Build and test
```
cmake -S cpp -B build/cpp -DCMAKE_BUILD_TYPE=Release
cmake --build build/cpp --config Release -j
python python_deprecated/tests/export_vectors.py     # once; needs numpy, scipy
ctest --test-dir build/cpp -C Release --output-on-failure
```
- Tests need `ffmpeg` and `curl` on PATH. Media tests (`live_frames_*`, `glass_*`, `service_media`, part of `service`) skip when `media/` is missing. **Run the suite with media before merging anything that changes decoding or analysis.** CI has no media.
- The full suite takes about 10 minutes. Re-run only the failing tests while fixing.
- Analysis luma must come from `-pix_fmt gray`; yuv420p luma differs between ffmpeg builds.
- Stop a running `valid` before rebuilding its exe.

## Rules Jack set
- The reader stays blind: it learns offsets only from the signal, never from generator metadata.
- K_cal is per format and source class; a file or mock K_cal is never applied to a live card. Readings show UNCAL until calibrated.
- Never edit the DeckLink headers in `cpp/third_party/decklink` except to update them from a newer SDK; only `cpp/src/decklink/sdk_card.cpp` may include them.
- No screenshots for UI changes: run the app and give the URL. Style rules are in project notes: one font, tooltips on terms, right-hand box, Settings tabs.
- Merge with merge commits. Test the merged result before pushing main.
- Do not commit `HANDOFF.md`, media, logs, or machine configs (`config/valid.mac.json`, `config/valid.dev.json`, `config/generator_text.json`).
- Report plainly what was and was not tested; hardware behaviour is unproven until run on the card.

## State (2026-12-20)
- Main includes PRs 1 to 51. Mac and CI pass; nothing has run on the card yet. First hardware day is 2026-12-21.
- Done: decoders, live loop, calibration store (K_cal), web UI, generator and loopback, DeckLink binding (mock-tested), 2110 diagnostics, transport timing, Glass (QR) reader, dual inputs, fewer-than-16-channel input.
- Unproven on hardware: RTP timestamp meaning, PTP margin unit, capture latency, format change handling, output genlock. See `docs/WINDOWS_DEPLOYMENT.md` section 9.
- No `valid calibrate` command yet; K_cal is entered by hand in `calibration.json`.

## Running it
- Loopback: `build/cpp/valid run --config config/valid.loopback.example.json`, open http://127.0.0.1:8080/. Use another port (8081) for dev runs when the appliance task is running.
- Only one program can hold a DeckLink input; stop the `valid` scheduled task before a dev run on the card.
- Generator offsets and preview settings reset on restart.

## Layout
`cpp/src` (library and service), `cpp/include/valid`, `cpp/app/main.cpp` (CLI), `cpp/web` (UI), `cpp/tests`, `docs/profiles` (signal profiles), `deploy/windows` (setup scripts).

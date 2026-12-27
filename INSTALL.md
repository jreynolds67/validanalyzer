# Install and run

The product is one C++20 program, `valid` (in `cpp/`): the measurement
service with its built-in web UI, DeckLink capture and generator playout,
file analysis and the generator. **Windows is the appliance target** (spec
§5.1). macOS is the development and test platform. Linux builds and passes
the tests too.

The retired Python code is kept, frozen, in `python_deprecated/`. It is only
needed to export the C++ acceptance vectors (see "Tests" below) and for the
old offline file tools. It is not part of the appliance.

## What you need

| | Windows | macOS | Linux |
|---|---|---|---|
| Compiler | Visual Studio 2022 or 2026 Build Tools, "Desktop development with C++" (includes CMake) | Xcode command-line tools (Apple clang) + CMake | GCC 11+ or Clang 14+, CMake ≥ 3.20 |
| ffmpeg / ffprobe on PATH | `winget install -e --id Gyan.FFmpeg` | `brew install ffmpeg` | `apt install ffmpeg` |
| DeckLink | Desktop Video (pin the version, below) | Desktop Video, optional | Desktop Video, optional |
| Python 3.10+ (tests only) | `winget install -e --id Python.Python.3.12` | `brew install python` | `apt install python3-venv` |

`valid` needs ffmpeg for every file input: `valid run` with a file,
`valid analyze` and `valid generate`. DeckLink capture and the in-app
generator loopback do not.

The DeckLink SDK headers are vendored in `cpp/third_party/decklink` (see
its README for the licence), so nothing else is needed to build the card
binding. Without Desktop Video installed, `valid devices` reports "no
DeckLink driver" and lists only the software mock card.

## Build

```sh
git clone https://github.com/jreynolds67/validanalyzer.git
cd validanalyzer
cmake -S cpp -B build/cpp -DCMAKE_BUILD_TYPE=Release
cmake --build build/cpp --config Release -j
```

On Windows, run this from the "Developer PowerShell" of Visual Studio (a
plain PowerShell has no `cmake`); the binary is
`build\cpp\Release\valid.exe`. The DeckLink binding is built by default on
Windows. Elsewhere, add `-DVALID_DECKLINK=ON` to build it.

## Run

```sh
build/cpp/valid run --config config/valid.loopback.example.json   # generator looped into the reader
# then open http://127.0.0.1:8080/
build/cpp/valid run --config config/valid.example.json            # a file input (edit the path)
build/cpp/valid run --config config/valid.decklink-mock.example.json  # generator -> mock card -> reader
build/cpp/valid analyze media/valid_ref_720p5994.mov --log         # one recording, summary
build/cpp/valid generate --offset-ms 12.5 out.mov                 # render the generator signal
build/cpp/valid devices                                           # DeckLink devices
build/cpp/valid --help
```

The README describes every command and config setting. Keep a local config
(for example `config/valid.mac.json`, git-ignored) for machine-specific
paths such as `generator.fonts_dir`.

The web UI binds to `127.0.0.1` by default. Set `web.host` to `0.0.0.0` to
reach it from the plant network: every browser there can then change the
settings, except the generator's, which have a password chosen in
Settings › Generator (see the README).

## Tests

The vector tests compare the C++ decoders with the frozen Python reference.
Export the vectors once (and again after a profile change):

```sh
python3 -m venv .venv && source .venv/bin/activate   # Windows: .\.venv\Scripts\Activate.ps1
pip install numpy scipy
python python_deprecated/tests/export_vectors.py     # -> build/vectors
```

Then:

```sh
ctest --test-dir build/cpp -C Release --output-on-failure
```

The tests need `ffmpeg` and `curl` on PATH. Tests that need the reference
media (`live_frames_*`, `phone_*` and part of `service`) skip when `media/`
is missing; vector tests skip when `build/vectors` is missing. CI
(`.github/workflows/ctest.yml`) runs the whole suite on Linux and Windows
without media. **Run it with media before merging anything that changes
decoding or analysis.**

## Reference media

`media/` is git-ignored: the 720p reference is about 336 MB. Copy the files
in separately:

- `valid_ref_720p5994.mov`: the 720p59.94 VALID8 reference (vector export,
  `live_frames_*`)
- `VALID 1080P 16 channels.mov` and `... prores.mov`: 1080p re-renders
- `phone_ref.mov`, `Phone through camera.mov`: recordings of the phone app
  (`phone_ref`, `phone_camera`)

## Windows appliance setup

**Windows 10/11 IoT Enterprise LTSC** if you can license it (no feature
updates, ten-year servicing), otherwise Windows 11 Pro. Either way:

- **Windows Update:** defer feature updates, and set a maintenance window
  so that a restart never lands mid-measurement. The settings below survive a
  restart, but a feature update can reset them, so check them after one.
- **Power plan:** High (or Ultimate) Performance. Never sleep, and never turn
  off the PCIe link.
- **SysMain: turn it off** (Services › SysMain › Startup type *Disabled*,
  then *Stop*). Every 15 minutes its memory work slows the copies to the card,
  and with two inputs that tears the received sound. With it off, an hour ran
  clean (`docs/FINDINGS.md` 6.8).
- **Fast Startup: turn it off** (Power Options › Choose what the power buttons
  do). With it, Windows carries its up time through a shut down, and VALID's
  wait after a PC start (README, `startup`) does not happen.
- **Defender:** exclude the program, log and Blackmagic folders from
  real-time scanning. Scheduled scans have not been tested beside a running
  card.
- **Nothing heavy beside it.** Builds, the test suite or another capture
  program on the same PC cost VALID frames and sound. Stop VALID before
  building or testing there.
- **Desktop Video:** 16.6 is the version everything here was measured with.
  Install it from Blackmagic, then **pin the version** (spec §13). §8.1
  requires recalibration after any driver change, so record the version with
  each stored K_cal.
- **ST 2110 (DeckLink IP):** network, PTP and stream (SDP/NMOS) setup belongs
  to the driver (*Blackmagic Desktop Video Setup*), not to VALID. Check that
  **every audio channel you need arrives on the input**.
- **PTP:** the card locks only if two of its settings match the network, the
  **domain** and the **announce interval**. On the first appliance both differed
  from the network's, and the card never locked until they were changed.
  Desktop Video Setup 16.6 showed no field for the domain; it was set through
  the driver (SDK). Both settings survive a restart. The web page's 2110 line shows the
  lock.

### Start at boot and restart on failure

`valid run` keeps going through most faults on its own: a DeckLink input
that is missing at start or fails mid-run is re-opened every 5 s (the UI
shows NO_INPUT with the reason), a stalled input shows NO_INPUT within
2 s, and the log file rotates daily (see below). A crash or a killed
process still needs the OS to start it again. On Windows, use Task
Scheduler (it needs no extra software):

1. *Create Task…*, name it `valid`. Select **Run whether user is logged on
   or not** and **Run with highest privileges**.
2. *Triggers*: **At startup**, and a second one, **On a schedule**, **One
   time** with a start in the past, **Repeat task every 1 minute**,
   **Indefinitely**. The second brings VALID back after a crash.
3. *Actions*: **Start a program**. Program `C:\valid\valid.exe`, arguments
   `run --config C:\valid\config\valid.json`, start in `C:\valid`.
4. *Settings*: tick **If the task fails, restart every 1 minute**, attempts
   **999**; untick **Stop the task if it runs longer than**; set **If the
   task is already running** to **Do not start a new instance**.

Task Scheduler gives a task below-normal priority, which can drop frames
under load. Set it to normal in PowerShell (as administrator):

```powershell
$t = Get-ScheduledTask valid; $t.Settings.Priority = 4; Set-ScheduledTask -InputObject $t
```

Only one `valid run` can run at a time on a Windows PC. A second one, from
any folder, says so and exits with code 3; the running one is not affected.

The restart setting in step 4 covers a task that could not be started. On
the Dell PC (Windows 10) it did not bring VALID back after its process was
killed; the one-minute trigger did (Dec 22). To stop VALID on purpose,
**Disable** the task first, then **End** it.

**Live log window.** VALID started this way has no window of its own.
`cpp/tools/valid-live-log.ps1` follows the log file and prints it as readable
lines: a summary every 10 s, events, errors and channel changes. Copy it to
`C:\valid\live-log.ps1` and put a shortcut in the Startup folder
(`shell:startup`) to open it at sign-in:

```
powershell -NoProfile -ExecutionPolicy Bypass -File C:\valid\live-log.ps1 -Log C:\valid\logs\valid.jsonl
```

`-Log` must name the same file as `log.file` in the configuration; without it
the script follows `C:\valid\logs\valid-loopback.jsonl`, the log of the
loopback example. Closing the window does not stop VALID.

`valid run` exits with code 0 only when asked to stop (or when a file input
ends); any other exit is a failure. On a Mac or Linux bench, launchd
(`KeepAlive`) or systemd (`Restart=always`, `RestartSec=5`) do the same.

### Log files

`log.file` (e.g. `logs/valid.jsonl`) is the live file. At the first line of
each new UTC day, or past `log.max_file_mb` (default 256), it is renamed to
`valid-YYYY-MM-DD.jsonl` and a new one started; rotated files older than
`log.retention_days` (default 30; 0 keeps all) are deleted. A busy 16
channel input writes about 160 MB a day. If the log cannot be written (a
full disk), the UI's event list and every status line say so
(`log_error`), and writing resumes by itself once there is room.

Offsets are taken from the card's hardware timestamps, never from the PC
clock (spec §5.4), so an ordinary delay in Windows does not move a reading. A
long one can still do harm on the DeckLink IP HD Optical: a late callback
loses a frame of sound, and a slow picture copy can put received sound out of
place (`docs/FINDINGS.md` 6.8, 6.12 and 6.13). VALID guards against both, but the
settings above are what keeps them rare.

## Status of live capture

DeckLink capture and playout are tested end to end through the software
mock card, and CI compiles the SDK binding on Windows and macOS. They have
run on a DeckLink IP HD Optical (Desktop Video 16.6) since
2026-12-23: a plant ST 2110 source in, and the generator looped from the
card's output to its input. That card refused 40 and 60
frames queued ahead at 1080p59.94 and 30 in 1080i, so `valid` queues at most
half a second whatever `preroll_frames` says. Calibration (`K_cal`) has
not been measured yet, so the UI shows readings as UNCAL: each row shows its
channel's raw reading, which includes the card's own offset (0.73 to 0.79 ms
from output to input, about 0.64 ms of it on the input; `docs/FINDINGS.md`
6.11).

## Retired Python tools (optional)

The old file workbench still works for reproducing earlier measurements:

```sh
pip install -e ./python_deprecated -e "./python_deprecated/filemode[gui]"
python python_deprecated/tests/test_offset_recovery.py               # ~2 min, synthetic
python python_deprecated/filemode/tests/test_profile_consistency.py  # needs media/
```

Run its commands (`valid-analyze`, `valid-synth`, `valid-characterize`,
`valid-gui`) after that install, or as `python -m filemode.<name>` from
`python_deprecated/`. The desktop GUI is retired, and the web UI replaces it.

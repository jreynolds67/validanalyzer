# Install and run

**Windows is the appliance target** (spec §5.1 — Linux was dropped after
DeckLink IP / ST 2110 networking trouble). macOS is a development and
test platform. Linux still works and is kept below as a secondary path.

## What gets installed

The project is two installs from one clone:

- **Core** (`pip install -e ./python_deprecated`): the analyzer itself — decoder, timing,
  profiles. It has no front-end yet; the DeckLink live app is next (spec M1).
- **filemode** (`pip install -e ./python_deprecated/filemode`, optional): the offline file
  tools — `valid-gui`, `valid-analyze`, `valid-characterize`,
  `valid-synth`. Needs ffmpeg. Install it for work on recordings or
  synthetic files; a DeckLink-only appliance can leave it out.

The ffmpeg prerequisite below applies only to filemode.

## Windows (appliance)

### Which Windows

**Windows 10/11 IoT Enterprise LTSC** if you can license it: no feature
updates, no bundled consumer apps, ten-year servicing. **Windows 11 Pro**
is fine otherwise. Either way, configure it as an appliance:

- **Windows Update:** defer feature updates; set Active Hours / a
  maintenance window so a restart never lands mid-measurement.
- **Power plan:** High Performance (or Ultimate Performance); never
  sleep, never turn off the PCIe link.
- **Defender:** add real-time-scan exclusions for the project folder and
  any recording/media folder. A scan stalling disk I/O mid-capture is the
  most likely source of dropped frames.
- **Desktop Video:** install from Blackmagic, then **pin the version**
  (spec §13; §8.1 requires recalibration after any driver change). Record
  the version alongside each stored K_cal.
- **ST 2110 (DeckLink IP):** network, PTP and stream (SDP/NMOS) setup
  lives in *Blackmagic Desktop Video Setup*, not in this software. Confirm
  there that **all 16 audio channels arrive on one input**, as over SDI.

Timing accuracy does not depend on Windows being real-time: every offset
comes from the card's hardware timestamps, never the PC clock (spec §5.4).

### Prerequisites

In PowerShell:

```powershell
winget install -e --id Python.Python.3.12
winget install -e --id Gyan.FFmpeg
winget install -e --id Git.Git
```

Open a **new** terminal so PATH picks them up, then verify:

```powershell
python --version           # 3.10 or newer
ffmpeg -version
ffprobe -version
```

No extra Qt libraries are needed — the PySide6 wheel bundles Qt.

### Install

```powershell
git clone https://github.com/<your-org>/valid-analyzer.git
cd valid-analyzer

python -m venv .venv
.\.venv\Scripts\Activate.ps1

python -m pip install --upgrade pip
pip install -e ./python_deprecated
pip install -e "./python_deprecated/filemode[gui]"     # optional offline file tools + GUI
```

If PowerShell refuses to run `Activate.ps1` ("running scripts is disabled
on this system"), allow local scripts for your user once:

```powershell
Set-ExecutionPolicy -Scope CurrentUser RemoteSigned
```

Or skip activation and call the venv directly:
`.\.venv\Scripts\valid-gui.exe`, `.\.venv\Scripts\python.exe -m filemode.gui`.

Note the double quotes in `".[gui]"` — PowerShell and cmd do not treat
single quotes the way a POSIX shell does.

### Verify

```powershell
valid-synth --offset-ms 0    --cycles 2 $env:TEMP\a.mov
valid-synth --offset-ms 12.5 --cycles 2 $env:TEMP\b.mov
valid-analyze compare $env:TEMP\a.mov $env:TEMP\b.mov --expect-delta-ms 12.5   # ~0 ms
valid-gui
```

Self-tests:

```powershell
python python_deprecated\tests\test_offset_recovery.py
python python_deprecated\filemode\tests\test_file_mode.py
python python_deprecated\filemode\tests\test_profile_consistency.py   # needs media\valid_ref_720p5994.mov
```

### C++ core (the appliance)

The appliance is the C++ application in `cpp/` (spec §5.2c); the Python
install above is the frozen reference and offline toolkit. To build the core
and its tests, install Visual Studio 2022 Build Tools with the "Desktop
development with C++" workload (includes CMake), then from a
"Developer PowerShell for VS 2022":

```powershell
python python_deprecated\tests\export_vectors.py                 # reference vectors -> build\vectors
cmake -S cpp -B build\cpp
cmake --build build\cpp --config Release
ctest --test-dir build\cpp -C Release --output-on-failure
```

Not yet verified on Windows — the code is standard C++20 with no
dependencies and builds warning-free with Apple clang; MSVC is the next
check.

### Reference media

`media\` is not in git. Copy `valid_ref_720p5994.mov` in from a share or
USB drive; nothing needs it except reproducing the characterization
numbers and `test_profile_consistency.py`.

## macOS (development and testing)

The project is developed and tested on macOS, so it runs there with
no porting — useful for testing before hardware and an appliance exist. The
only thing macOS cannot do is live DeckLink capture (unwritten everywhere,
not a platform limit).

```sh
brew install python ffmpeg git

git clone https://github.com/<your-org>/valid-analyzer.git
cd valid-analyzer
python3 -m venv .venv && source .venv/bin/activate
pip install -e ./python_deprecated
pip install -e './python_deprecated/filemode[gui]'     # optional offline file tools + GUI
```

No system Qt libraries to install — the PySide6 wheel bundles Qt on macOS.
Verify:

```sh
valid-synth --offset-ms 0    --cycles 2 /tmp/a.mov
valid-synth --offset-ms 12.5 --cycles 2 /tmp/b.mov
valid-analyze compare /tmp/a.mov /tmp/b.mov --expect-delta-ms 12.5   # ~0 ms
valid-gui                                                             # native window
```

## Linux (secondary)

### Which distro

**Ubuntu Server LTS — 24.04, or 22.04 if you want the more heavily trodden
path.** The reason is the DeckLink card, not this software, which will run
on anything with Python 3.10+ and ffmpeg.

Blackmagic ships Desktop Video as a native `.deb` for Ubuntu/Debian and a
native `.rpm` for RHEL/Fedora. Either family works, but Ubuntu LTS is what
most DeckLink deployments run, so it is where you will find matching
forum answers when something misbehaves.

Two things matter more than the distro choice:

- **Desktop Video builds a kernel module.** A kernel upgrade can break
  capture until the module rebuilds. Hold the kernel on the appliance, or
  at minimum verify capture after every kernel update.
- **Pin the Desktop Video version.** Spec §13 requires this, and §8.1
  requires re-running calibration after any driver update — DeckLink
  timestamp semantics have shifted between driver releases, and K_cal
  absorbs exactly those semantics. Record the driver version alongside
  each stored K_cal.

Use Ubuntu **Server** plus a minimal desktop rather than a full desktop
spin: fewer background services touching the audio stack, and nothing
competing for the capture card. The GUI needs a desktop session; the CLI
does not.

RHEL/Rocky 9 is a reasonable alternative if that is your house standard.
Avoid rolling releases (Arch, Fedora Rawhide) for an appliance — the
kernel moves under the driver.


### Prerequisites

```sh
sudo apt update
sudo apt install -y git python3 python3-venv python3-pip ffmpeg
```

`ffmpeg` must provide both `ffmpeg` and `ffprobe`; the Ubuntu package
does. Verify:

```sh
ffmpeg -version | head -1
ffprobe -version | head -1
python3 --version          # needs 3.10 or newer
```

For the **GUI**, Qt needs some system libraries that a minimal or server
install will not have:

```sh
sudo apt install -y \
  libgl1 libegl1 libxkbcommon-x11-0 libxcb-cursor0 libxcb-icccm4 \
  libxcb-image0 libxcb-keysyms1 libxcb-randr0 libxcb-render-util0 \
  libxcb-shape0 libxcb-xinerama0 libdbus-1-3 libfontconfig1
```

Skip that block on a headless box — nothing in the measurement path
imports Qt.

### Install

```sh
git clone https://github.com/<your-org>/valid-analyzer.git
cd valid-analyzer

python3 -m venv .venv
source .venv/bin/activate

pip install --upgrade pip
pip install -e ./python_deprecated
pip install -e './python_deprecated/filemode[gui]'     # optional offline file tools + GUI
```

Install **editable, from a clone** (`-e`). The tool reads source profiles
from `docs/profiles/` and the reference media from `media/`, both of which
live in the working tree rather than being packaged.

Verify:

```sh
valid-analyze --help
valid-characterize --help
valid-synth --help
```

### Reference media is not in the repository

`media/` is git-ignored — the production reference is ~336 MB and does not
belong in version control. Copy it across separately:

```sh
mkdir -p media
scp you@mac:~/Documents/ValidAnalyzer/media/valid_ref_720p5994.mov media/
```

Nothing needs it except reproducing the characterization numbers; you can
generate your own test material instead (below).

## Run (all platforms; examples use POSIX paths)

### GUI

```sh
valid-gui                                    # then open or drag in a file
valid-gui media/valid_ref_720p5994.mov
```

Needs a desktop session. Over SSH, `ssh -X` works but is slow — the
preview ships whole frames. Prefer running it on the appliance's own
display, or use the CLI remotely.

### CLI

```sh
# Measure a file. Always pass --profile: see README.
valid-analyze analyze media/valid_ref_720p5994.mov \
    --profile docs/profiles/valid8_720p5994.json

# Differential validation between two files with known baked-in offsets
valid-analyze compare a.mov b.mov --expect-delta-ms 19.8
```

### Generate test material

No reference file needed — synthesize files with a known A/V offset baked
in, then measure them back:

```sh
valid-synth --offset-ms 0    --cycles 3 /tmp/a.mov
valid-synth --offset-ms 19.8 --cycles 3 /tmp/b.mov
valid-analyze compare /tmp/a.mov /tmp/b.mov --expect-delta-ms 19.8
```

Expect an error well under 0.1 ms. This is the quickest end-to-end check
that an install is sound, and it needs nothing but the repository.

### Self-test

```sh
python python_deprecated/tests/test_offset_recovery.py     # ~2 min, synthetic only
python python_deprecated/filemode/tests/test_file_mode.py  # slower, renders video
python python_deprecated/filemode/tests/test_profile_consistency.py   # needs media/
```

## Expected results

On the production reference, with the supplied profile:

```
Median +0.4627 ms   spread 116 us   n=16
```

All 16 channels `LOCKED`, cycle period 4.004000 s, 5 flash events. If you
see that, the install is correct.

## Troubleshooting

**`qt.qpa.plugin: could not load the Qt platform plugin "xcb"`** — the
system libraries above are missing. Re-run that apt block. To see which
library is absent:

```sh
QT_DEBUG_PLUGINS=1 valid-gui 2>&1 | grep -i "cannot open"
```

**`ffprobe failed` / `ffmpeg audio decode failed`** — ffmpeg is missing or
too old, or the file has no audio track. Check `ffprobe yourfile.mov`.

**Every channel reads `NO_TONE`** — the file's audio is not a VALID/GLITS
sequence, or the tones sit outside the profile's frequency table.
`valid-characterize audio yourfile.mov` will show what is actually there.

**Reading is stable but "wrong" by a constant** — expected. Offsets are
raw and uncalibrated; a file source cannot observe capture-path skew
(spec §5.2a). Compare two files differentially rather than trusting one
absolute value.

**Warning: "Hand fit RMS … exceeds the 1.0° target"** — should not appear
on clean signal (the reference fits at ~0.22°). If it does, check the
GUI overlay: the green tracked hand should sit on the wheel's leading edge.

## Not yet supported (any platform)

Live DeckLink capture. Everything here is **file input mode** (spec
§5.2a). The capture layer (spec M1) is unwritten and waits on hardware.
Installing Desktop Video now does nothing for this tool yet — but do
install it when the card arrives, so the driver version can be pinned and
recorded before any calibration is attempted.

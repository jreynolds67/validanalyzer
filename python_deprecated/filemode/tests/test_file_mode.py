"""File input mode round trip (spec section 5.2a).

Renders VALID files with deliberately baked-in A/V offsets, then measures
them back through the file source. This exercises the whole path a live
capture will use except the DeckLink itself, including the ffmpeg decode
and the clean-aperture handling that silently shifted coordinates before.

Validation is DIFFERENTIAL. Both files carry the same constant decoder
bias and the same intrinsic A/V relationship, so differencing cancels
everything K_cal would absorb on real hardware and isolates the property
that matters: whether a change in offset is tracked correctly. Judging one
absolute reading against its baked-in value instead would conflate bias
with error and fail a decoder that is working perfectly.

Slow (renders video); run explicitly.
"""

from __future__ import annotations

import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))

ROOT = Path(__file__).resolve().parents[2]  # python_deprecated/: `-m filemode.*` runs from here
# The interpreter running this test, so it works in any venv layout
# (.venv/bin on Linux/macOS, .venv\\Scripts on Windows).
PY = sys.executable

OFFSET_A = -7.3
OFFSET_B = 12.5
TOLERANCE_MS = 0.1


def _render(path: Path, offset_ms: float) -> None:
    subprocess.run(
        [PY, "-m", "filemode.synth", "--offset-ms", str(offset_ms),
         "--cycles", "3", str(path)],
        cwd=ROOT, check=True, capture_output=True,
    )


def test_file_mode_differential():
    with tempfile.TemporaryDirectory() as tmp:
        a, b = Path(tmp) / "a.mov", Path(tmp) / "b.mov"
        _render(a, OFFSET_A)
        _render(b, OFFSET_B)
        result = subprocess.run(
            [PY, "-m", "filemode.decode", "compare", str(a), str(b),
             "--expect-delta-ms", str(OFFSET_B - OFFSET_A),
             "--tolerance-ms", str(TOLERANCE_MS)],
            cwd=ROOT, capture_output=True, text=True,
        )
        assert result.returncode == 0, result.stdout + result.stderr


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        a, b = Path(tmp) / "a.mov", Path(tmp) / "b.mov"
        print(f"rendering {OFFSET_A:+} ms and {OFFSET_B:+} ms ...")
        _render(a, OFFSET_A)
        _render(b, OFFSET_B)
        subprocess.run(
            [PY, "-m", "filemode.decode", "compare", str(a), str(b),
             "--expect-delta-ms", str(OFFSET_B - OFFSET_A)],
            cwd=ROOT,
        )

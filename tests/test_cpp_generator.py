"""C++ generator (src/generator, spec section 15) against the Python
reference decoder.

Builds the C++ tree with CMake, renders two files with different
deliberate offsets, and requires the decoder to recover the difference to
+/- 0.1 ms -- the same differential criterion as test_file_mode.py, for
the same reason (an absolute reading carries the decoder's own bias).

Also checks that the RP 198 checkfield survives the file round trip
bit-exactly, which is the whole point of a pathological background.

Slow (builds and renders video); run explicitly. Skipped when cmake or a
C++ compiler is unavailable.
"""

from __future__ import annotations

import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

import numpy as np
import pytest

ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / "build"
GEN = BUILD / "src" / "app" / "valid-gen"

OFFSET_A = -7.3
OFFSET_B = 12.5
TOLERANCE_MS = 0.1


def _build() -> Path:
    if shutil.which("cmake") is None:
        pytest.skip("cmake not available")
    subprocess.run(["cmake", "-S", str(ROOT), "-B", str(BUILD),
                    "-DCMAKE_BUILD_TYPE=Release"],
                   check=True, capture_output=True)
    subprocess.run(["cmake", "--build", str(BUILD), "--parallel"],
                   check=True, capture_output=True)
    return GEN


def _render(gen: Path, path: Path, *args: str) -> None:
    subprocess.run([str(gen), "--quiet", *args, str(path)],
                   check=True, capture_output=True)


def test_cpp_unit_tests():
    _build()
    result = subprocess.run([str(BUILD / "tests" / "cpp" / "test_generator")],
                            capture_output=True, text=True)
    assert result.returncode == 0, result.stdout + result.stderr


def test_cpp_generator_offset_round_trip():
    gen = _build()
    with tempfile.TemporaryDirectory() as tmp:
        a, b = Path(tmp) / "a.mov", Path(tmp) / "b.mov"
        _render(gen, a, "--offset-ms", str(OFFSET_A))
        _render(gen, b, "--offset-ms", str(OFFSET_B))
        result = subprocess.run(
            [sys.executable, "-m", "tools.decode", "compare", str(a), str(b),
             "--expect-delta-ms", str(OFFSET_B - OFFSET_A),
             "--tolerance-ms", str(TOLERANCE_MS)],
            cwd=ROOT, capture_output=True, text=True,
        )
        assert result.returncode == 0, result.stdout + result.stderr


def test_cpp_generator_checkfield_bit_exact():
    gen = _build()
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "c.mov"
        _render(gen, path, "--cycles", "1")
        raw = subprocess.run(
            ["ffmpeg", "-v", "error", "-i", str(path), "-frames:v", "1",
             "-f", "rawvideo", "-pix_fmt", "yuv422p10le", "-"],
            check=True, capture_output=True,
        ).stdout
    w, h = 1280, 720
    words = np.frombuffer(raw, dtype="<u2")
    y = words[: w * h].reshape(h, w)
    cb = words[w * h : w * h + w * h // 2].reshape(h, w // 2)
    cr = words[w * h + w * h // 2 :].reshape(h, w // 2)
    # Right-hand strip, clear of the clock and the default (no-font) idents.
    assert np.all(y[: h // 2, 1000:] == 0x198)
    assert np.all(cb[: h // 2, 500:] == 0x300) and np.all(cr[: h // 2, 500:] == 0x300)
    assert np.all(y[h // 2 :, 1000:] == 0x110)
    assert np.all(cb[h // 2 :, 500:] == 0x200) and np.all(cr[h // 2 :, 500:] == 0x200)

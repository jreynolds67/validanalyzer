"""Gap-start edge estimator must not depend on carrier phase (spec 6.4).

The VALID gate is a hard mute at whatever phase the carrier has reached:
left legs mute at a zero crossing, right legs mid-cycle (FINDINGS.md
section 2). An estimator whose error depends on that phase reads left and
right legs differently; this was the cause of the ~0.14 ms inter-channel
spread. Each edge here has an exactly known position, at random carrier
phase and random fractional delay (as a resampler or delay line would
produce downstream of the generator).

Run directly:  ./.venv/bin/python tests/test_gap_edge.py
"""

from __future__ import annotations

import sys
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from tools.decode.pipeline import fit_gap_start, refine_gap_start  # noqa: E402
from tests.support.valid_signal import fractional_delay  # noqa: E402

FS = 48000
# The two carrier families: ~440 Hz and ~1 kHz.
FREQS = [432.5674, 1013.986]


def _edge_errors_us(f0: float, n: int, noise_dbfs: float | None, seed: int):
    rng = np.random.default_rng(seed)
    errors = []
    for k in range(n):
        n0 = 6000
        phase = rng.uniform(0.0, 2.0 * np.pi)
        delay = rng.uniform(-3.0, 3.0) if k % 2 else 0.0
        idx = np.arange(12000)
        x = 0.1 * np.sin(2 * np.pi * f0 / FS * (idx - n0) + phase) * (idx < n0)
        if delay:
            x = fractional_delay(x, delay)
        if noise_dbfs is not None:
            x = x + rng.normal(0.0, 10 ** (noise_dbfs / 20.0), x.size)
        truth = (n0 - 0.5 + delay) / FS
        # Coarse start anywhere within +/-1 ms, as the envelope gives.
        coarse = truth + rng.uniform(-1e-3, 1e-3)
        t = fit_gap_start(x, FS, refine_gap_start(x, FS, coarse, f0), f0)
        errors.append((t - truth) * 1e6)
    return np.array(errors)


def test_clean_edges_exact_at_any_phase():
    for f0 in FREQS:
        err = _edge_errors_us(f0, 60, None, seed=1)
        assert np.abs(err).max() < 0.05, f"{f0} Hz: worst {np.abs(err).max():.3f} us"


def test_edges_with_noise():
    # -100 dBFS noise under a -20 dBFS tone: sub-microsecond.
    for f0 in FREQS:
        err = _edge_errors_us(f0, 60, -100.0, seed=2)
        assert np.abs(err).max() < 1.0, f"{f0} Hz: worst {np.abs(err).max():.3f} us"


if __name__ == "__main__":
    for noise in (None, -100.0, -80.0):
        for f0 in FREQS:
            err = _edge_errors_us(f0, 100, noise, seed=3)
            print(f"noise {str(noise):>6} dBFS  f0 {f0:9.4f}  mean {err.mean():+.3f}  "
                  f"rms {err.std():.3f}  worst {np.abs(err).max():.3f} us")

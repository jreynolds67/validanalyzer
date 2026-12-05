"""M3 exit criterion: recover a known injected A/V offset.

Spec section 12 requires a synthetic offset to be recovered to +/- 0.1 ms.
This is the only test that can falsify the pipeline -- the reference
recording establishes what the signal is, but its true offset is unknown,
so every measurement against it is self-consistent by construction.

Two quantities are reported separately, because they are not the same
thing and only one of them is an accuracy claim:

  * constant bias  -- identical across all injected offsets. On real
    hardware this is exactly what K_cal absorbs (spec 8.1), so it does not
    limit accuracy. Here it is nonzero because the synthetic video's
    epoch convention and the decoder's event angle need not agree.
  * linearity residual -- the error *after* removing that bias. This is
    the real accuracy figure and what the 0.1 ms criterion applies to.

Run directly:  ./.venv/bin/python tests/test_offset_recovery.py
"""

from __future__ import annotations

import sys
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from tools.decode import pipeline  # noqa: E402
from tests.support.valid_signal import SynthConfig, synth_audio, synth_video_array  # noqa: E402


# Deliberately not a whole number of frames, so the epoch falls between
# frame instants and sub-frame interpolation is actually exercised.
EPOCH_PHASE = 0.37

# Deliberately mixes whole-sample and fractional-sample offsets. At 48 kHz
# a value in ms maps to ms*48 samples, so 0.5 / 5 / 20 / 100 are all whole
# sample counts; a test built only from those never exercises sub-sample
# timing, because injection and recovery are both sample-exact and the
# residual is identically zero. The 7.3 / -3.7 / 0.05 cases land between
# samples and are applied by band-limited fractional delay.
INJECTED_MS = [
    0.0, 0.5, -0.5, 5.0, -5.0, 20.0, -20.0, 100.0, -100.0,
    7.3, -3.7, 0.05, -0.05, 16.6833,
]

# Channels used for the offset sweep. One left/right pair from each of two
# frequency families is enough to exercise both leg types and both carrier
# ranges; all 16 are checked once, separately.
SWEEP_CHANNELS = [1, 2, 3, 4]

# Linearity: the M3 exit criterion from spec section 12.
TOLERANCE_MS = 0.1

# Inter-channel agreement is held to a looser bound than linearity, on
# purpose. Measured spread is ~0.14 ms and is a fixed per-channel bias, not
# drift: left legs read ~53 us earlier than right legs (right-leg epochs
# average the intra-cycle offset across gaps, so they are quieter), and the
# residual per-channel scatter does not track carrier frequency. That sits
# within spec section 10's +/-0.05 ms audio-edge budget about the mean and
# far inside the +/-1 ms accuracy claim, but it is above the 0.1 ms display
# resolution -- so adjacent channels can differ in the last displayed
# digit. Recorded here rather than hidden behind a loose assertion.
INTER_CHANNEL_TOLERANCE_MS = 0.20


def _video_epochs_once(cfg: SynthConfig, method: str):
    frames = synth_video_array(cfg)
    flash, geometry = pipeline.video_epochs(frames, cfg.fps)
    if method == "flash":
        return flash
    period = float(np.median(np.diff(flash))) if len(flash) > 1 else cfg.cycle_period_s
    hand, _rate, _rms = pipeline.hand_epochs(frames, cfg.fps, period, geometry=geometry)
    return hand or flash


def _measure(samples, fs, v_epochs, channels, period):
    """Median offset in ms across the given channels."""
    half = period / 2.0
    per_channel = []
    for ch in channels:
        epochs, _leg, _f0 = pipeline.audio_epochs(samples, fs, ch)
        deltas = []
        for a in epochs:
            nearest = min(v_epochs, key=lambda v: abs(a - v))
            if abs(a - nearest) <= half:
                deltas.append(a - nearest)
        if deltas:
            per_channel.append(float(np.median(deltas)) * 1000.0)
    return float(np.median(per_channel)) if per_channel else None, per_channel


def run(method: str = "hand", verbose: bool = True):
    cfg = SynthConfig(n_cycles=3)
    cfg.first_epoch_s = 1.0 + EPOCH_PHASE * cfg.frame_period_s

    v_epochs = _video_epochs_once(cfg, method)
    assert v_epochs, f"{method}: no video epochs detected"

    measured = []
    for injected in INJECTED_MS:
        samples = synth_audio(cfg, offset_ms=injected)
        value, _ = _measure(
            samples, cfg.sample_rate, v_epochs, SWEEP_CHANNELS, cfg.cycle_period_s
        )
        assert value is not None, f"{method}: no measurement at {injected} ms"
        measured.append(value)

    injected = np.array(INJECTED_MS)
    measured = np.array(measured)
    error = measured - injected
    bias = float(np.median(error))
    residual = error - bias

    if verbose:
        print(f"\n=== method: {method} ===")
        print(f"{'injected ms':>12} {'measured ms':>13} {'error':>9} {'resid':>9}")
        for i, m, e, r in zip(injected, measured, error, residual):
            print(f"{i:>12.1f} {m:>13.4f} {e:>+9.4f} {r:>+9.4f}")
        print(f"  constant bias        {bias:+.4f} ms   (K_cal absorbs this)")
        print(f"  linearity residual   max |err| {np.abs(residual).max():.4f} ms, "
              f"rms {np.sqrt((residual**2).mean()):.4f} ms")

    return float(np.abs(residual).max())


def test_hand_method_recovers_offsets():
    worst = run("hand", verbose=False)
    assert worst <= TOLERANCE_MS, f"hand method worst residual {worst:.4f} ms"


def test_all_channels_agree():
    """All 16 channels must report the same offset."""
    cfg = SynthConfig(n_cycles=3)
    cfg.first_epoch_s = 1.0 + EPOCH_PHASE * cfg.frame_period_s
    v_epochs = _video_epochs_once(cfg, "hand")
    samples = synth_audio(cfg, offset_ms=12.5)
    _, per_channel = _measure(
        samples, cfg.sample_rate, v_epochs, list(range(1, 17)), cfg.cycle_period_s
    )
    assert len(per_channel) == 16, f"only {len(per_channel)} channels measured"
    spread = float(np.ptp(per_channel))
    assert spread <= INTER_CHANNEL_TOLERANCE_MS, (
        f"inter-channel spread {spread:.4f} ms"
    )


def sweep_video_phase(method: str, n: int = 11, verbose: bool = True):
    """Video epoch error as the epoch moves across one frame period.

    This is the complement to the linearity sweep, and it is not optional.
    The linearity test holds the video fixed and varies only the audio, so
    any video-epoch error that depends on sub-frame phase shows up there as
    a *constant* and is silently absorbed into the bias. Under that test
    the flash method scores as well as the hand method; swept across phase
    it is an order of magnitude worse. Only this test distinguishes them.
    """
    errors = []
    for k in range(n):
        cfg = SynthConfig(n_cycles=3)
        cfg.first_epoch_s = 1.0 + (k / (n - 1)) * cfg.frame_period_s
        epochs = _video_epochs_once(cfg, method)
        if not epochs:
            continue
        nearest = min(epochs, key=lambda e: abs(e - cfg.first_epoch_s))
        errors.append((nearest - cfg.first_epoch_s) * 1000.0)

    arr = np.array(errors)
    spread = float(np.ptp(arr))
    if verbose:
        frame_ms = SynthConfig().frame_period_s * 1000.0
        print(f"\n=== video epoch vs sub-frame phase: {method} ===")
        print("  errors ms: " + " ".join(f"{e:+.4f}" for e in arr))
        print(f"  mean {arr.mean():+.4f} ms (bias, K_cal absorbs)")
        print(f"  peak-to-peak {spread:.4f} ms = {spread / frame_ms:.4f} frame  "
              f"<-- the accuracy-limiting figure")
    return spread


def test_hand_epoch_is_phase_independent():
    spread = sweep_video_phase("hand", verbose=False)
    assert spread <= TOLERANCE_MS, (
        f"hand video epoch varies {spread:.4f} ms across sub-frame phase"
    )


if __name__ == "__main__":
    worst_hand = run("hand")
    worst_flash = run("flash")

    print("\n--- summary ---")
    print(f"hand  worst linearity residual: {worst_hand:.4f} ms  "
          f"({'PASS' if worst_hand <= TOLERANCE_MS else 'FAIL'} at {TOLERANCE_MS} ms)")
    print(f"flash worst linearity residual: {worst_flash:.4f} ms  "
          f"({'PASS' if worst_flash <= TOLERANCE_MS else 'FAIL'} at {TOLERANCE_MS} ms)")

    cfg = SynthConfig(n_cycles=3)
    cfg.first_epoch_s = 1.0 + EPOCH_PHASE * cfg.frame_period_s
    v_epochs = _video_epochs_once(cfg, "hand")
    samples = synth_audio(cfg, offset_ms=12.5)
    _, per_channel = _measure(
        samples, cfg.sample_rate, v_epochs, list(range(1, 17)), cfg.cycle_period_s
    )
    arr = np.array(per_channel)
    hand_spread = sweep_video_phase("hand")
    flash_spread = sweep_video_phase("flash")
    print(f"\nvideo epoch phase sensitivity: hand {hand_spread:.4f} ms, "
          f"flash {flash_spread:.4f} ms")

    print(f"\nall-16-channel check at +12.5 ms injected:")
    print(f"  median {np.median(arr):+.4f} ms, spread {np.ptp(arr) * 1000:.1f} us, "
          f"n={len(arr)}")

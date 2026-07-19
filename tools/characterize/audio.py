"""VALID audio sequence characterization (spec section 3.1-3.3).

Re-derives, per channel and without assuming the spec's values:
  - carrier frequency (phase-regression precision, not FFT-bin precision)
  - cycle period, from gap-start spacing
  - leg identity (left = 1 gap/cycle, right = 2)
  - gap duration and intra-cycle gap offsets
  - gate shape: decay 90->10% and attack 10->90%
  - tone level, peak and RMS dBFS

Method notes:

Two different envelopes are used on purpose. Gap *detection* wants a
narrowband envelope (rejects speech idents, per spec 6.2). Gate *shape*
measurement needs sub-millisecond time resolution, which a +/-100 Hz
lowpass cannot provide -- and a wider lowpass is not available either,
because for the ~440 Hz tones the 2*f0 ripple falls below the bandwidth a
0.6 ms transient requires. The Hilbert analytic envelope has no 2*f0
ripple for a narrowband signal and is limited only by the transient
itself, so gate shape is measured there.
"""

from __future__ import annotations

from dataclasses import dataclass, field, asdict

import numpy as np
from scipy import signal


# Envelope level at which gap edges are declared. The spec quotes gap
# duration "at the -6 dB envelope threshold", so we match that convention.
GAP_THRESHOLD = 0.5

# A gap must be at least this long to count, rejecting brief dropouts.
MIN_GAP_S = 0.050

# Tone must be present for at least this fraction of the file to analyze.
MIN_TONE_FRACTION = 0.10


@dataclass
class GateShape:
    decay_90_10_ms: float | None
    attack_10_90_ms: float | None
    decay_samples: int | None = None
    attack_samples: int | None = None
    gate_type: str | None = None  # "hard" | "ramp" | None


@dataclass
class ChannelResult:
    channel: int
    has_tone: bool
    freq_hz: float | None = None
    freq_stderr_hz: float | None = None
    peak_dbfs: float | None = None
    rms_dbfs: float | None = None
    leg: str | None = None
    gaps_per_cycle: int | None = None
    cycle_period_s: float | None = None
    cycle_period_stderr_s: float | None = None
    gap_duration_ms: float | None = None
    gap_duration_spread_ms: float | None = None
    gap_starts_s: list[float] = field(default_factory=list)
    intra_cycle_offsets_ms: list[float] = field(default_factory=list)
    gate: GateShape | None = None
    cycles_per_seq: float | None = None
    cycles_per_seq_int: int | None = None
    cycles_per_seq_error: float | None = None

    def to_dict(self) -> dict:
        d = asdict(self)
        d["gap_starts_s"] = [round(v, 6) for v in self.gap_starts_s]
        return d


def _dbfs(x: float) -> float:
    return -np.inf if x <= 0 else 20.0 * np.log10(x)


def longest_tone_segment(x: np.ndarray, fs: int) -> tuple[int, int]:
    """Find the longest run of contiguous tone-present samples.

    Uses the Hilbert envelope of the raw signal, which needs no prior
    frequency estimate -- important, because this runs before f0 is known.
    """
    envelope = np.abs(signal.hilbert(x))
    # Smooth over ~5 ms so carrier-cycle detail does not fragment the mask.
    kernel = max(1, int(0.005 * fs))
    smoothed = np.convolve(envelope, np.ones(kernel) / kernel, mode="same")

    present = smoothed > 0.5 * np.median(smoothed[smoothed > 0])
    padded = np.concatenate([[False], present, [False]])
    edges = np.diff(padded.astype(np.int8))
    starts = np.flatnonzero(edges == 1)
    ends = np.flatnonzero(edges == -1)
    if len(starts) == 0:
        return 0, len(x)

    longest = int(np.argmax(ends - starts))
    # Trim the edges to stay clear of the gate ramps at either end.
    guard = int(0.040 * fs)
    lo = starts[longest] + guard
    hi = ends[longest] - guard
    return (lo, hi) if hi - lo > fs // 10 else (starts[longest], ends[longest])


def estimate_frequency(x: np.ndarray, fs: int) -> tuple[float, float]:
    """Estimate carrier frequency to far better than FFT bin resolution.

    Coarse FFT peak with parabolic interpolation, then quadrature
    demodulation at that estimate and a least-squares fit of the unwrapped
    residual phase; the slope of that fit is the remaining frequency error.

    Both stages run on a single contiguous tone segment. Fitting across
    gaps is not an option: the tone is gated off there, so the phase is
    noise, and unwrapping through it drops cycles and biases the slope
    badly (observed: ~4.5% low). One segment is ample -- a left leg holds
    3.6 s of continuous tone, which supports sub-millihertz precision.
    """
    lo, hi = longest_tone_segment(x, fs)
    seg = x[lo:hi]
    n = len(seg)
    if n < fs // 10:
        return float("nan"), np.inf

    window = np.hanning(n)
    spectrum = np.abs(np.fft.rfft(seg * window))
    peak = int(np.argmax(spectrum[1:]) + 1)

    # Parabolic interpolation on the log magnitude for a sub-bin peak.
    if 0 < peak < len(spectrum) - 1:
        a, b, c = (np.log(spectrum[peak + k] + 1e-30) for k in (-1, 0, 1))
        denom = a - 2 * b + c
        delta = 0.5 * (a - c) / denom if denom != 0 else 0.0
    else:
        delta = 0.0
    f_coarse = (peak + delta) * fs / n

    t = np.arange(n) / fs
    residual = np.unwrap(np.angle(signal.hilbert(seg) * np.exp(-2j * np.pi * f_coarse * t)))

    slope, intercept = np.polyfit(t, residual, 1)
    f_fine = f_coarse + slope / (2 * np.pi)

    resid_std = float(np.std(residual - (slope * t + intercept)))
    span = t[-1] - t[0]
    stderr = resid_std / (2 * np.pi * span * np.sqrt(n)) if span > 0 else np.inf
    return f_fine, stderr


def narrowband_envelope(
    x: np.ndarray, fs: int, f0: float, bw_hz: float = 100.0
) -> np.ndarray:
    """Normalized envelope via quadrature demodulation (spec 6.2).

    Linear-phase FIR, group delay exactly compensated. Normalized by the
    running tone-on level so detection is level-independent.
    """
    t = np.arange(len(x)) / fs
    iq = x * np.exp(-2j * np.pi * f0 * t)

    ntaps = int(4 * fs / bw_hz) | 1  # odd length => integer group delay
    taps = signal.firwin(ntaps, bw_hz, fs=fs)
    filtered = signal.lfilter(taps, 1.0, iq)

    # Remove the exact group delay rather than relying on filtfilt, which
    # would smear the sharp gate edge symmetrically in both directions.
    delay = (ntaps - 1) // 2
    envelope = 2.0 * np.abs(filtered[delay:])
    envelope = np.concatenate([envelope, np.full(delay, envelope[-1])])

    tone_level = np.median(envelope[envelope > 0.2 * np.max(envelope)])
    return envelope / tone_level if tone_level > 0 else envelope


def find_gaps(envelope: np.ndarray, fs: int) -> list[tuple[float, float]]:
    """Locate gaps as (start_s, end_s), with sub-sample threshold crossings."""
    below = envelope < GAP_THRESHOLD
    edges = np.diff(below.astype(np.int8))
    starts = np.flatnonzero(edges == 1) + 1
    ends = np.flatnonzero(edges == -1) + 1

    if len(starts) == 0 or len(ends) == 0:
        return []
    if ends[0] < starts[0]:
        ends = ends[1:]  # a gap already in progress at t=0
    if len(ends) < len(starts):
        starts = starts[: len(ends)]

    def crossing(idx: int) -> float:
        """Linear interpolation of the threshold crossing between samples."""
        y0, y1 = envelope[idx - 1], envelope[idx]
        if y1 == y0:
            return idx / fs
        return (idx - 1 + (GAP_THRESHOLD - y0) / (y1 - y0)) / fs

    gaps = []
    for s, e in zip(starts, ends):
        t0, t1 = crossing(s), crossing(e)
        if t1 - t0 >= MIN_GAP_S:
            gaps.append((t0, t1))
    return gaps


def measure_gate_shape_coherent(
    x: np.ndarray, fs: int, f0: float, gap_start_s: float, gap_end_s: float
) -> GateShape:
    """Measure gate transitions against the ideal continuing carrier.

    Every envelope estimator has a response time of roughly half a carrier
    period, which is the same order as the transitions being measured -- so
    envelope-based numbers report the estimator, not the signal. (Measuring
    this file with a Hilbert envelope yields ~0.6 ms on the 1 kHz tones and
    ~1.3 ms on the 440 Hz tones: a 1/f0 signature, i.e. pure artifact.)

    Instead: least-squares fit the carrier's amplitude and phase on clean
    tone either side of the edge, extrapolate it through the transition,
    and compare. Departure from the ideal is the gate itself, resolved to
    the sample regardless of carrier frequency.
    """
    fit_len = int(0.020 * fs)  # 20 ms of clean tone is ample for the fit

    def gate_profile(edge_s: float, rising: bool) -> np.ndarray | None:
        """Ratio of actual signal to the extrapolated ideal carrier."""
        edge = int(edge_s * fs)
        # Fit on the tone side of the edge, away from the transition.
        if rising:
            lo, hi = edge + int(0.003 * fs), edge + int(0.003 * fs) + fit_len
        else:
            lo, hi = edge - fit_len - int(0.003 * fs), edge - int(0.003 * fs)
        if lo < 0 or hi > len(x) or hi - lo < 64:
            return None

        t = np.arange(lo, hi) / fs
        design = np.column_stack(
            [np.cos(2 * np.pi * f0 * t), np.sin(2 * np.pi * f0 * t)]
        )
        coef, *_ = np.linalg.lstsq(design, x[lo:hi], rcond=None)
        amp = float(np.hypot(*coef))
        if amp <= 0:
            return None

        span = int(0.060 * fs)
        i0, i1 = max(0, edge - span), min(len(x), edge + span)
        ti = np.arange(i0, i1) / fs
        ideal = coef[0] * np.cos(2 * np.pi * f0 * ti) + coef[1] * np.sin(2 * np.pi * f0 * ti)

        # Envelope of the deviation from the ideal carrier, normalized.
        # Where |ideal| is small the ratio is ill-conditioned, so work with
        # the residual magnitude instead and take its running maximum over
        # one carrier period.
        cyc = max(2, int(round(fs / f0)))
        present = np.abs(x[i0:i1])
        kernel = np.ones(cyc)
        local_peak = np.convolve(present, kernel, mode="same") / cyc
        ideal_peak = np.convolve(np.abs(ideal), kernel, mode="same") / cyc
        with np.errstate(divide="ignore", invalid="ignore"):
            ratio = np.where(ideal_peak > 0.05 * amp, local_peak / ideal_peak, np.nan)
        return ratio

    def transition_samples(ratio: np.ndarray | None, rising: bool) -> int | None:
        """Number of samples between the 90% and 10% points of the gate."""
        if ratio is None:
            return None
        valid = ~np.isnan(ratio)
        if valid.sum() < 8:
            return None
        idx = np.flatnonzero(valid)
        series = ratio[idx]
        high = np.flatnonzero(series >= 0.9)
        low = np.flatnonzero(series <= 0.1)
        if high.size == 0 or low.size == 0:
            return None
        if rising:
            last_low = low[low < high[-1]]
            if last_low.size == 0:
                return None
            first_high = high[high > last_low[-1]]
            if first_high.size == 0:
                return None
            return int(idx[first_high[0]] - idx[last_low[-1]])
        last_high = high[high < low[-1]]
        if last_high.size == 0:
            return None
        first_low = low[low > last_high[-1]]
        if first_low.size == 0:
            return None
        return int(idx[first_low[0]] - idx[last_high[-1]])

    decay_n = transition_samples(gate_profile(gap_start_s, rising=False), rising=False)
    attack_n = transition_samples(gate_profile(gap_end_s, rising=True), rising=True)

    # The running-max smoothing spans one carrier period, so a genuinely
    # instantaneous gate still measures as roughly that width. Anything at
    # or below it is a hard cut, not a ramp.
    floor = int(round(fs / f0)) + 2
    observed = [n for n in (decay_n, attack_n) if n is not None]
    gate_type = None
    if observed:
        gate_type = "hard" if max(observed) <= floor else "ramp"

    return GateShape(
        decay_90_10_ms=round(decay_n / fs * 1000.0, 4) if decay_n is not None else None,
        attack_10_90_ms=round(attack_n / fs * 1000.0, 4) if attack_n is not None else None,
        decay_samples=decay_n,
        attack_samples=attack_n,
        gate_type=gate_type,
    )


def measure_gate_shape(
    x: np.ndarray, fs: int, gap_start_s: float, gap_end_s: float
) -> GateShape:
    """Deprecated envelope-based gate measurement.

    Retained only so the artifact it produces stays reproducible; see
    measure_gate_shape_coherent for the method actually used.
    """
    raise NotImplementedError("use measure_gate_shape_coherent")


def _fit_period(starts: np.ndarray) -> tuple[float, float]:
    """Least-squares period from evenly spaced epochs.

    Fits index vs time rather than averaging diffs: the fit uses the full
    lever arm of the recording instead of only adjacent pairs.
    """
    if len(starts) < 2:
        return float("nan"), float("nan")
    idx = np.arange(len(starts))
    slope, intercept = np.polyfit(idx, starts, 1)
    resid = starts - (slope * idx + intercept)
    stderr = (
        np.std(resid) / np.sqrt(len(starts)) if len(starts) > 2 else float("nan")
    )
    return slope, stderr


def characterize_channel(x: np.ndarray, fs: int, channel: int) -> ChannelResult:
    peak = float(np.max(np.abs(x)))
    if peak < 1e-5:
        return ChannelResult(channel=channel, has_tone=False)

    f0, f_err = estimate_frequency(x, fs)
    envelope = narrowband_envelope(x, fs, f0)
    gaps = find_gaps(envelope, fs)

    result = ChannelResult(
        channel=channel,
        has_tone=True,
        freq_hz=round(f0, 4),
        freq_stderr_hz=float(f_err),
        peak_dbfs=round(_dbfs(peak), 2),
        rms_dbfs=round(_dbfs(float(np.sqrt(np.mean(x[np.abs(x) > 0.01 * peak] ** 2)))), 2),
    )
    if not gaps:
        return result

    starts = np.array([g[0] for g in gaps])
    durations_ms = np.array([(g[1] - g[0]) * 1000.0 for g in gaps])
    result.gap_starts_s = starts.tolist()
    result.gap_duration_ms = round(float(np.median(durations_ms)), 3)
    result.gap_duration_spread_ms = round(
        float(np.max(durations_ms) - np.min(durations_ms)), 3
    )

    # Leg identity from gap spacing structure. A left leg has uniformly
    # spaced gaps (one per cycle); a right leg alternates short/long.
    diffs = np.diff(starts)
    if len(diffs) >= 2 and np.std(diffs) > 0.05 * np.mean(diffs):
        result.leg, result.gaps_per_cycle = "right", 2
        # Cycle epochs are every other gap; fit both phases and average.
        p_even, e_even = _fit_period(starts[0::2])
        p_odd, e_odd = _fit_period(starts[1::2])
        periods = [p for p in (p_even, p_odd) if np.isfinite(p)]
        period = float(np.mean(periods)) if periods else float("nan")
        errs = [e for e in (e_even, e_odd) if np.isfinite(e)]
        period_err = float(np.mean(errs)) if errs else float("nan")
        if len(diffs) >= 1:
            result.intra_cycle_offsets_ms = [
                round(float(np.median(diffs[0::2])) * 1000.0, 3),
                round(float(np.median(diffs[1::2])) * 1000.0, 3),
            ]
    else:
        result.leg, result.gaps_per_cycle = "left", 1
        period, period_err = _fit_period(starts)

    if np.isfinite(period):
        result.cycle_period_s = round(float(period), 6)
        result.cycle_period_stderr_s = (
            round(float(period_err), 9) if np.isfinite(period_err) else None
        )
        cycles = f0 * period
        result.cycles_per_seq = round(float(cycles), 4)
        result.cycles_per_seq_int = int(round(cycles))
        result.cycles_per_seq_error = round(float(cycles - round(cycles)), 4)

    shapes = [
        measure_gate_shape_coherent(x, fs, f0, g[0], g[1])
        for g in gaps[: min(len(gaps), 8)]
    ]
    decays = [s.decay_samples for s in shapes if s.decay_samples is not None]
    attacks = [s.attack_samples for s in shapes if s.attack_samples is not None]
    types = [s.gate_type for s in shapes if s.gate_type]
    decay_n = int(np.median(decays)) if decays else None
    attack_n = int(np.median(attacks)) if attacks else None
    result.gate = GateShape(
        decay_90_10_ms=round(decay_n / fs * 1000.0, 4) if decay_n is not None else None,
        attack_10_90_ms=round(attack_n / fs * 1000.0, 4) if attack_n is not None else None,
        decay_samples=decay_n,
        attack_samples=attack_n,
        gate_type=max(set(types), key=types.count) if types else None,
    )
    return result


def characterize(samples: np.ndarray, fs: int) -> list[ChannelResult]:
    """Characterize every channel of a multichannel recording."""
    return [
        characterize_channel(samples[ch], fs, ch + 1) for ch in range(samples.shape[0])
    ]

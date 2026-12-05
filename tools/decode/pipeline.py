"""Offset measurement pipeline (spec sections 6 and 7).

Reference implementation. Takes audio samples and video frames with their
timebases and produces a per-channel A/V offset in milliseconds, following
the spec's sign convention: positive means audio late.

This is the piece the synthetic tests falsify, and the piece the eventual
C++ decoder must agree with.

Not included, deliberately: K_cal. Every offset here is raw. Applying a
calibration constant is the timing engine's job and requires hardware to
determine (spec 8.1); a pipeline that silently folded in a fabricated
constant would produce numbers that look authoritative and are not.
"""

from __future__ import annotations

from dataclasses import dataclass

import numpy as np

from tools.characterize import audio as audio_char
from tools.characterize import video as video_char


@dataclass
class ChannelOffset:
    channel: int
    offset_ms: float | None
    leg: str | None
    freq_hz: float | None
    n_events: int
    status: str  # LOCKED | NO_TONE | NO_VIDEO_EVENT | ACQUIRING


@dataclass
class OffsetResult:
    channels: list[ChannelOffset]
    video_epochs_s: list[float]
    audio_period_s: float | None
    video_period_s: float | None

    @property
    def offsets_ms(self) -> list[float | None]:
        return [c.offset_ms for c in self.channels]

    def median_offset_ms(self) -> float | None:
        vals = [c.offset_ms for c in self.channels if c.offset_ms is not None]
        return float(np.median(vals)) if vals else None


def refine_gap_start(
    x: np.ndarray, fs: int, coarse_s: float, f0: float, search_ms: float = 10.0
) -> float:
    """Fine gap-start edge time (spec 6.4), to well under one sample period.

    The coarse estimate comes from the narrowband envelope, whose -6 dB
    crossing is biased by the filter's own response time. Here the edge is
    located on the raw samples instead.

    Method: a *centered* moving average of instantaneous power. For a hard
    gate (FINDINGS.md section 2) the averaged power falls from full to zero
    as the window straddles the edge, and when the window is exactly
    half-covered the value is exactly 50% -- so the 50% crossing sits on
    the edge with no group-delay correction to apply. The window is an
    integer number of carrier periods, which makes the pre-edge power
    constant instead of rippling at 2*f0.
    """
    period = fs / f0
    win = max(8, int(round(2.0 * period)))
    span = int(search_ms / 1000.0 * fs)
    center = int(round(coarse_s * fs))
    lo = max(0, center - span)
    hi = min(len(x), center + span)
    if hi - lo < 4 * win:
        return coarse_s

    seg = x[lo:hi].astype(np.float64)
    power = np.convolve(seg**2, np.ones(win) / win, mode="same")

    # Reference level from the tone side of the edge.
    edge_rel = center - lo
    pre = power[max(0, edge_rel - 6 * win) : max(1, edge_rel - win)]
    if pre.size < win:
        return coarse_s
    ref = float(np.median(pre))
    if ref <= 0:
        return coarse_s

    norm = power / ref
    below = norm < 0.5
    crossings = np.flatnonzero(np.diff(below.astype(np.int8)) == 1)
    if crossings.size == 0:
        return coarse_s
    i = int(crossings[np.argmin(np.abs(crossings - edge_rel))])

    y0, y1 = norm[i], norm[i + 1]
    frac = 0.0 if y1 == y0 else (0.5 - y0) / (y1 - y0)
    return (lo + i + float(np.clip(frac, 0.0, 1.0))) / fs


# Interpolation-kernel lengths (one-sided, in samples) for fit_gap_start:
# a flat section then a raised-cosine roll-off. The short kernel is for the
# coarse scan; the long one makes the model exact to ~1e-15 for the final
# refinement. Tapering from the edge outward (rather than far away) leaves
# a residual floor comparable to a zero-crossing edge's whole signature.
_KERNEL_SCAN = (256, 256)
_KERNEL_FINE = (2048, 2048)


def _taper(flat: int, roll: int) -> np.ndarray:
    w = np.ones(flat + roll)
    w[flat:] = 0.5 * (1.0 + np.cos(np.pi * np.arange(roll) / roll))
    return w


def fit_gap_start(
    x: np.ndarray,
    fs: int,
    t_init_s: float,
    f0: float,
    half_window: int = 32,
    fit_ms: float = 20.0,
    search_samples: float = 8.0,
) -> float:
    """Gap-start edge time by fitting an exact model of a muted carrier.

    Why this exists: the VALID gate is a hard mute at an arbitrary carrier
    phase. Left legs mute within a sample of a zero crossing; right legs
    mute wherever the carrier happens to be at +750 / +1500 ms (each
    channel its own phase -- measured on the reference, FINDINGS.md
    section 2). A power-based edge estimator (refine_gap_start) therefore
    has a phase-dependent bias of tens of microseconds, which showed up as
    a systematic left/right inter-channel spread.

    Model. The source mutes on its own sample grid; anything downstream
    (resampler, fractional delay, frame sync) is, to first order, an ideal
    band-limited interpolation of that. The observed signal is then

        x[n] = m(n) - sum_{i>=0} m(p_i) * sinc(n - p_i),  p_i = t0 + 0.5 + i

    where m is the carrier, fitted on clean tone just before the edge, and
    t0 is the edge time (midpoint between last-sounding and first-muted
    source samples). The model depends on t0 alone, is exact for both
    integer-sample mutes and fractionally delayed ones, and is independent
    of carrier phase.

    The least-squares cost in t0 is not convex: a zero-crossing edge has a
    shallow secondary minimum about one sample away. So the cost is scanned
    on a grid and every local minimum refined; the global best wins. The
    scan spans +/-search_samples around t_init_s, which must cover the
    initial estimate's error: refine_gap_start's phase-dependent bias
    reaches ~5 samples on the ~440 Hz groups (measured on the reference),
    hence +/-8, plus one re-centred scan if the best lands near the edge.

    Falls back to t_init_s if the window leaves the array or the carrier
    fit is poor (a heavily processed signal the model does not describe).
    """
    from scipy.optimize import minimize_scalar

    period = fs / f0
    w = 2.0 * np.pi * f0 / fs
    t = t_init_s * fs
    c = int(round(t))
    k = half_window + int(np.ceil(2 * search_samples))
    guard = int(np.ceil(period)) + k
    fit_len = max(int(fit_ms / 1000.0 * fs), int(4 * period))
    if c - guard - fit_len < 0 or c + k + 1 > len(x):
        return t_init_s

    n_fit = np.arange(c - guard - fit_len, c - guard)
    basis = np.column_stack([np.sin(w * n_fit), np.cos(w * n_fit), np.ones(n_fit.size)])
    y_fit = x[n_fit].astype(np.float64)
    (a, b, dc), *_ = np.linalg.lstsq(basis, y_fit, rcond=None)
    amp = float(np.hypot(a, b))
    fit_rms = float(np.sqrt(np.mean((y_fit - basis @ np.array([a, b, dc])) ** 2)))
    if amp <= 0 or fit_rms > 0.1 * amp:
        return t_init_s

    n_win = np.arange(c - k, c + k + 1)
    x_win = x[n_win].astype(np.float64) - dc
    full = a * np.sin(w * n_win) + b * np.cos(w * n_win)

    def make_cost(taper: np.ndarray):
        i = np.arange(taper.size)

        def cost(t0: float) -> float:
            p = t0 + 0.5 + i
            muted = (a * np.sin(w * p) + b * np.cos(w * p)) * taper
            model = full - np.sinc(n_win[:, None] - p[None, :]) @ muted
            return float(np.sum((x_win - model) ** 2))

        return cost

    scan = make_cost(_taper(*_KERNEL_SCAN))
    fine = make_cost(_taper(*_KERNEL_FINE))

    def search(center: float) -> float:
        step = 0.1
        grid = center + np.arange(-search_samples, search_samples + step / 2, step)
        costs = np.array([scan(v) for v in grid])
        minima = [
            j for j in range(grid.size)
            if (j == 0 or costs[j] <= costs[j - 1])
            and (j == grid.size - 1 or costs[j] <= costs[j + 1])
        ]
        best_t, best_cost = center, np.inf
        for j in minima:
            r = minimize_scalar(
                fine, bounds=(grid[j] - step, grid[j] + step),
                method="bounded", options={"xatol": 1e-5},
            )
            if r.fun < best_cost:
                best_t, best_cost = float(r.x), float(r.fun)
        return best_t

    best = search(t)
    if abs(best - t) > search_samples - 1.0:
        best = search(best)
    return best / fs


def audio_epochs(
    samples: np.ndarray, fs: int, channel: int, left_gate_lead_samples: int = 0
) -> tuple[list[float], str | None, float | None]:
    """Cycle-epoch times for one channel, in seconds.

    Right legs are referred back to the cycle epoch by subtracting the
    known intra-sequence offset (spec section 7 step 1).

    `left_gate_lead_samples` is a property of the generator, from the
    source profile: on the reference, left-leg gates start one sample
    before the epoch while right-leg gates start exactly on their nominal
    sample (FINDINGS.md section 2). Left-leg epochs are moved later by that
    many samples so both legs refer to the same epoch; without it, left
    legs read 20.83 us early, enough to flip the 0.1 ms display digit.
    """
    x = samples[channel - 1]
    if np.max(np.abs(x)) < 1e-6:
        return [], None, None

    f0, _ = audio_char.estimate_frequency(x, fs)
    if not np.isfinite(f0):
        return [], None, None

    envelope = audio_char.narrowband_envelope(x, fs, f0)
    gaps = audio_char.find_gaps(envelope, fs)
    if not gaps:
        return [], None, f0

    # Refine every coarse gap start on the raw samples: power crossing to
    # get within a few samples, then the phase-independent model fit.
    starts = np.array([
        fit_gap_start(x, fs, refine_gap_start(x, fs, g[0], f0), f0) for g in gaps
    ])
    diffs = np.diff(starts)

    if len(diffs) >= 2 and np.std(diffs) > 0.05 * np.mean(diffs):
        leg = "right"
        # Two gaps per cycle, spaced (offset2 - offset1) apart within the
        # cycle and (period - that) apart across cycles. Which parity of
        # diffs holds the short spacing depends on where the recording
        # starts, so pick it by magnitude rather than assuming index 0 --
        # getting this wrong subtracts the across-cycle spacing from the
        # epoch and scatters right legs by hundreds of microseconds.
        d0 = float(np.median(diffs[0::2])) if diffs[0::2].size else np.inf
        d1 = float(np.median(diffs[1::2])) if diffs[1::2].size else np.inf
        if d0 <= d1:
            first_gaps, intra = starts[0::2], d0
        else:
            first_gaps, intra = starts[1::2], d1
        # The first gap of a cycle sits one intra-cycle offset after the
        # epoch, and that offset equals the short spacing.
        epochs = [s - intra for s in first_gaps]
    else:
        leg = "left"
        epochs = list(starts + left_gate_lead_samples / fs)
    return epochs, leg, f0


def video_epochs(
    frames: np.ndarray | list, fps: float, geometry=None
) -> tuple[list[float], object]:
    """Flash-vertex epoch times for the clock, in seconds."""
    from tools.characterize.video import VideoInfo

    arr = frames if isinstance(frames, np.ndarray) else np.stack(list(frames))
    if geometry is None:
        activity = np.abs(np.diff(arr[: min(len(arr), 240)].astype(np.float32), axis=0)).sum(axis=0)
        geometry = video_char.locate_clock(activity)

    h, w = arr.shape[1], arr.shape[2]
    yy, xx = np.mgrid[0:h, 0:w]
    dist = np.hypot(xx - geometry.center_x, yy - geometry.center_y)
    inner = dist < 0.50 * geometry.ring_radius
    surround = (dist > 1.20 * geometry.ring_radius) & (dist < 1.8 * geometry.ring_radius)

    metric = np.array(
        [float(f[inner].mean()) / max(float(f[surround].mean()), 1e-9) for f in arr.astype(np.float32)]
    )

    info = VideoInfo(
        width=w, height=h, fps_num=int(round(fps * 1000)), fps_den=1000,
        frame_count=len(arr), duration_s=len(arr) / fps,
        field_order="progressive", pix_fmt="gray",
    )
    events = video_char.detect_flashes(metric, info)
    return [e.vertex_frame / fps for e in events], geometry


def hand_epochs(
    frames,
    fps: float,
    cycle_period_s: float,
    geometry=None,
    event_angle_deg: float = -90.0,
) -> tuple[list[float], float, float]:
    """Epoch times from the rotating hand (spec 6.6 steps 4-5).

    Returns (epochs_s, rate_deg_per_frame, fit_rms_deg).

    The hand is a continuous quantity measured on every frame, so a fit
    across hundreds of frames averages down per-frame noise -- including
    the luma quantization that limits the flash vertex, which is derived
    from only a handful of frames around each pulse. This is also the only
    sub-frame video method that survives 50 Hz, where a 4 s cycle is
    exactly 200 frames and the flash is perfectly frame-commensurate
    (spec 1.1).

    The hand angle is measured against a per-bin temporal *median*
    background rather than by frame differencing. Differencing peaks at
    both the hand's old and new positions, and taking the larger of the
    two biases the angle by up to half a frame of rotation.
    """
    arr = frames if isinstance(frames, np.ndarray) else np.stack(list(frames))
    if geometry is None:
        activity = np.abs(
            np.diff(arr[: min(len(arr), 240)].astype(np.float32), axis=0)
        ).sum(axis=0)
        geometry = video_char.locate_clock(activity)

    band = video_char.measure_polar_band_from_frames(arr, geometry)
    xs, ys, _ = video_char._polar_sampler(geometry, band)
    polar = np.stack([f.astype(np.float32)[ys, xs].mean(axis=0) for f in arr])
    return hand_epochs_from_polar(
        polar, fps, event_angle_deg=event_angle_deg, cycle_period_s=cycle_period_s
    )


def hand_angles_from_polar(polar: np.ndarray) -> np.ndarray:
    """Per-frame hand angle in degrees, tracking the hand's LEADING edge.

    Split out from hand_epochs so a file source can stream frames and keep
    only the polar features: a 21 s 720p file is ~1.2 GB of luma but only
    ~7 MB of polar vectors.

    Method: the peak of the positive temporal derivative -- the angular bin
    that brightens most from one frame to the next. That bin is the
    advancing front of whatever bright element is sweeping: a plain hand
    wedge (synthetic) or the leading edge of a filled pie (the production
    reference). It marks the true hand position, and at the epoch it lands
    on 12 o'clock exactly as spec 3.4 says.

    Why not a centroid of the bright region (the previous method): on a
    filled-pie clock the bright area trails the hand across a wide arc, so
    a centroid of it sits ~36 deg *behind* the hand. That constant offset
    cancels in the measurement (the event angle is calibrated to the same
    feature), but it put the calibrated event angle at ~10:30 instead of
    12 o'clock, drove the hand-fit RMS to 2.5 deg, and made the on-screen
    hand overlay visibly lag the wheel. The leading edge has none of those
    problems and is naturally sharp, so the fit RMS drops ~10x (2.5 -> 0.2
    deg on the reference). Immune to how much bright area trails, which is
    the whole point.
    """
    n_frames, n_bins = polar.shape
    bin_deg = 360.0 / n_bins
    angles = np.full(n_frames, np.nan)

    # Half-window for the centroid refinement. The brightening signal is
    # localized to the advancing edge, so a few bins suffice; too wide and
    # it starts re-absorbing the trailing fill.
    half = max(2, int(round(3.0 / bin_deg)) if bin_deg < 3.0 else 2)
    offsets = np.arange(-half, half + 1)

    for i in range(1, n_frames):
        brighten = np.clip(polar[i] - polar[i - 1], 0.0, None)
        if brighten.max() <= 0:
            continue
        peak = int(np.argmax(brighten))
        w = brighten[(peak + offsets) % n_bins]
        if w.sum() <= 0:
            continue
        centroid = peak + float(np.average(offsets, weights=w))
        # Bin 0 is theta = -180 deg (the polar grid starts at -pi), so the
        # mapping is (bin*deg) mod 360 - 180.
        angles[i] = (centroid * bin_deg) % 360.0 - 180.0
    return angles


def calibrate_event_angle(
    polar: np.ndarray,
    fps: float,
    flash_epochs: list[float],
    cycle_period_s: float | None = None,
) -> float | None:
    """Hand angle at the flash epoch, for this source.

    The angle the hand shows at the epoch is a property of the generator's
    artwork, not a universal constant, which is why spec 6.6 step 5 calls
    it calibrated and spec 14 carries `event_hand_angle_deg` in the source
    profile. Hard-coding -90 deg costs 36 deg on the production reference
    -- 401 ms on a 4.004 s cycle -- because the tracked feature is not the
    element the flash is aligned to.

    So: the flash fixes *where* the epoch is (coarse, but unbiased in the
    mean over many cycles), and the hand then provides sub-frame precision
    *between* flashes. This is exactly the cross-check spec 6.6 prescribes,
    used as a calibration rather than only as a validation.
    """
    if not flash_epochs:
        return None
    angles = hand_angles_from_polar(polar)
    valid = np.flatnonzero(np.isfinite(angles))
    if valid.size < 30:
        return None

    unwrapped = np.degrees(np.unwrap(np.radians(angles[valid])))
    slope, intercept = np.polyfit(valid, unwrapped, 1)
    resid = unwrapped - (slope * valid + intercept)
    keep = np.abs(resid) < 3.0 * max(float(np.std(resid)), 1e-9)
    if keep.sum() > 30:
        slope, intercept = np.polyfit(valid[keep], unwrapped[keep], 1)
    else:
        keep = np.ones(len(valid), dtype=bool)

    # Must use the *same* fit the epochs will later be synthesized from.
    # Calibrating against a free fit and then applying a rate-constrained
    # one leaves a residual offset -- observed as 0.21 ms on the reference,
    # which is large enough to matter and subtle enough to look plausible.
    if cycle_period_s and cycle_period_s > 0:
        constrained = 360.0 / (cycle_period_s * fps)
        if slope < 0:
            constrained = -constrained
        slope = constrained
        intercept = float(np.mean(unwrapped[keep] - slope * valid[keep]))

    at_flash = [
        (slope * (t * fps) + intercept) % 360.0 for t in flash_epochs
    ]
    # Circular mean, so values either side of the wrap do not average to
    # something halfway around the dial.
    rad = np.radians(at_flash)
    mean = np.degrees(np.arctan2(np.sin(rad).mean(), np.cos(rad).mean()))
    return float((mean + 180.0) % 360.0 - 180.0)


def hand_epochs_from_polar(
    polar: np.ndarray,
    fps: float,
    event_angle_deg: float = -90.0,
    cycle_period_s: float | None = None,
) -> tuple[list[float], float, float]:
    """Epoch times from polar hand samples. See hand_epochs.

    If `cycle_period_s` is given the angular rate is *constrained* to
    360 deg per that period and only the phase is fitted, per spec 6.6
    step 4 ("the rate constrained near 360/cycle").

    This matters more than it looks. A freely fitted rate absorbs tracker
    noise into the slope, and the resulting epochs drift against the true
    cycle: at 1.4999 vs 1.5000 deg/frame the error is ~0.27 ms per cycle
    and accumulates, so per-cycle offsets on the production reference
    spread by 2.55 ms even though their median is right. The period is
    independently and far more precisely known from the flash spacing, so
    there is nothing to gain by re-estimating it here.
    """
    angles = hand_angles_from_polar(polar)
    valid = np.flatnonzero(np.isfinite(angles))
    if valid.size < 30:
        return [], float("nan"), float("nan")

    unwrapped = np.degrees(np.unwrap(np.radians(angles[valid])))
    slope, intercept = np.polyfit(valid, unwrapped, 1)
    resid = unwrapped - (slope * valid + intercept)
    keep = np.abs(resid) < 3.0 * max(float(np.std(resid)), 1e-9)
    if keep.sum() > 30:
        slope, intercept = np.polyfit(valid[keep], unwrapped[keep], 1)
    else:
        keep = np.ones(len(valid), dtype=bool)

    if cycle_period_s and cycle_period_s > 0:
        # Constrain the rate and fit phase only, on the inliers.
        constrained = 360.0 / (cycle_period_s * fps)
        if slope < 0:
            constrained = -constrained
        slope = constrained
        intercept = float(np.mean(unwrapped[keep] - slope * valid[keep]))

    resid = unwrapped[keep] - (slope * valid[keep] + intercept)
    rms = float(np.sqrt(np.mean(resid**2)))

    if abs(slope) < 1e-9:
        return [], float(slope), rms

    epochs = []
    n = len(polar)
    k0 = int(np.floor((intercept - event_angle_deg) / 360.0))
    k1 = int(np.ceil((slope * (n - 1) + intercept - event_angle_deg) / 360.0))
    for k in range(k0 - 1, k1 + 2):
        frame = (event_angle_deg + 360.0 * k - intercept) / slope
        if 0 <= frame <= n - 1:
            epochs.append(frame / fps)
    return sorted(epochs), float(slope), rms


def measure_offsets(
    samples: np.ndarray,
    fs: int,
    frames,
    fps: float,
    n_channels: int = 16,
    method: str = "hand",
) -> OffsetResult:
    """Per-channel A/V offset. Positive = audio late.

    `method` selects the video epoch source: "hand" (default, sub-frame at
    any frame rate) or "flash" (robust, but quantization-limited and
    unusable for sub-frame work at 50 Hz -- see spec 1.1).
    """
    arr = frames if isinstance(frames, np.ndarray) else np.stack(list(frames))
    flash_epochs, geometry = video_epochs(arr, fps)
    if method == "hand":
        period = 4.004
        if len(flash_epochs) > 1:
            period = float(np.median(np.diff(flash_epochs)))
        v_epochs, _rate, _rms = hand_epochs(arr, fps, period, geometry=geometry)
        if not v_epochs:
            v_epochs = flash_epochs
    else:
        v_epochs = flash_epochs

    v_period = None
    if len(v_epochs) > 1:
        idx = np.arange(len(v_epochs))
        v_period = float(np.polyfit(idx, np.array(v_epochs), 1)[0])

    results: list[ChannelOffset] = []
    a_periods = []
    for ch in range(1, n_channels + 1):
        epochs, leg, f0 = audio_epochs(samples, fs, ch)
        if not epochs:
            results.append(ChannelOffset(ch, None, leg, f0, 0, "NO_TONE"))
            continue
        if not v_epochs:
            results.append(ChannelOffset(ch, None, leg, f0, len(epochs), "NO_VIDEO_EVENT"))
            continue

        if len(epochs) > 1:
            idx = np.arange(len(epochs))
            a_periods.append(float(np.polyfit(idx, np.array(epochs), 1)[0]))

        # Pair each audio epoch with the nearest video epoch, within half a
        # cycle (spec section 7 step 1).
        half = (v_period or 4.004) / 2.0
        deltas = []
        for a in epochs:
            nearest = min(v_epochs, key=lambda v: abs(a - v))
            d = a - nearest
            if abs(d) <= half:
                deltas.append(d)

        if not deltas:
            results.append(ChannelOffset(ch, None, leg, f0, len(epochs), "ACQUIRING"))
            continue

        offset_ms = float(np.median(deltas)) * 1000.0
        status = "LOCKED" if len(deltas) >= 3 else "ACQUIRING"
        results.append(ChannelOffset(ch, offset_ms, leg, f0, len(deltas), status))

    return OffsetResult(
        channels=results,
        video_epochs_s=v_epochs,
        audio_period_s=float(np.median(a_periods)) if a_periods else None,
        video_period_s=v_period,
    )

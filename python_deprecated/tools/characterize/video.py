"""VALID video clock characterization (spec section 3.4, 6.6).

Re-derives, without assuming the spec's values:
  - clock center and radius, by motion activity (never hard-coded coords)
  - the flash event: width, depth, and interpolated vertex time
  - hand angular rate and the hand angle at the audio epoch
  - the decode rule: tone-gap start == flash == hand at 12 o'clock

Robustness posture (spec section 1.1 and the operator requirement that the
analyzer tolerate plant video processing): every metric here is computed
*relative* to the picture, never against an absolute 8-bit code value. The
spec quotes the flash as reaching "Y = 6", but any gamma, lift or gain
change in the plant moves that number while leaving the pattern perfectly
readable. So the flash metric is normalized against the clock's own
surround, and hand tracking works on frame-to-frame differences, which are
inherently immune to a static level change.
"""

from __future__ import annotations

from collections.abc import Callable, Iterable
from dataclasses import dataclass, field

import numpy as np
from scipy import ndimage

# Source-agnostic: nothing in this module reads files. Every function takes
# full-range 8-bit luma frames (2-D uint8 arrays on the coded raster) from
# whatever delivers them -- a DeckLink capture, a recording, or the file
# reader in the separate `filemode` package.
Frames = Iterable[np.ndarray]

# Opens a fresh pass over the source's frames, at most `max_frames` of them
# (None = all). Acquisition makes several passes, so it needs a factory
# rather than a single iterator.
OpenFrames = Callable[[int | None], Frames]


@dataclass(frozen=True)
class VideoInfo:
    width: int
    height: int
    fps_num: int
    fps_den: int
    frame_count: int
    duration_s: float
    field_order: str
    pix_fmt: str

    @property
    def fps(self) -> float:
        return self.fps_num / self.fps_den

    @property
    def frame_period_s(self) -> float:
        return self.fps_den / self.fps_num


# Radial band, as a fraction of ring radius, used for hand tracking.
# The outer ring band is an opaque data channel (spec 3.4) and must be
# excluded: on live generators its content is rewritten every revolution
# and would otherwise swamp both the hand tracker and the flash metric.
POLAR_INNER = 0.42
POLAR_OUTER = 0.92

ANGULAR_BINS = 720


@dataclass
class ClockGeometry:
    center_x: float
    center_y: float
    ring_radius: float
    width: int
    height: int
    activity_radius: float

    @property
    def center_fraction(self) -> tuple[float, float]:
        return self.center_x / self.width, self.center_y / self.height

    @property
    def radius_fraction(self) -> float:
        return self.ring_radius / self.height


@dataclass
class FlashEvent:
    vertex_frame: float
    vertex_time_s: float
    depth: float
    width_frames: float


@dataclass
class VideoResult:
    info: VideoInfo
    polar_band: tuple[float, float] | None = None
    geometry: ClockGeometry | None = None
    flash_metric: np.ndarray = field(default_factory=lambda: np.array([]))
    hand_angle_deg: np.ndarray = field(default_factory=lambda: np.array([]))
    flashes: list[FlashEvent] = field(default_factory=list)
    hand_rate_deg_per_frame: float | None = None
    hand_fit_rms_deg: float | None = None
    cycle_period_s: float | None = None
    polar: np.ndarray = field(default_factory=lambda: np.array([]))
    event_hand_angle_deg: float | None = None


def motion_activity(frames: Frames) -> tuple[np.ndarray, np.ndarray]:
    """Accumulate frame-to-frame absolute difference (spec 6.6 step 1).

    Returns (activity, mean_frame). The rotating hand writes a disc of
    activity; static idents and bars contribute nothing. Feed it the
    acquisition window (~240 frames, one 4 s cycle).
    """
    activity = None
    mean_acc = None
    prev = None
    count = 0
    for frame in frames:
        f = frame.astype(np.float32)
        if activity is None:
            activity = np.zeros_like(f)
            mean_acc = np.zeros_like(f)
        if prev is not None:
            activity += np.abs(f - prev)
        mean_acc += f
        prev = f
        count += 1
    if activity is None:
        raise ValueError("no frames decoded")
    return activity, mean_acc / max(count, 1)


def _fit_circle(xs: np.ndarray, ys: np.ndarray) -> tuple[float, float, float]:
    """Algebraic (Kasa) circle fit. Returns (cx, cy, radius)."""
    a = np.column_stack([xs, ys, np.ones(len(xs))])
    b = xs**2 + ys**2
    sol, *_ = np.linalg.lstsq(a, b, rcond=None)
    cx, cy = sol[0] / 2.0, sol[1] / 2.0
    return cx, cy, float(np.sqrt(sol[2] + cx**2 + cy**2))


def locate_clock(activity: np.ndarray) -> ClockGeometry:
    """Fit the clock's center and radius from the activity map.

    Deliberately geometry-free: no assumption that the clock sits at
    picture center, because spec 3.7 warns that every element outside the
    clock is operator-editable. (It *does* sit at picture center in the
    reference, but that is a measurement, not an input.)

    A weighted centroid is not usable here. The reference carries changing
    text idents along the picture center line, which merge with the clock
    and drag the centroid tens of pixels off. Those idents are thin
    horizontal strips (~9 px tall) while the clock's active annulus is
    ~17 px thick radially, so a vertical opening separates them cleanly.
    A circle is then fitted to the annulus's outer edge.
    """
    height, width = activity.shape
    smoothed = ndimage.gaussian_filter(activity, sigma=2.0)

    mask = smoothed > 0.10 * smoothed.max()
    mask = ndimage.binary_opening(mask, np.ones((13, 1)))
    mask = ndimage.binary_closing(mask, np.ones((7, 7)))

    labels, n = ndimage.label(mask)
    if n == 0:
        raise ValueError("no motion found; cannot locate clock")
    sizes = ndimage.sum(mask, labels, range(1, n + 1))
    ys, xs = np.nonzero(labels == (int(np.argmax(sizes)) + 1))
    if len(xs) < 100:
        raise ValueError("clock candidate too small to fit")

    cx, cy = float(xs.mean()), float(ys.mean())
    radius = 0.0
    for _ in range(5):
        dist = np.hypot(xs - cx, ys - cy)
        edge = dist > np.percentile(dist, 80.0)
        cx, cy, radius = _fit_circle(xs[edge].astype(float), ys[edge].astype(float))

    return ClockGeometry(
        center_x=cx, center_y=cy, ring_radius=radius,
        width=width, height=height, activity_radius=radius,
    )


def measure_polar_band(frames: Frames, geom: ClockGeometry) -> tuple[float, float]:
    """Derive the hand-tracking radial band from the picture itself.

    The spec prescribes 0.42-0.92 x ring radius, but on the reference the
    hand signal actually lives at ~0.90-1.00 of the fitted radius, so the
    prescribed band very nearly excludes it. Measuring the band keeps this
    working across rasters and generator configurations.

    Uses the *median* per-frame difference across radii, not the sum: the
    outer ring band is rewritten once per revolution on live generators
    (spec 3.4), and a median rejects those rare large changes while the
    hand, which moves every frame, survives.
    """
    theta = np.linspace(-np.pi, np.pi, 180, endpoint=False)
    radii = np.arange(4, int(geom.ring_radius * 1.35))
    rr, tt = np.meshgrid(radii, theta, indexing="ij")
    xs = np.clip((geom.center_x + rr * np.cos(tt)).astype(np.int32), 0, geom.width - 1)
    ys = np.clip((geom.center_y + rr * np.sin(tt)).astype(np.int32), 0, geom.height - 1)

    prev = None
    per_frame = []
    for frame in frames:
        sample = frame.astype(np.float32)[ys, xs]
        if prev is not None:
            per_frame.append(np.abs(sample - prev).mean(axis=1))
        prev = sample
    if not per_frame:
        raise ValueError("not enough frames to measure the polar band")

    profile = np.median(np.asarray(per_frame), axis=0)
    peak = int(np.argmax(profile))
    threshold = 0.25 * profile[peak]

    lo = peak
    while lo > 0 and profile[lo - 1] > threshold:
        lo -= 1
    hi = peak
    while hi < len(profile) - 1 and profile[hi + 1] > threshold:
        hi += 1
    return float(radii[lo]), float(radii[hi])


def measure_polar_band_from_frames(
    frames: np.ndarray, geom: ClockGeometry, n_frames: int = 120
) -> tuple[float, float]:
    """measure_polar_band, for frames already in memory."""
    theta = np.linspace(-np.pi, np.pi, 180, endpoint=False)
    radii = np.arange(4, max(6, int(geom.ring_radius * 1.35)))
    rr, tt = np.meshgrid(radii, theta, indexing="ij")
    xs = np.clip((geom.center_x + rr * np.cos(tt)).astype(np.int32), 0, geom.width - 1)
    ys = np.clip((geom.center_y + rr * np.sin(tt)).astype(np.int32), 0, geom.height - 1)

    sub = frames[: min(len(frames), n_frames)].astype(np.float32)
    samples = np.stack([f[ys, xs] for f in sub])
    profile = np.median(np.abs(np.diff(samples, axis=0)).mean(axis=2), axis=0)

    peak = int(np.argmax(profile))
    threshold = 0.25 * profile[peak]
    lo, hi = peak, peak
    while lo > 0 and profile[lo - 1] > threshold:
        lo -= 1
    while hi < len(profile) - 1 and profile[hi + 1] > threshold:
        hi += 1
    return float(radii[lo]), float(radii[hi])


def _polar_sampler(geom: ClockGeometry, band: tuple[float, float], n_radii: int = 24):
    """Precompute the polar sampling grid (spec 6.6 step 2)."""
    theta = np.linspace(-np.pi, np.pi, ANGULAR_BINS, endpoint=False)
    radii = np.linspace(band[0], band[1], n_radii)
    rr, tt = np.meshgrid(radii, theta, indexing="ij")
    xs = np.clip((geom.center_x + rr * np.cos(tt)).astype(np.int32), 0, geom.width - 1)
    ys = np.clip((geom.center_y + rr * np.sin(tt)).astype(np.int32), 0, geom.height - 1)
    return xs, ys, theta


def _pie_mask(geom: ClockGeometry) -> tuple[np.ndarray, np.ndarray]:
    """Boolean masks for the pie region and a surrounding reference annulus.

    The reference annulus sits outside the clock entirely and normalizes
    the flash metric, so a plant-applied luma change moves both together
    and cancels. This is why the flash is detected as a *ratio* and never
    against the absolute "Y = 6" the spec quotes: any gamma, lift or gain
    in the chain moves that code value while leaving the pattern readable.
    """
    yy, xx = np.mgrid[0 : geom.height, 0 : geom.width]
    dist = np.hypot(xx - geom.center_x, yy - geom.center_y)
    # The flash darkens the *inner* disc, not the whole pie as spec 3.4
    # implies. Measured on the reference: over r < 0.40 R the mean luma
    # swings 133.2 -> 108.1 (std 2.28), but averaged over the full pie
    # (r < 0.88 R) the same event only moves 140.0 -> 132.6 (std 0.60) --
    # a 4x dilution that leaves the 10th-percentile metric the spec
    # suggests essentially flat. Keep the aperture tight.
    pie = dist < 0.50 * geom.ring_radius
    surround = (dist > 1.20 * geom.ring_radius) & (dist < 1.8 * geom.ring_radius)
    return pie, surround


def extract_features(
    frames: Frames, geom: ClockGeometry, band: tuple[float, float]
) -> tuple[np.ndarray, np.ndarray]:
    """Per-frame flash metric and polar hand samples.

    The flash metric is the pie region's 10th-percentile luma divided by
    the surrounding annulus's median. Using a ratio rather than an absolute
    level is what makes it survive plant luma processing: a gain or lift
    change scales numerator and denominator alike.
    """
    xs, ys, _ = _polar_sampler(geom, band)
    pie, surround = _pie_mask(geom)

    flash, polar = [], []
    for frame in frames:
        f = frame.astype(np.float32)
        ref = float(f[surround].mean())
        dark = float(f[pie].mean())
        flash.append(dark / ref if ref > 0 else np.nan)
        polar.append(f[ys, xs].mean(axis=0))
    return np.asarray(flash), np.asarray(polar)


def detect_flashes(
    metric: np.ndarray, info: VideoInfo, min_prominence: float = 0.25
) -> list[FlashEvent]:
    """Find the symmetric darkening pulses and interpolate their vertices.

    Spec 6.6 step 3: the epoch is the pulse *vertex*, not an edge, and the
    vertex can be interpolated to sub-frame precision because the pulse is
    symmetric and spans several frames.
    """
    finite = metric[np.isfinite(metric)]
    if finite.size == 0:
        return []
    baseline = float(np.median(finite))
    depth = np.nan_to_num(baseline - metric, nan=0.0)

    # Threshold relative to the observed depth and to the noise floor, not
    # to the baseline level: the flash is a ~19% dip here, but its depth
    # depends on aperture and on any plant processing, so a fixed fraction
    # of baseline does not generalize. MAD gives a robust noise estimate
    # because the flash occupies a small minority of frames.
    mad = float(np.median(np.abs(depth - np.median(depth))))
    noise = 1.4826 * mad
    threshold = max(min_prominence * float(depth.max()), 6.0 * noise)
    if depth.max() <= 0 or threshold <= 0:
        return []

    candidates = np.flatnonzero(depth > threshold)
    if candidates.size == 0:
        return []

    # Group contiguous runs into events.
    groups = np.split(candidates, np.flatnonzero(np.diff(candidates) > 3) + 1)

    events = []
    for g in groups:
        if g.size < 2:
            continue
        lo, hi = int(g[0]), int(g[-1])
        core = int(lo + np.argmax(depth[lo : hi + 1]))
        if core <= 0 or core >= len(depth) - 1:
            continue

        # Centroid of the whole dip, not a parabola through the three
        # deepest frames. For any pulse symmetric about its vertex the
        # centroid returns the vertex regardless of the pulse's shape,
        # whereas a 3-point parabola depends on local curvature and so
        # moves when the shape changes. That matters because non-linear
        # plant processing changes the shape: measured on gamma 2.2 / 0.45
        # the parabolic vertex shifted +1.01 / -1.10 ms, where the
        # centroid holds to well under 0.1 ms. Linear gain and lift affect
        # neither (the metric is already a ratio).
        pad = 2
        w_lo, w_hi = max(0, lo - pad), min(len(depth) - 1, hi + pad)
        idx = np.arange(w_lo, w_hi + 1)
        weights = np.clip(depth[w_lo : w_hi + 1], 0.0, None)
        if weights.sum() <= 0:
            continue
        vertex = float(np.average(idx, weights=weights))
        events.append(
            FlashEvent(
                vertex_frame=vertex,
                vertex_time_s=vertex * info.frame_period_s,
                depth=float(depth[core] / baseline),
                width_frames=float(hi - lo + 1),
            )
        )
    return events


def track_hand(polar: np.ndarray, flash_frames: set[int]) -> np.ndarray:
    """Per-frame hand angle in degrees (spec 6.6 step 4).

    Works on the frame-to-frame polar difference, so a static luma or
    color change in the plant cancels exactly. Flash frames are excluded:
    the whole pie darkens there, which is not hand motion.
    """
    n_frames, n_bins = polar.shape
    angles = np.full(n_frames, np.nan)
    bin_deg = 360.0 / n_bins

    for i in range(1, n_frames):
        if i in flash_frames or (i - 1) in flash_frames:
            continue
        diff = np.abs(polar[i] - polar[i - 1])
        if diff.max() <= 0:
            continue
        peak = int(np.argmax(diff))
        # Circular centroid over +/-4 bins around the peak refines to
        # sub-bin resolution.
        idx = (np.arange(peak - 4, peak + 5)) % n_bins
        w = diff[idx]
        offsets = np.arange(-4, 5)
        if w.sum() <= 0:
            continue
        centroid = peak + float(np.average(offsets, weights=w))
        # Bin 0 is theta = -180 deg; see the note in decode/pipeline.py.
        angles[i] = (centroid * bin_deg) % 360.0 - 180.0
    return angles


def fit_hand_rate(
    angles: np.ndarray, info: VideoInfo
) -> tuple[float | None, float | None]:
    """Robust linear fit of unwrapped hand angle vs frame index."""
    valid = np.flatnonzero(np.isfinite(angles))
    if valid.size < 30:
        return None, None
    unwrapped = np.degrees(np.unwrap(np.radians(angles[valid])))

    slope, intercept = np.polyfit(valid, unwrapped, 1)
    # One robust re-fit after discarding gross outliers (the pie-fill edge
    # is the main confuser, per spec 6.6 step 4).
    resid = unwrapped - (slope * valid + intercept)
    keep = np.abs(resid) < 3.0 * max(np.std(resid), 1e-6)
    if keep.sum() > 30:
        slope, intercept = np.polyfit(valid[keep], unwrapped[keep], 1)
        resid = unwrapped[keep] - (slope * valid[keep] + intercept)
    return float(slope), float(np.sqrt(np.mean(resid**2)))


# Frames used to acquire the clock and to measure the hand band.
ACQUIRE_FRAMES = 240
BAND_FRAMES = 120


def acquire(open_frames: OpenFrames) -> tuple[ClockGeometry, tuple[float, float]]:
    """Locate the clock and measure the hand band from the source itself."""
    activity, _ = motion_activity(open_frames(ACQUIRE_FRAMES))
    geom = locate_clock(activity)
    band = measure_polar_band(open_frames(BAND_FRAMES), geom)
    return geom, band


def characterize(open_frames: OpenFrames, info: VideoInfo) -> VideoResult:
    """Full video characterization of one source (spec 3.4, 6.6)."""
    geom, band = acquire(open_frames)
    flash_metric, polar = extract_features(open_frames(None), geom, band)
    flashes = detect_flashes(flash_metric, info)

    flash_frames = set()
    for e in flashes:
        flash_frames.update(range(int(e.vertex_frame) - 6, int(e.vertex_frame) + 7))

    angles = track_hand(polar, flash_frames)
    rate, rms = fit_hand_rate(angles, info)

    period = None
    if len(flashes) > 1:
        idx = np.arange(len(flashes))
        times = np.array([e.vertex_time_s for e in flashes])
        period = float(np.polyfit(idx, times, 1)[0])

    # The hand angle at the flash epoch is a property of the generator's
    # artwork, not of the transmission path, so it belongs in the profile.
    # Deriving it per measurement instead lets plant processing corrupt it:
    # measured under gamma 2.2/0.45 the per-file value drags the reading by
    # ~0.3 ms, where a profile-supplied angle holds to 0.025 ms.
    event_angle = None
    try:
        from tools.decode.pipeline import calibrate_event_angle

        event_angle = calibrate_event_angle(
            polar, info.fps, [e.vertex_time_s for e in flashes],
            cycle_period_s=period,
        )
    except Exception:
        event_angle = None

    return VideoResult(
        info=info,
        polar_band=band,
        polar=polar,
        event_hand_angle_deg=event_angle,
        geometry=geom,
        flash_metric=flash_metric,
        hand_angle_deg=angles,
        flashes=flashes,
        hand_rate_deg_per_frame=rate,
        hand_fit_rms_deg=rms,
        cycle_period_s=period,
    )

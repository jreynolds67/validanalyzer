"""One measurement entry point, shared by every front-end and source.

`analyze_features` turns a source's features into per-channel offsets.
Live capture and the `filemode` package both call it, so a fix reaches
both, and the number on screen is provably the number the regression
tests exercise.

Nothing here applies K_cal. Offsets are raw; applying a calibration
constant belongs to the timing engine and must respect the source class
(spec 5.2a): a file-derived K_cal is never valid for live input.
"""

from __future__ import annotations

import json
from dataclasses import dataclass, field
from pathlib import Path
from typing import Callable

import numpy as np

from tools.characterize import video as video_char
from tools.decode import pipeline
from tools.decode.source import SourceFeatures

ProgressFn = Callable[[str, float], None]


# Spec section 9 display thresholds.
GREEN_MS = 5.0
AMBER_MS = 15.0


@dataclass
class ChannelResult:
    channel: int
    offset_ms: float | None = None
    leg: str | None = None
    freq_hz: float | None = None
    n_events: int = 0
    status: str = "NO_TONE"
    deltas_ms: list[float] = field(default_factory=list)
    level_dbfs: float | None = None

    @property
    def spread_ms(self) -> float | None:
        return float(np.ptp(self.deltas_ms)) if len(self.deltas_ms) > 1 else None

    @property
    def severity(self) -> str:
        """Display class per spec section 9."""
        if self.status in ("NO_TONE", "NO_VIDEO_EVENT"):
            return "none"
        if self.status == "ACQUIRING":
            return "acquiring"
        if self.offset_ms is None:
            return "none"
        if self.status == "RANGE_WARNING":
            return "red"
        mag = abs(self.offset_ms)
        if mag <= GREEN_MS:
            return "green"
        return "amber" if mag <= AMBER_MS else "red"


@dataclass
class AnalysisResult:
    name: str
    path: str
    width: int
    height: int
    fps: float
    n_frames: int
    sample_rate: int
    n_channels: int
    channels: list[ChannelResult]
    geometry: object = None
    polar_band: tuple[float, float] | None = None
    cycle_period_s: float | None = None
    hand_rate_deg_per_frame: float | None = None
    hand_fit_rms_deg: float | None = None
    event_angle_deg: float | None = None
    event_angle_source: str = "none"
    n_flashes: int = 0
    flash_epochs_s: list[float] = field(default_factory=list)
    video_epochs_s: list[float] = field(default_factory=list)
    hand_angles_deg: list[float] = field(default_factory=list)
    method: str = "hand"
    source_class: str = "file"
    warnings: list[str] = field(default_factory=list)

    @property
    def measured(self) -> list[ChannelResult]:
        return [c for c in self.channels if c.offset_ms is not None]

    @property
    def median_offset_ms(self) -> float | None:
        vals = [c.offset_ms for c in self.measured]
        return float(np.median(vals)) if vals else None

    @property
    def spread_us(self) -> float | None:
        vals = [c.offset_ms for c in self.measured]
        return float(np.ptp(vals)) * 1000.0 if len(vals) > 1 else None


def load_profile_angle(profile_path: Path | None) -> float | None:
    if not profile_path:
        return None
    try:
        data = json.loads(Path(profile_path).read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError):
        return None
    return data.get("video", {}).get("event_hand_angle_deg")


def load_profile_left_lead(profile_path: Path | None) -> int:
    """Samples by which left-leg gates lead the epoch (0 if unspecified)."""
    if not profile_path:
        return 0
    try:
        data = json.loads(Path(profile_path).read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError):
        return 0
    return int(data.get("left_gate_lead_samples", 0))


def analyze_features(
    feats: SourceFeatures,
    profile_path: Path | None = None,
    method: str = "hand",
    event_angle_deg: float | None = None,
    progress: ProgressFn | None = None,
    path: str = "",
) -> AnalysisResult:
    """Per-channel A/V offset from a source's features. + = audio late."""

    def step(msg: str, frac: float) -> None:
        if progress:
            progress(msg, frac)

    info = feats.info
    if info is None:
        raise ValueError("source features carry no VideoInfo")

    step("Detecting flash events…", 0.45)
    flashes = video_char.detect_flashes(feats.flash_metric, info)
    flash_epochs = [e.vertex_frame / feats.fps for e in flashes]

    warnings: list[str] = []

    # Period first: both the event-angle calibration and the epoch fit are
    # constrained by it, and they must agree.
    period = None
    if len(flash_epochs) > 1:
        period = float(np.median(np.diff(flash_epochs)))

    if event_angle_deg is None:
        event_angle_deg = load_profile_angle(profile_path)
        angle_source = "profile" if event_angle_deg is not None else "none"
    else:
        angle_source = "override"

    if event_angle_deg is None:
        event_angle_deg = pipeline.calibrate_event_angle(
            feats.polar, feats.fps, flash_epochs, cycle_period_s=period
        )
        angle_source = "calibrated from flash" if event_angle_deg is not None else "none"
        if event_angle_deg is not None:
            warnings.append(
                "Event hand angle derived from this file, not supplied by a "
                "profile. The reading is ~10x more sensitive to non-linear "
                "plant video processing (gamma, contrast). Pass a profile."
            )

    step("Tracking hand…", 0.55)
    hand_epochs, rate, rms = pipeline.hand_epochs_from_polar(
        feats.polar, feats.fps,
        event_angle_deg=event_angle_deg if event_angle_deg is not None else -90.0,
        cycle_period_s=period,
    )
    # Per-frame tracked angle, kept for the GUI's live hand overlay. This is
    # the raw tracker output, so it also visualizes tracker quality: jitter
    # here is the ~3 deg RMS the fit's outlier rejection then absorbs.
    hand_angles = pipeline.hand_angles_from_polar(feats.polar)
    if period is None and len(hand_epochs) > 1:
        period = float(np.median(np.diff(hand_epochs)))

    v_epochs = hand_epochs if method == "hand" else flash_epochs
    if method == "hand" and not hand_epochs:
        v_epochs = flash_epochs
        if flash_epochs:
            warnings.append("Hand tracking unavailable; fell back to flash vertex.")
    if not v_epochs:
        warnings.append("No video epoch detected — cannot measure.")

    if rms is not None and np.isfinite(rms) and rms > 1.0:
        warnings.append(
            f"Hand fit RMS {rms:.2f}° exceeds the 1.0° target (spec §10); "
            "video timing may be degraded."
        )

    period_or_default = period or 4.004
    half = period_or_default / 2.0

    n_ch = feats.samples.shape[0]
    left_lead = load_profile_left_lead(profile_path)
    results: list[ChannelResult] = []
    for ch in range(1, n_ch + 1):
        step(f"Measuring channel {ch}/{n_ch}…", 0.6 + 0.35 * ch / n_ch)
        x = feats.samples[ch - 1]
        peak = float(np.max(np.abs(x)))
        level = 20.0 * np.log10(peak) if peak > 0 else None

        epochs, leg, f0 = pipeline.audio_epochs(
            feats.samples, feats.sample_rate, ch, left_gate_lead_samples=left_lead
        )
        if not epochs:
            results.append(ChannelResult(ch, status="NO_TONE", level_dbfs=level))
            continue
        if not v_epochs:
            results.append(
                ChannelResult(ch, leg=leg, freq_hz=f0, status="NO_VIDEO_EVENT",
                              level_dbfs=level)
            )
            continue

        deltas = []
        for a in epochs:
            nearest = min(v_epochs, key=lambda v: abs(a - v))
            if abs(a - nearest) <= half:
                deltas.append((a - nearest) * 1000.0)

        if not deltas:
            results.append(
                ChannelResult(ch, leg=leg, freq_hz=f0, status="ACQUIRING",
                              level_dbfs=level)
            )
            continue

        offset = float(np.median(deltas))
        status = "LOCKED" if len(deltas) >= 3 else "ACQUIRING"
        # Near the ambiguity edge the pairing could have chosen the wrong
        # cycle, so the sign is not trustworthy (spec section 7.4).
        if abs(offset) > 0.8 * half * 1000.0:
            status = "RANGE_WARNING"

        results.append(
            ChannelResult(ch, offset_ms=offset, leg=leg, freq_hz=f0,
                          n_events=len(deltas), status=status,
                          deltas_ms=deltas, level_dbfs=level)
        )

    step("Done", 1.0)
    return AnalysisResult(
        name=feats.name,
        path=str(path),
        width=feats.width,
        height=feats.height,
        fps=feats.fps,
        n_frames=feats.n_frames,
        sample_rate=feats.sample_rate,
        n_channels=n_ch,
        channels=results,
        geometry=feats.geometry,
        polar_band=feats.polar_band,
        cycle_period_s=period,
        hand_rate_deg_per_frame=rate if rate is not None and np.isfinite(rate) else None,
        hand_fit_rms_deg=rms if rms is not None and np.isfinite(rms) else None,
        event_angle_deg=event_angle_deg,
        event_angle_source=angle_source,
        n_flashes=len(flashes),
        flash_epochs_s=flash_epochs,
        video_epochs_s=list(v_epochs),
        hand_angles_deg=hand_angles.tolist(),
        method=method,
        source_class=feats.source_class,
        warnings=warnings,
    )

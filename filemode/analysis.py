"""Analyze a media file with the core measurement.

Offsets are RAW (spec 5.2a): a file cannot observe the capture-path skew
K_cal absorbs, so a file reading 0.0 ms proves the decoder correct, not
the instrument calibrated. Front-ends must present these as UNCAL.
"""

from __future__ import annotations

from pathlib import Path

from filemode.source import from_file
from tools.decode.analysis import (  # noqa: F401  (re-exported for front-ends)
    AMBER_MS, GREEN_MS, AnalysisResult, ChannelResult, ProgressFn,
    analyze_features, load_profile_angle,
)


def analyze_file(
    path: Path,
    profile_path: Path | None = None,
    method: str = "hand",
    event_angle_deg: float | None = None,
    progress: ProgressFn | None = None,
) -> AnalysisResult:
    path = Path(path)
    if progress:
        progress("Decoding video and locating clock…", 0.05)
    feats = from_file(path)
    return analyze_features(feats, profile_path=profile_path, method=method,
                            event_angle_deg=event_angle_deg, progress=progress,
                            path=str(path))

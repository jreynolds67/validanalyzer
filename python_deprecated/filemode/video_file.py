"""Path-based wrappers over the core video decoder."""

from __future__ import annotations

from pathlib import Path

from filemode.mediaio import iter_video_luma, video_info
from tools.characterize import video as core
from tools.characterize.video import ClockGeometry, VideoResult


def open_frames(path: Path):
    """Frame-pass factory for a file, as the core decoder expects."""
    return lambda max_frames=None: iter_video_luma(path, max_frames=max_frames)


def motion_activity(path: Path, n_frames: int = core.ACQUIRE_FRAMES):
    return core.motion_activity(iter_video_luma(path, max_frames=n_frames))


def measure_polar_band(path: Path, geom: ClockGeometry,
                       n_frames: int = core.BAND_FRAMES) -> tuple[float, float]:
    return core.measure_polar_band(iter_video_luma(path, max_frames=n_frames), geom)


def extract_features(path: Path, geom: ClockGeometry, band: tuple[float, float]):
    return core.extract_features(iter_video_luma(path), geom, band)


def characterize(path: Path) -> VideoResult:
    return core.characterize(open_frames(path), video_info(path))

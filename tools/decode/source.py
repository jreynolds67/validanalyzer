"""Input sources (spec section 5.2a).

`FileSource` decodes a media file into the same feature set the live
DeckLink path produces, so every stage downstream is source-agnostic.

Memory posture: video is streamed and reduced to per-frame features as it
arrives, never held whole. A 21 s 720p file is ~1.2 GB of luma but only
~7 MB of polar vectors, and the real-time pipeline works the same way
(spec section 5.3, thread 3).

Timestamps here are derived from sample and frame indices -- exact and
free of capture jitter, and therefore NOT interchangeable with hardware
timestamps. See the K_cal rule in spec section 5.2a: a constant measured
from a file must never be applied to live input.
"""

from __future__ import annotations

from dataclasses import dataclass
from pathlib import Path

import numpy as np

from tools.characterize import mediaio
from tools.characterize import video as video_char


@dataclass
class SourceFeatures:
    """Everything the timing engine needs, independent of source class."""

    samples: np.ndarray          # [channel][n]
    sample_rate: int
    polar: np.ndarray            # [frame][angular bin]
    flash_metric: np.ndarray     # [frame]
    fps: float
    geometry: object
    polar_band: tuple[float, float]
    width: int
    height: int
    n_frames: int
    source_class: str            # "file" | "live"
    name: str

    @property
    def frame_period_s(self) -> float:
        return 1.0 / self.fps


def from_file(path: Path, acquire_frames: int = 240) -> SourceFeatures:
    """Decode a media file into source features.

    Three passes over the video, all streaming: motion activity for clock
    acquisition, radial-band measurement, then feature extraction. The
    live path does the same thing once at lock-up and then continuously.
    """
    path = Path(path)
    info = mediaio.video_info(path)

    activity, _ = video_char.motion_activity(path, n_frames=acquire_frames)
    geometry = video_char.locate_clock(activity)
    band = video_char.measure_polar_band(path, geometry)
    flash_metric, polar = video_char.extract_features(path, geometry, band)

    samples, fs = mediaio.read_audio(path)

    return SourceFeatures(
        samples=samples,
        sample_rate=fs,
        polar=polar,
        flash_metric=flash_metric,
        fps=info.fps,
        geometry=geometry,
        polar_band=band,
        width=info.width,
        height=info.height,
        n_frames=len(polar),
        source_class="file",
        name=path.name,
    )

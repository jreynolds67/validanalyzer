"""Input sources (spec section 5.2a).

A source delivers luma frames and 16-channel audio. `build_features`
reduces them to the feature set every downstream stage consumes, so the
timing engine is identical whatever the source: the DeckLink capture (the
product), or the file reader kept in the separate `filemode` package for
offline work.

Memory posture: video is streamed and reduced to per-frame features as it
arrives, never held whole. A 21 s 720p source is ~1.2 GB of luma but only
~7 MB of polar vectors, and the real-time pipeline works the same way
(spec section 5.3, thread 3).

Timestamps: features are indexed by frame and sample. For live capture
those indices map to DeckLink hardware timestamps (spec 5.4); a file's
are exact and jitter-free and therefore NOT interchangeable with them --
a K_cal measured from a file must never be applied to live input (5.2a).
"""

from __future__ import annotations

from dataclasses import dataclass

import numpy as np

from tools.characterize import video as video_char
from tools.characterize.video import OpenFrames, VideoInfo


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
    source_class: str            # "live" | "file"
    name: str
    info: VideoInfo | None = None

    @property
    def frame_period_s(self) -> float:
        return 1.0 / self.fps


def build_features(
    open_frames: OpenFrames,
    info: VideoInfo,
    samples: np.ndarray,
    sample_rate: int,
    source_class: str,
    name: str,
) -> SourceFeatures:
    """Acquire the clock, then reduce every frame to features.

    Three passes over the video, all streaming: motion activity for clock
    acquisition, radial-band measurement, then feature extraction. The
    live path does the same thing once at lock-up and then continuously.
    """
    geometry, band = video_char.acquire(open_frames)
    flash_metric, polar = video_char.extract_features(open_frames(None), geometry, band)

    return SourceFeatures(
        samples=samples,
        sample_rate=sample_rate,
        polar=polar,
        flash_metric=flash_metric,
        fps=info.fps,
        geometry=geometry,
        polar_band=band,
        width=info.width,
        height=info.height,
        n_frames=len(polar),
        source_class=source_class,
        name=name,
        info=info,
    )

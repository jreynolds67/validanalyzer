"""File source: a media file reduced to core source features."""

from __future__ import annotations

from pathlib import Path

from filemode import mediaio
from filemode.video_file import open_frames
from tools.decode.source import SourceFeatures, build_features


def from_file(path: Path) -> SourceFeatures:
    path = Path(path)
    samples, fs = mediaio.read_audio(path)
    return build_features(
        open_frames(path), mediaio.video_info(path), samples, fs,
        source_class="file", name=path.name,
    )

"""Media decoding helpers for the characterization toolkit.

Everything goes through ffmpeg/ffprobe rather than a Python demuxer: the
reference material is ProRes/HEVC and we need exact sample counts and
frame timestamps, not a convenient API.
"""

from __future__ import annotations

import json
import subprocess
from dataclasses import dataclass
from pathlib import Path

import numpy as np


class MediaError(RuntimeError):
    pass


@dataclass(frozen=True)
class AudioInfo:
    sample_rate: int
    channels: int
    duration_s: float
    bits_per_sample: int | None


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


def probe(path: Path) -> dict:
    """Return the raw ffprobe JSON for a media file."""
    cmd = [
        "ffprobe", "-v", "error", "-print_format", "json",
        "-show_format", "-show_streams", str(path),
    ]
    result = subprocess.run(cmd, capture_output=True, text=True)
    if result.returncode != 0:
        raise MediaError(f"ffprobe failed on {path}: {result.stderr.strip()}")
    return json.loads(result.stdout)


def _stream(info: dict, codec_type: str) -> dict:
    for stream in info.get("streams", []):
        if stream.get("codec_type") == codec_type:
            return stream
    raise MediaError(f"no {codec_type} stream found")


def audio_info(path: Path) -> AudioInfo:
    stream = _stream(probe(path), "audio")
    bits = stream.get("bits_per_raw_sample")
    return AudioInfo(
        sample_rate=int(stream["sample_rate"]),
        channels=int(stream["channels"]),
        duration_s=float(stream["duration"]),
        bits_per_sample=int(bits) if bits not in (None, "N/A") else None,
    )


def video_info(path: Path) -> VideoInfo:
    stream = _stream(probe(path), "video")
    num, den = (int(x) for x in stream["avg_frame_rate"].split("/"))
    frame_count = stream.get("nb_frames")
    duration = float(stream["duration"])
    return VideoInfo(
        width=int(stream["width"]),
        height=int(stream["height"]),
        fps_num=num,
        fps_den=den,
        frame_count=int(frame_count) if frame_count not in (None, "N/A")
        else round(duration * num / den),
        duration_s=duration,
        field_order=stream.get("field_order", "unknown"),
        pix_fmt=stream.get("pix_fmt", "unknown"),
    )


def read_audio(path: Path) -> tuple[np.ndarray, int]:
    """Decode all audio channels as float64.

    Returns (samples[channel][n], sample_rate). Decoded as f32le and widened
    to float64 — the source is 24-bit, so float32 already holds it exactly
    and the widening only protects downstream accumulation.
    """
    info = audio_info(path)
    cmd = [
        "ffmpeg", "-v", "error", "-i", str(path),
        "-map", "0:a:0", "-f", "f32le", "-acodec", "pcm_f32le", "-",
    ]
    result = subprocess.run(cmd, capture_output=True)
    if result.returncode != 0:
        raise MediaError(f"ffmpeg audio decode failed: {result.stderr.decode().strip()}")

    interleaved = np.frombuffer(result.stdout, dtype="<f4")
    if interleaved.size % info.channels:
        raise MediaError(
            f"decoded {interleaved.size} samples, not divisible by "
            f"{info.channels} channels"
        )
    samples = interleaved.reshape(-1, info.channels).T.astype(np.float64)
    return samples, info.sample_rate


def read_video_luma(
    path: Path,
    max_frames: int | None = None,
) -> tuple[np.ndarray, VideoInfo]:
    """Decode video as full-range 8-bit luma planes.

    Returns (frames[n][height][width], info). Full-range conversion keeps the
    luma values comparable to the p10/p90 figures quoted in the spec, which
    were measured as 8-bit full-range.
    """
    info = video_info(path)
    cmd = ["ffmpeg", "-v", "error", "-i", str(path)]
    if max_frames is not None:
        cmd += ["-frames:v", str(max_frames)]
    cmd += [
        "-map", "0:v:0",
        "-vf", "scale=in_range=tv:out_range=pc",
        "-pix_fmt", "gray", "-f", "rawvideo", "-",
    ]
    result = subprocess.run(cmd, capture_output=True)
    if result.returncode != 0:
        raise MediaError(f"ffmpeg video decode failed: {result.stderr.decode().strip()}")

    frame_bytes = info.width * info.height
    total = len(result.stdout) // frame_bytes
    frames = np.frombuffer(result.stdout[: total * frame_bytes], dtype=np.uint8)
    return frames.reshape(total, info.height, info.width), info

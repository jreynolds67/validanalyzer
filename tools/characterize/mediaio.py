"""Media decoding helpers for the characterization toolkit.

Everything goes through ffmpeg/ffprobe rather than a Python demuxer: the
reference material is ProRes/HEVC and we need exact sample counts and
frame timestamps, not a convenient API.
"""

from __future__ import annotations

import json
import subprocess
import sys
import tempfile
from collections.abc import Iterator
from dataclasses import dataclass
from pathlib import Path

import numpy as np


class MediaError(RuntimeError):
    pass


# On Windows, a child process launched from a windowed app (the GUI, or a
# packaged build) gets its own console window, which flashes up for every
# ffmpeg call. Suppress it. Empty, and so a no-op, everywhere else.
NO_WINDOW: dict = (
    {"creationflags": subprocess.CREATE_NO_WINDOW}
    if sys.platform == "win32" else {}
)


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
    # ffprobe emits UTF-8. text=True alone would decode with the locale
    # code page (cp1252 on Windows) and choke on non-ASCII metadata.
    result = subprocess.run(cmd, capture_output=True, encoding="utf-8",
                            errors="replace", **NO_WINDOW)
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
    result = subprocess.run(cmd, capture_output=True, **NO_WINDOW)
    if result.returncode != 0:
        raise MediaError(f"ffmpeg audio decode failed: {result.stderr.decode(errors="replace").strip()}")

    interleaved = np.frombuffer(result.stdout, dtype="<f4")
    if interleaved.size % info.channels:
        raise MediaError(
            f"decoded {interleaved.size} samples, not divisible by "
            f"{info.channels} channels"
        )
    samples = interleaved.reshape(-1, info.channels).T.astype(np.float64)
    return samples, info.sample_rate


def iter_video_luma(
    path: Path,
    max_frames: int | None = None,
) -> "Iterator[np.ndarray]":
    """Stream video as full-range 8-bit luma planes, one frame at a time.

    A 21 s 720p file is ~1.2 GB of luma; holding it resident is neither
    necessary nor representative. Per-frame feature extraction is how the
    real-time pipeline works too (spec section 5.3, thread 3), so the
    characterization path deliberately mirrors it.
    """
    info = video_info(path)
    cmd = ["ffmpeg", "-v", "error", "-i", str(path)]
    if max_frames is not None:
        cmd += ["-frames:v", str(max_frames)]
    cmd += [
        "-map", "0:v:0",
        # Two things happen here, both load-bearing:
        #
        # 1. Full-range conversion, so luma is comparable to the 8-bit
        #    full-range figures used throughout the spec.
        # 2. Restoration of the coded raster. QuickTime files may carry a
        #    clean-aperture ('clap') atom, which ffmpeg applies at decode:
        #    the reference file probes as 1280x720 but decodes to 1248x702,
        #    cropped 16 px horizontally and 9 px vertically per side. A
        #    DeckLink delivers the full coded raster with no such crop, so
        #    measuring in the cropped frame would offset every coordinate
        #    by (16, 9) against the live signal. The pad expression undoes
        #    a centered crop exactly and is a no-op when none was applied.
        "-vf",
        f"scale=in_range=tv:out_range=pc,pad={info.width}:{info.height}"
        ":(ow-iw)/2:(oh-ih)/2",
        "-pix_fmt", "gray", "-f", "rawvideo", "-",
    ]

    frame_bytes = info.width * info.height
    # stderr goes to a temp file, not a pipe: nothing drains it while we
    # stream stdout, and a full stderr pipe blocks ffmpeg forever. Windows
    # pipes buffer ~4 KB (vs 64 KB on Linux), so a handful of decode
    # warnings is enough to deadlock there.
    errlog = tempfile.TemporaryFile()
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=errlog, **NO_WINDOW)
    try:
        while True:
            # A pipe read can return short without being at EOF, so fill
            # the frame explicitly. Treating a short read as EOF silently
            # truncates the stream (observed: 1214 of 1278 frames).
            chunks, remaining = [], frame_bytes
            while remaining > 0:
                buf = proc.stdout.read(remaining)
                if not buf:
                    break
                chunks.append(buf)
                remaining -= len(buf)
            if remaining > 0:
                break
            yield np.frombuffer(b"".join(chunks), dtype=np.uint8).reshape(
                info.height, info.width
            )
    finally:
        proc.stdout.close()
        proc.wait()
        errlog.close()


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
        # Two things happen here, both load-bearing:
        #
        # 1. Full-range conversion, so luma is comparable to the 8-bit
        #    full-range figures used throughout the spec.
        # 2. Restoration of the coded raster. QuickTime files may carry a
        #    clean-aperture ('clap') atom, which ffmpeg applies at decode:
        #    the reference file probes as 1280x720 but decodes to 1248x702,
        #    cropped 16 px horizontally and 9 px vertically per side. A
        #    DeckLink delivers the full coded raster with no such crop, so
        #    measuring in the cropped frame would offset every coordinate
        #    by (16, 9) against the live signal. The pad expression undoes
        #    a centered crop exactly and is a no-op when none was applied.
        "-vf",
        f"scale=in_range=tv:out_range=pc,pad={info.width}:{info.height}"
        ":(ow-iw)/2:(oh-ih)/2",
        "-pix_fmt", "gray", "-f", "rawvideo", "-",
    ]
    result = subprocess.run(cmd, capture_output=True, **NO_WINDOW)
    if result.returncode != 0:
        raise MediaError(f"ffmpeg video decode failed: {result.stderr.decode(errors="replace").strip()}")

    frame_bytes = info.width * info.height
    total = len(result.stdout) // frame_bytes
    frames = np.frombuffer(result.stdout[: total * frame_bytes], dtype=np.uint8)
    return frames.reshape(total, info.height, info.width), info


def read_preview(
    path: Path, max_width: int = 640, stride: int = 4
) -> tuple[np.ndarray, list[int], VideoInfo]:
    """Decode a downscaled, decimated copy of the video for display.

    Returns (frames[n][h][w], source_frame_indices, info). Preview only --
    never used for measurement, which always runs on the full-resolution
    coded raster. Decimating and downscaling keeps a 21 s 720p file to a
    few tens of MB instead of 1.2 GB.

    The same clean-aperture restoration is applied as in the measurement
    path, so overlay coordinates scale linearly to preview pixels.
    """
    info = video_info(path)
    scale = min(1.0, max_width / info.width)
    pw = int(round(info.width * scale)) // 2 * 2
    ph = int(round(info.height * scale)) // 2 * 2

    cmd = [
        "ffmpeg", "-v", "error", "-i", str(path), "-map", "0:v:0",
        "-vf",
        f"scale=in_range=tv:out_range=pc,pad={info.width}:{info.height}"
        f":(ow-iw)/2:(oh-ih)/2,"
        f"select=not(mod(n\\,{stride})),scale={pw}:{ph}",
        "-vsync", "0", "-pix_fmt", "gray", "-f", "rawvideo", "-",
    ]
    result = subprocess.run(cmd, capture_output=True, **NO_WINDOW)
    if result.returncode != 0:
        raise MediaError(f"preview decode failed: {result.stderr.decode(errors="replace").strip()}")

    frame_bytes = pw * ph
    total = len(result.stdout) // frame_bytes
    frames = np.frombuffer(result.stdout[: total * frame_bytes], dtype=np.uint8)
    frames = frames.reshape(total, ph, pw)
    return frames, [i * stride for i in range(total)], info

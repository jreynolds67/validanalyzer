"""Render a synthetic VALID file with a deliberately baked-in A/V offset.

    python -m tools.synth --offset-ms 12.5 --cycles 3 out.mov

Produces a ProRes + 16-channel PCM MOV whose audio is offset from its video
by a known amount, for validating the analyzer's file input mode (spec
section 5.2a).

The offset is applied as a band-limited fractional delay, so values that
are not a whole number of samples are represented exactly rather than
snapped to the sample grid.
"""

from __future__ import annotations

import argparse
import subprocess
import sys
import tempfile
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))

from tools.characterize import mediaio  # noqa: E402
from tools.synth.valid import (  # noqa: E402
    SynthConfig, checkfield_planes, clock_mask, synth_audio, synth_video,
)


def render(path: Path, cfg: SynthConfig, offset_ms: float, prores: bool) -> None:
    samples = synth_audio(cfg, offset_ms=offset_ms)

    with tempfile.TemporaryDirectory() as tmp:
        audio_path = Path(tmp) / "audio.f32"
        # Interleave to [n][channel] for raw PCM.
        samples.T.astype("<f4").tofile(audio_path)

        # The check field is defined in exact 10-bit YCbCr code values, so
        # it is fed to ffmpeg as 10-bit 4:2:2 and kept in that form. Grey
        # 8-bit input would lose both the chroma and the exact luma codes.
        pathological = cfg.background == "pathological"
        in_fmt = "yuv422p10le" if pathological else "gray"
        video_codec = (
            ["-c:v", "prores_ks", "-profile:v", "3", "-pix_fmt", "yuv422p10le"]
            if prores
            else ["-c:v", "ffv1", "-pix_fmt", in_fmt]
        )
        # 10-bit planes are limited range by construction; gray is full.
        color = (["-color_range", "tv", "-colorspace", "bt709",
                  "-color_primaries", "bt709", "-color_trc", "bt709"]
                 if pathological else [])

        cmd = [
            "ffmpeg", "-v", "error", "-y",
            # Video on stdin.
            "-f", "rawvideo", "-pix_fmt", in_fmt, *color,
            "-s", f"{cfg.width}x{cfg.height}",
            "-r", f"{cfg.fps_num}/{cfg.fps_den}",
            "-i", "pipe:0",
            # Audio from the temp file.
            "-f", "f32le", "-ar", str(cfg.sample_rate),
            "-ac", str(cfg.channels), "-i", str(audio_path),
            *video_codec,
            *color,
            "-c:a", "pcm_s24le",
            str(path),
        ]

        # stderr to a file, not a pipe: it is not drained while we feed
        # stdin, and a full stderr pipe (~4 KB on Windows) deadlocks ffmpeg.
        with open(Path(tmp) / "ffmpeg.log", "w+b") as errlog:
            proc = subprocess.Popen(cmd, stdin=subprocess.PIPE, stderr=errlog,
                                    **mediaio.NO_WINDOW)
            try:
                clock = clock_mask(cfg) if pathological else None
                for frame in synth_video(cfg):
                    if pathological:
                        for plane in checkfield_planes(cfg, frame, clock):
                            proc.stdin.write(plane.astype("<u2").tobytes())
                    else:
                        proc.stdin.write(frame.tobytes())
            finally:
                proc.stdin.close()
                proc.wait()
                errlog.seek(0)
                err = errlog.read().decode(errors="replace")
        if proc.returncode != 0:
            raise RuntimeError(f"ffmpeg failed: {err.strip()}")



def _utf8_stdout() -> None:
    """Print UTF-8 even when stdout is redirected on Windows.

    A redirected or piped stdout on Windows uses the ANSI code page
    (cp1252), which cannot encode characters like the delta in the
    report headers and raises UnicodeEncodeError mid-report.
    """
    for stream in (sys.stdout, sys.stderr):
        try:
            stream.reconfigure(encoding="utf-8", errors="replace")
        except (AttributeError, ValueError):
            pass

def main() -> int:
    _utf8_stdout()
    parser = argparse.ArgumentParser(prog="tools.synth")
    parser.add_argument("output", type=Path)
    parser.add_argument("--offset-ms", type=float, default=0.0,
                        help="A/V offset to bake in; positive = audio late")
    parser.add_argument("--cycles", type=int, default=3)
    parser.add_argument("--width", type=int, default=1280)
    parser.add_argument("--height", type=int, default=720)
    parser.add_argument("--fps", default="60000/1001",
                        help="frame rate as num/den, e.g. 50/1 or 60000/1001")
    parser.add_argument("--cycle-period", type=float, default=4.004)
    parser.add_argument("--background", choices=["pathological", "bars"],
                        default="pathological",
                        help="SDI check field (RP 178/198, default) or grey bars")
    parser.add_argument("--ffv1", action="store_true",
                        help="use lossless FFV1/MKV instead of ProRes")
    args = parser.parse_args()

    num, den = (int(v) for v in args.fps.split("/"))
    cfg = SynthConfig(
        width=args.width, height=args.height,
        fps_num=num, fps_den=den,
        cycle_period_s=args.cycle_period,
        n_cycles=args.cycles,
        background=args.background,
    )
    # Place the epoch off the frame grid so the file exercises sub-frame
    # interpolation rather than flattering the decoder.
    cfg.first_epoch_s = 1.0 + 0.37 * cfg.frame_period_s

    render(args.output, cfg, args.offset_ms, prores=not args.ffv1)
    print(f"Wrote {args.output}")
    print(f"  {cfg.width}x{cfg.height} @ {cfg.fps:.4f} fps, {cfg.n_frames} frames, "
          f"{cfg.channels} ch @ {cfg.sample_rate} Hz")
    print(f"  cycle period {cfg.cycle_period_s} s, epoch at {cfg.first_epoch_s:.6f} s "
          f"({0.37:.2f} of a frame off-grid)")
    print(f"  background: {cfg.background}")
    print(f"  baked-in A/V offset: {args.offset_ms:+.4f} ms (positive = audio late)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

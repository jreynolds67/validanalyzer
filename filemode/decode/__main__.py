"""Offset analyzer CLI for media files (filemode).

    python -m filemode.decode analyze <file> --profile docs/profiles/valid8_720p5994.json
    python -m filemode.decode compare A.mov B.mov --expect-delta-ms 19.8

Both commands use the same core measurement as the GUI and live input
(tools.decode.analysis), so the numbers agree everywhere.

Every number printed is RAW: no K_cal is applied, because a file source
cannot observe the capture-path skew that K_cal exists to absorb (spec
section 5.2a). A file reading 0.0 ms proves the decoder is correct, not
that the instrument is calibrated.
"""

from __future__ import annotations

import argparse
import sys
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))

from filemode.analysis import AnalysisResult, analyze_file  # noqa: E402


def _report(r: AnalysisResult) -> None:
    print(f"Source: {r.name}   [{r.source_class} input — UNCAL, raw offsets]")
    print(f"  {r.width}x{r.height} @ {r.fps:.4f} fps, {r.n_frames} frames")
    print(f"  {r.n_channels} ch @ {r.sample_rate} Hz")
    g = r.geometry
    print(f"  clock ({g.center_x:.1f}, {g.center_y:.1f}) r={g.ring_radius:.1f} px, "
          f"band {r.polar_band[0]:.0f}-{r.polar_band[1]:.0f} px")

    rate = f"{r.hand_rate_deg_per_frame:.4f}" if r.hand_rate_deg_per_frame else "--"
    rms = f"{r.hand_fit_rms_deg:.4f}" if r.hand_fit_rms_deg is not None else "--"
    print(f"\nVideo: {r.n_flashes} flash events, hand {rate} deg/frame (fit RMS {rms} deg)")
    if r.event_angle_deg is not None:
        print(f"  event hand angle {r.event_angle_deg:+.3f} deg ({r.event_angle_source})")
    if r.cycle_period_s:
        print(f"  measured cycle period {r.cycle_period_s:.6f} s")
    for w in r.warnings:
        print(f"  WARNING: {w}")

    print(f"\nPer-channel offset (method: {r.method}, + = audio late):")
    print(f"{'CH':>3} {'LEG':>6} {'FREQ Hz':>10} {'OFFSET ms':>12} {'N':>3} {'STATUS':>13}")
    for c in r.channels:
        leg = c.leg or "--"
        freq = f"{c.freq_hz:.2f}" if c.freq_hz else "--"
        off = f"{c.offset_ms:+.4f}" if c.offset_ms is not None else "--"
        print(f"{c.channel:>3} {leg:>6} {freq:>10} {off:>12} {c.n_events:>3} {c.status:>13}")

    if r.median_offset_ms is not None:
        print(f"\nMedian {r.median_offset_ms:+.4f} ms   spread {r.spread_us or 0:.1f} us   "
              f"n={len(r.measured)}")


def analyze(path: Path, profile: Path | None, method: str,
            event_angle_deg: float | None, expect_ms: float | None) -> int:
    r = analyze_file(path, profile_path=profile, method=method,
                     event_angle_deg=event_angle_deg)
    _report(r)
    if r.median_offset_ms is None:
        print("\nNo channels measured.")
        return 1
    if expect_ms is not None:
        err = r.median_offset_ms - expect_ms
        print(f"\nBaked-in offset {expect_ms:+.4f} ms  ->  difference {err:+.4f} ms")
        print("  INFORMATIONAL ONLY -- deliberately not a pass/fail.")
        print("  This reading is raw and uncalibrated, so it carries the decoder's")
        print("  own constant bias plus the file's intrinsic A/V relationship.")
        print("  For a real verdict use: python -m filemode.decode compare A B "
              "--expect-delta-ms X")
    return 0


def compare(a: Path, b: Path, profile: Path | None, method: str,
            expect_delta_ms: float | None, tolerance_ms: float) -> int:
    """Differential validation between two files.

    The bias-free test. Both files carry the same constant decoder bias and
    the same intrinsic A/V relationship, so differencing them cancels
    everything K_cal would absorb and leaves only the decoder's ability to
    track a change in offset.
    """
    ra = analyze_file(a, profile_path=profile, method=method)
    rb = analyze_file(b, profile_path=profile, method=method)
    for r in (ra, rb):
        if r.median_offset_ms is None:
            print(f"{r.name}: no channels measured")
            return 1
    delta = rb.median_offset_ms - ra.median_offset_ms

    for tag, r in (("A", ra), ("B", rb)):
        print(f"{tag}  {r.name:40s} {r.median_offset_ms:+10.4f} ms  "
              f"(spread {r.spread_us or 0:5.1f} us)")
    print(f"\nmeasured delta (B - A): {delta:+.4f} ms")
    if expect_delta_ms is None:
        return 0

    err = delta - expect_delta_ms
    ok = abs(err) <= tolerance_ms
    print(f"expected delta        : {expect_delta_ms:+.4f} ms")
    print(f"error                 : {err:+.4f} ms   "
          f"[{'PASS' if ok else 'FAIL'} at {tolerance_ms} ms]")
    return 0 if ok else 2


def _utf8_stdout() -> None:
    """Print UTF-8 even when stdout is redirected on Windows (cp1252)."""
    for stream in (sys.stdout, sys.stderr):
        try:
            stream.reconfigure(encoding="utf-8", errors="replace")
        except (AttributeError, ValueError):
            pass


def main() -> int:
    _utf8_stdout()
    parser = argparse.ArgumentParser(prog="filemode.decode")
    sub = parser.add_subparsers(dest="command", required=True)

    p = sub.add_parser("analyze", help="measure A/V offset from a media file")
    p.add_argument("path", type=Path)
    p.add_argument("--profile", type=Path, default=None, dest="profile_path",
                   help="source profile JSON; supplies the event hand angle "
                        "(strongly recommended)")
    p.add_argument("--event-angle-deg", type=float, default=None,
                   help="override the event hand angle")
    p.add_argument("--method", choices=("hand", "flash"), default="hand")
    p.add_argument("--expect-ms", type=float, default=None,
                   help="informational comparison against a baked-in offset")

    c = sub.add_parser("compare", help="differential validation between two files")
    c.add_argument("file_a", type=Path)
    c.add_argument("file_b", type=Path)
    c.add_argument("--profile", type=Path, default=None, dest="profile_path")
    c.add_argument("--method", choices=("hand", "flash"), default="hand")
    c.add_argument("--expect-delta-ms", type=float, default=None,
                   help="expected (B - A) offset difference")
    c.add_argument("--tolerance-ms", type=float, default=0.1)

    args = parser.parse_args()
    if args.command == "analyze":
        return analyze(args.path, args.profile_path, args.method,
                       args.event_angle_deg, args.expect_ms)
    return compare(args.file_a, args.file_b, args.profile_path, args.method,
                   args.expect_delta_ms, args.tolerance_ms)


if __name__ == "__main__":
    raise SystemExit(main())

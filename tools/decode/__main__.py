"""Offset analyzer CLI — file input mode (spec section 5.2a).

    python -m tools.decode analyze <file> [--expect-ms 12.5]

Measures per-channel A/V offset from a media file. Use --expect-ms to
validate against a file with a deliberately baked-in offset.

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

import json  # noqa: E402

from tools.characterize import video as video_char  # noqa: E402
from tools.decode import pipeline, source  # noqa: E402


def analyze(path: Path, expect_ms: float | None, method: str,
            event_angle_deg: float | None = None) -> int:
    feats = source.from_file(path)

    print(f"Source: {feats.name}   [{feats.source_class} input — UNCAL, raw offsets]")
    print(f"  {feats.width}x{feats.height} @ {feats.fps:.4f} fps, {feats.n_frames} frames")
    print(f"  {feats.samples.shape[0]} ch @ {feats.sample_rate} Hz")

    g = feats.geometry
    print(f"  clock ({g.center_x:.1f}, {g.center_y:.1f}) r={g.ring_radius:.1f} px, "
          f"band {feats.polar_band[0]:.0f}-{feats.polar_band[1]:.0f} px")

    from tools.characterize.mediaio import video_info
    info = video_info(path)
    flashes = video_char.detect_flashes(feats.flash_metric, info)
    flash_epochs = [e.vertex_frame / feats.fps for e in flashes]

    if event_angle_deg is not None:
        event_angle = event_angle_deg
        angle_source = "from profile"
    else:
        event_angle = pipeline.calibrate_event_angle(
            feats.polar, feats.fps, flash_epochs
        )
        angle_source = "calibrated from flash"
    hand_epochs, rate, rms = pipeline.hand_epochs_from_polar(
        feats.polar, feats.fps,
        event_angle_deg=event_angle if event_angle is not None else -90.0,
    )

    period = None
    if len(flash_epochs) > 1:
        period = float(np.median(np.diff(flash_epochs)))
    elif len(hand_epochs) > 1:
        period = float(np.median(np.diff(hand_epochs)))

    print(f"\nVideo: {len(flashes)} flash events, hand {rate:.4f} deg/frame "
          f"(fit RMS {rms:.4f} deg)")
    if event_angle is not None:
        print(f"  event hand angle {event_angle:+.3f} deg ({angle_source})")
    if period:
        print(f"  measured cycle period {period:.6f} s")

    v_epochs = hand_epochs if method == "hand" else flash_epochs
    if not v_epochs:
        print(f"\nNo video epochs via '{method}' — cannot measure.")
        return 1
    if method == "hand" and not hand_epochs:
        print("  hand tracking unavailable; falling back to flash")
        v_epochs = flash_epochs

    period = period or 4.004
    half = period / 2.0

    print(f"\nPer-channel offset (method: {method}, + = audio late):")
    print(f"{'CH':>3} {'LEG':>6} {'FREQ Hz':>10} {'OFFSET ms':>12} {'N':>3} {'STATUS':>8}")
    values = []
    for ch in range(1, feats.samples.shape[0] + 1):
        epochs, leg, f0 = pipeline.audio_epochs(feats.samples, feats.sample_rate, ch)
        if not epochs:
            print(f"{ch:>3} {'--':>6} {'--':>10} {'--':>12} {0:>3} {'NO_TONE':>8}")
            continue
        deltas = [
            a - min(v_epochs, key=lambda v: abs(a - v))
            for a in epochs
            if abs(a - min(v_epochs, key=lambda v: abs(a - v))) <= half
        ]
        if not deltas:
            print(f"{ch:>3} {str(leg):>6} {f0:>10.2f} {'--':>12} {0:>3} {'ACQUIRING':>8}")
            continue
        off = float(np.median(deltas)) * 1000.0
        values.append(off)
        status = "LOCKED" if len(deltas) >= 3 else "ACQUIR"
        print(f"{ch:>3} {str(leg):>6} {f0:>10.2f} {off:>+12.4f} {len(deltas):>3} {status:>8}")

    if not values:
        print("\nNo channels measured.")
        return 1

    arr = np.array(values)
    print(f"\nMedian {np.median(arr):+.4f} ms   spread {np.ptp(arr) * 1000:.1f} us   "
          f"n={len(arr)}")

    if expect_ms is not None:
        err = float(np.median(arr)) - expect_ms
        print(f"\nBaked-in offset {expect_ms:+.4f} ms  ->  difference {err:+.4f} ms")
        print("  INFORMATIONAL ONLY -- deliberately not a pass/fail.")
        print("  This reading is raw and uncalibrated, so it carries the decoder's")
        print("  own constant bias plus the file's intrinsic A/V relationship. On")
        print("  hardware K_cal absorbs exactly that (spec 8.1). Judging an absolute")
        print("  reading against a known offset conflates bias with error.")
        print("  For a real verdict use: python -m tools.decode compare A B "
              "--expect-delta-ms X")
    return 0


def measure_file(path: Path, method: str) -> tuple[float, list[float]]:
    """Median offset in ms and the per-channel values, from a file."""
    feats = source.from_file(path)
    from tools.characterize.mediaio import video_info

    flashes = video_char.detect_flashes(feats.flash_metric, video_info(path))
    flash_epochs = [e.vertex_frame / feats.fps for e in flashes]
    angle = pipeline.calibrate_event_angle(feats.polar, feats.fps, flash_epochs)
    hand, _rate, _rms = pipeline.hand_epochs_from_polar(
        feats.polar, feats.fps,
        event_angle_deg=angle if angle is not None else -90.0,
    )

    v_epochs = (hand or flash_epochs) if method == "hand" else flash_epochs
    if not v_epochs:
        raise RuntimeError(f"{path.name}: no video epochs detected")

    period = (
        float(np.median(np.diff(flash_epochs))) if len(flash_epochs) > 1 else 4.004
    )
    half = period / 2.0

    values = []
    for ch in range(1, feats.samples.shape[0] + 1):
        epochs, _leg, _f0 = pipeline.audio_epochs(feats.samples, feats.sample_rate, ch)
        deltas = [
            a - min(v_epochs, key=lambda v: abs(a - v))
            for a in epochs
            if abs(a - min(v_epochs, key=lambda v: abs(a - v))) <= half
        ]
        if deltas:
            values.append(float(np.median(deltas)) * 1000.0)
    if not values:
        raise RuntimeError(f"{path.name}: no channels measured")
    return float(np.median(values)), values


def compare(a: Path, b: Path, expect_delta_ms: float | None, method: str,
            tolerance_ms: float) -> int:
    """Differential validation between two files.

    The bias-free test. Both files carry the same constant decoder bias and
    the same intrinsic A/V relationship, so differencing them cancels
    everything K_cal would absorb and leaves only the decoder's ability to
    track a change in offset -- which is the property that actually matters
    and the one an absolute reading cannot isolate.
    """
    med_a, vals_a = measure_file(a, method)
    med_b, vals_b = measure_file(b, method)
    delta = med_b - med_a

    print(f"A  {a.name:40s} {med_a:+10.4f} ms  (spread {np.ptp(vals_a) * 1000:5.1f} us)")
    print(f"B  {b.name:40s} {med_b:+10.4f} ms  (spread {np.ptp(vals_b) * 1000:5.1f} us)")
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
    parser = argparse.ArgumentParser(prog="tools.decode")
    sub = parser.add_subparsers(dest="command", required=True)

    p = sub.add_parser("analyze", help="measure A/V offset from a media file")
    p.add_argument("path", type=Path)
    p.add_argument("--expect-ms", type=float, default=None,
                   help="validate against a known baked-in offset")
    p.add_argument("--method", choices=("hand", "flash"), default="hand",
                   help="video epoch source (default: hand, sub-frame at any rate)")
    p.add_argument("--profile", type=Path, default=None, dest="profile_path",
                   help="source profile JSON; supplies the event hand angle, "
                        "which keeps the reading robust to plant video "
                        "processing (strongly recommended)")
    p.add_argument("--event-angle-deg", type=float, default=None,
                   help="use a profile-supplied event hand angle instead of "
                        "calibrating it from the flash on this file")

    c = sub.add_parser("compare", help="differential validation between two files")
    c.add_argument("file_a", type=Path)
    c.add_argument("file_b", type=Path)
    c.add_argument("--expect-delta-ms", type=float, default=None,
                   help="expected (B - A) offset difference")
    c.add_argument("--tolerance-ms", type=float, default=0.1)
    c.add_argument("--method", choices=("hand", "flash"), default="hand")

    args = parser.parse_args()
    if args.command == "analyze":
        angle = args.event_angle_deg
        if angle is None and args.profile_path:
            data = json.loads(Path(args.profile_path).read_text(encoding="utf-8"))
            angle = data.get("video", {}).get("event_hand_angle_deg")
        return analyze(args.path, args.expect_ms, args.method, angle)
    if args.command == "compare":
        return compare(args.file_a, args.file_b, args.expect_delta_ms,
                       args.method, args.tolerance_ms)
    return 1


if __name__ == "__main__":
    raise SystemExit(main())

"""Characterization CLI.

    python -m tools.characterize audio media/valid_ref_720p5994.mov

Re-derives the signal specification from a recording. Where the spec quotes
a value, the report shows the deviation -- this is how we find out whether
the spec is right, so nothing here reads expected values as input.
"""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))

from tools.characterize import audio as audio_char  # noqa: E402
from tools.characterize import mediaio  # noqa: E402
from tools.characterize import profile  # noqa: E402


# Values asserted in docs/ANALYZER_SPEC.md section 3, for comparison only.
SPEC_FREQS = {
    (1, 2): 979.520, (3, 4): 432.567, (5, 6): 989.510, (7, 8): 436.563,
    (9, 10): 1005.245, (11, 12): 444.306, (13, 14): 1013.986, (15, 16): 448.551,
}
SPEC_CYCLES = {
    (1, 2): 3922, (3, 4): 1732, (5, 6): 3962, (7, 8): 1748,
    (9, 10): 4025, (11, 12): 1779, (13, 14): 4060, (15, 16): 1796,
}
SPEC_PERIOD_S = 4.004
SPEC_GAP_MS = 375.0


def spec_value(table: dict, channel: int):
    for channels, value in table.items():
        if channel in channels:
            return value
    return None


def fmt(value, spec, unit: str, places: int = 3) -> str:
    if value is None:
        return "--"
    text = f"{value:.{places}f}{unit}"
    if spec is None:
        return text
    delta = value - spec
    return f"{text} ({delta:+.{places}f})"


def report_audio(
    path: Path,
    json_out: Path | None,
    profile_out: Path | None = None,
    profile_name: str | None = None,
) -> int:
    info = mediaio.audio_info(path)
    print(f"Source: {path.name}")
    print(
        f"  {info.channels} ch, {info.sample_rate} Hz, "
        f"{info.bits_per_sample or '?'}-bit, {info.duration_s:.4f} s\n"
    )

    samples, fs = mediaio.read_audio(path)
    results = audio_char.characterize(samples, fs)

    header = (
        f"{'CH':>3} {'FREQ Hz (Δspec)':>22} {'LEG':>5} "
        f"{'PERIOD s (Δspec)':>22} {'GAP ms (Δspec)':>20} "
        f"{'CYC/SEQ':>16} {'DECAY':>8} {'ATTACK':>9} {'PEAK':>9}"
    )
    print(header)
    print("-" * len(header))

    periods, decays, attacks, gaps = [], [], [], []
    for r in results:
        if not r.has_tone:
            print(f"{r.channel:>3} {'no tone':>22}")
            continue

        f_spec = spec_value(SPEC_FREQS, r.channel)
        c_spec = spec_value(SPEC_CYCLES, r.channel)

        cyc = "--"
        if r.cycles_per_seq is not None:
            mark = "ok" if abs(r.cycles_per_seq_error) < 0.02 else "OFF"
            match = "" if c_spec is None else ("=" if c_spec == r.cycles_per_seq_int else "!")
            cyc = f"{r.cycles_per_seq_int}{match} {mark}"

        print(
            f"{r.channel:>3} {fmt(r.freq_hz, f_spec, '', 3):>22} {r.leg or '--':>5} "
            f"{fmt(r.cycle_period_s, SPEC_PERIOD_S, '', 5):>22} "
            f"{fmt(r.gap_duration_ms, SPEC_GAP_MS, '', 1):>20} "
            f"{cyc:>16} "
            f"{(f'{r.gate.decay_samples}sp' if r.gate and r.gate.decay_samples is not None else '--'):>8} "
            f"{(f'{r.gate.attack_samples}sp {r.gate.gate_type}' if r.gate and r.gate.attack_samples is not None else '--'):>9} "
            f"{(f'{r.peak_dbfs:.1f}dB' if r.peak_dbfs else '--'):>9}"
        )

        if r.cycle_period_s:
            periods.append(r.cycle_period_s)
        if r.gap_duration_ms:
            gaps.append(r.gap_duration_ms)
        if r.gate and r.gate.decay_90_10_ms:
            decays.append(r.gate.decay_90_10_ms)
        if r.gate and r.gate.attack_10_90_ms:
            attacks.append(r.gate.attack_10_90_ms)

    print("\nAggregate:")
    if periods:
        print(
            f"  cycle period   {np.mean(periods):.6f} s  "
            f"(spread {np.ptp(periods) * 1e6:.1f} us, spec {SPEC_PERIOD_S})"
        )
    if gaps:
        print(f"  gap duration   {np.mean(gaps):.2f} ms  (range {min(gaps):.2f}-{max(gaps):.2f}, spec {SPEC_GAP_MS})")
    if decays:
        print(
            f"  gate decay     {np.mean(decays):.3f} ms  "
            f"(range {min(decays):.3f}-{max(decays):.3f}, spec ~0.6)"
        )
    if attacks:
        print(
            f"  gate attack    {np.mean(attacks):.3f} ms  "
            f"(range {min(attacks):.3f}-{max(attacks):.3f}, spec ~29 -- SPEC DISPUTED)"
        )
    types = [r.gate.gate_type for r in results if r.gate and r.gate.gate_type]
    if types:
        kinds = {t: types.count(t) for t in set(types)}
        print(f"  gate type      {kinds}  (hard = single-sample mute, no ramp)")

    lefts = [r for r in results if r.leg == "left"]
    rights = [r for r in results if r.leg == "right"]
    print(f"  legs           {len(lefts)} left, {len(rights)} right")

    if lefts:
        epochs = [r.gap_starts_s[0] for r in lefts if r.gap_starts_s]
        if len(epochs) > 1:
            print(
                f"  epoch spread   {np.ptp(epochs) * 1e6:.1f} us across "
                f"{len(epochs)} left legs (spec ~10 us)"
            )

    if json_out:
        json_out.parent.mkdir(parents=True, exist_ok=True)
        json_out.write_text(
            json.dumps(
                {
                    "source": path.name,
                    "sample_rate": fs,
                    "channels": [r.to_dict() for r in results],
                },
                indent=2,
            ),
            encoding="utf-8",
        )
        print(f"\nWrote {json_out}")

    if profile_out:
        prof = profile.build_audio_profile(
            results, name=profile_name or path.stem
        )
        profile.write_profile(prof, profile_out)
        print(f"Wrote profile {profile_out}")
    return 0


def report_video(
    path: Path, cross_check: bool, profile_out: Path | None = None
) -> int:
    from tools.characterize import video as video_char

    r = video_char.characterize(path)
    g = r.geometry
    info = r.info
    print(f"Source: {path.name}")
    print(f"  {info.width}x{info.height} @ {info.fps:.4f} fps, {info.frame_count} frames, "
          f"{info.field_order}\n")

    print("Clock geometry (auto-acquired, spec 6.6 step 1):")
    print(f"  center        ({g.center_x:.2f}, {g.center_y:.2f})   "
          f"raster center ({(g.width - 1) / 2:.1f}, {(g.height - 1) / 2:.1f})")
    print(f"  fraction      ({g.center_fraction[0]:.4f}, {g.center_fraction[1]:.4f})"
          f"   spec (0.4867, 0.4924)")
    print(f"  ring radius   {g.ring_radius:.2f} px  "
          f"({g.radius_fraction:.4f} x height, spec 0.1972)")

    print(f"\nFlash events: {len(r.flashes)}")
    for e in r.flashes:
        print(f"  vertex frame {e.vertex_frame:9.3f}  t = {e.vertex_time_s:9.5f} s  "
              f"depth {e.depth:.4f}  width {e.width_frames:.0f} fr")
    if len(r.flashes) > 1:
        gaps = np.diff([e.vertex_frame for e in r.flashes])
        print(f"  spacing {[round(x, 3) for x in gaps]} frames")
        print(f"  period  {r.cycle_period_s:.6f} s  (audio measures 4.004000 s)")

    print("\nHand tracking (spec 6.6 step 4):")
    print(f"  rate      {r.hand_rate_deg_per_frame:.4f} deg/frame  (spec 1.499)")
    print(f"  fit RMS   {r.hand_fit_rms_deg:.4f} deg  (spec target < 1.0)")
    if r.hand_rate_deg_per_frame:
        rev = 360.0 / r.hand_rate_deg_per_frame
        print(f"  implies   {rev:.2f} frames/revolution = "
              f"{rev * info.frame_period_s:.6f} s")
        print(f"  1 deg     = {info.frame_period_s * 1000 / r.hand_rate_deg_per_frame:.2f} ms")

    if cross_check and r.flashes:
        print("\nDecode rule (spec 3.4): tone-gap start == flash vertex")
        samples, fs = mediaio.read_audio(path)
        results = audio_char.characterize(samples, fs)
        lefts = [x for x in results if x.leg == "left" and x.gap_starts_s]
        if not lefts:
            print("  no left legs found; cannot cross-check")
            return 0
        epochs = np.array([x.gap_starts_s[0] for x in lefts])
        audio_epoch = float(np.median(epochs))
        video_epoch = min(
            (e.vertex_time_s for e in r.flashes),
            key=lambda t: abs(t - audio_epoch),
        )
        delta_ms = (audio_epoch - video_epoch) * 1000.0
        frame_ms = info.frame_period_s * 1000.0
        print(f"  audio left-gap epoch  {audio_epoch:9.5f} s  "
              f"(frame {audio_epoch / info.frame_period_s:8.3f})")
        print(f"  video flash vertex    {video_epoch:9.5f} s  "
              f"(frame {video_epoch / info.frame_period_s:8.3f})")
        print(f"  difference            {delta_ms:+.3f} ms  "
              f"({delta_ms / frame_ms:+.4f} frame)")
        print(f"  inter-channel spread  {np.ptp(epochs) * 1e6:.1f} us")
        print("\n  NOTE: this difference is the file's intrinsic A/V relationship,")
        print("  not an instrument reading. It contains no capture-path skew,")
        print("  so it is not K_cal and cannot be used as one (spec 8.1).")

    if profile_out:
        block = profile.build_video_profile(r, r.polar_band)
        profile.write_profile({"video": block}, profile_out)
        print(f"\nWrote video block to {profile_out}")
    return 0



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
    parser = argparse.ArgumentParser(prog="characterize")
    sub = parser.add_subparsers(dest="command", required=True)

    p_audio = sub.add_parser("audio", help="characterize the audio sequence")
    p_audio.add_argument("path", type=Path)
    p_audio.add_argument("--json", type=Path, default=None, dest="json_out")
    p_audio.add_argument(
        "--profile", type=Path, default=None, dest="profile_out",
        help="write a source-profile JSON derived from the measurements",
    )
    p_audio.add_argument("--profile-name", default=None)

    p_video = sub.add_parser("video", help="characterize the video clock")
    p_video.add_argument("path", type=Path)
    p_video.add_argument(
        "--profile", type=Path, default=None, dest="profile_out",
        help="merge measured video geometry into a source-profile JSON",
    )
    p_video.add_argument(
        "--no-cross-check", action="store_false", dest="cross_check",
        help="skip the audio/video decode-rule verification",
    )

    args = parser.parse_args()
    if args.command == "video":
        return report_video(args.path, args.cross_check, args.profile_out)
    if args.command == "audio":
        return report_audio(
            args.path, args.json_out, args.profile_out, args.profile_name
        )
    return 1


if __name__ == "__main__":
    raise SystemExit(main())

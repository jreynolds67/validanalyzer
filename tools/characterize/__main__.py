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
            )
        )
        print(f"\nWrote {json_out}")

    if profile_out:
        prof = profile.build_audio_profile(
            results, name=profile_name or path.stem
        )
        profile.write_profile(prof, profile_out)
        print(f"Wrote profile {profile_out}")
    return 0


def main() -> int:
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

    args = parser.parse_args()
    if args.command == "audio":
        return report_audio(
            args.path, args.json_out, args.profile_out, args.profile_name
        )
    return 1


if __name__ == "__main__":
    raise SystemExit(main())

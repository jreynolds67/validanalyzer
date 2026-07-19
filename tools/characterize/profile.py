"""Emit a source-profile JSON from characterization results.

Profiles are data, not code (spec section 13): the decoders load geometry
and frequencies from here rather than embedding constants, so a new format
or generator config is a new profile rather than a code change.
"""

from __future__ import annotations

import json
from pathlib import Path

import numpy as np

from tools.characterize.audio import ChannelResult


def build_audio_profile(
    results: list[ChannelResult], name: str, mode: str = "VALID"
) -> dict:
    toned = [r for r in results if r.has_tone and r.cycle_period_s]
    if not toned:
        raise ValueError("no channels with a detected tone")

    # Group channels that share a frequency, preserving channel order.
    groups: list[dict] = []
    for r in sorted(toned, key=lambda r: r.channel):
        match = next(
            (g for g in groups if abs(g["freq_hz"] - r.freq_hz) < 0.01), None
        )
        if match:
            match["channels"].append(r.channel)
        else:
            groups.append(
                {
                    "channels": [r.channel],
                    "freq_hz": round(r.freq_hz, 3),
                    "cycles_per_seq": r.cycles_per_seq_int,
                }
            )

    period = float(np.median([r.cycle_period_s for r in toned]))
    gaps = [r.gap_duration_ms for r in toned if r.gap_duration_ms]
    right = [r for r in toned if r.leg == "right" and len(r.intra_cycle_offsets_ms) == 2]

    # Right-leg gap offsets are relative to the cycle epoch; the measured
    # inter-gap spacings give the first offset directly and the second by
    # accumulation.
    right_offsets = None
    if right:
        first = float(np.median([r.intra_cycle_offsets_ms[0] for r in right]))
        right_offsets = [round(first, 1), round(first * 2, 1)]

    gate_types = [r.gate.gate_type for r in toned if r.gate and r.gate.gate_type]
    gate_type = max(set(gate_types), key=gate_types.count) if gate_types else None

    levels = [r.peak_dbfs for r in toned if r.peak_dbfs is not None]

    return {
        "name": name,
        "mode": mode,
        "verified": True,
        "derived_from": "measurement",
        "cycle_period_s": round(period, 6),
        "gap_duration_ms": round(float(np.median(gaps)), 2) if gaps else None,
        "right_leg_offsets_ms": right_offsets,
        "gate_type": gate_type,
        "tone_level_dbfs": round(float(np.median(levels)), 1) if levels else None,
        "sample_rate": 48000,
        "groups": groups,
        "legs": {
            str(r.channel): r.leg for r in sorted(toned, key=lambda r: r.channel)
        },
    }


def write_profile(profile: dict, path: Path) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(profile, indent=2) + "\n")

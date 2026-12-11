"""Guard against a stale committed profile (regression).

A source profile stores the event hand angle, which the decoder trusts in
place of per-file calibration (for robustness to plant video processing).
If that stored angle drifts out of sync with the tracker code that
consumes it, every reading is silently offset -- on the production
reference a 0.3 deg staleness became a 3.4 ms error while the UI still
showed all channels green and LOCKED. Nothing in normal operation catches
that, because the wrong number looks exactly like a right one.

This test caught exactly that. It needs the reference media, and no-ops if
it is absent.

    ./.venv/bin/python filemode/tests/test_profile_consistency.py
"""

from __future__ import annotations

import json
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]  # repository: media/, docs/
sys.path.insert(0, str(ROOT / "python_deprecated"))

REFERENCE = ROOT / "media/valid_ref_720p5994.mov"
PROFILE = ROOT / "docs/profiles/valid8_720p5994.json"

# The reference's intrinsic A/V relationship, established independently by
# the M2 characterization flash cross-check (docs/FINDINGS.md section 3.1).
EXPECTED_MS = 0.47
TOLERANCE_MS = 0.15

REGEN = ("  python -m filemode.characterize video "
         "media/valid_ref_720p5994.mov --profile "
         "docs/profiles/valid8_720p5994.json")


def test_committed_profile_reads_reference_correctly():
    if not REFERENCE.exists():
        return
    from filemode import analysis

    r = analysis.analyze_file(REFERENCE, profile_path=PROFILE)
    assert r.median_offset_ms is not None, "no channels measured"
    err = abs(r.median_offset_ms - EXPECTED_MS)
    assert err <= TOLERANCE_MS, (
        f"reference reads {r.median_offset_ms:+.4f} ms via the committed "
        f"profile, {err:.3f} ms from the expected {EXPECTED_MS:+.2f} ms. "
        f"The profile's event angle is likely stale; regenerate:\n{REGEN}"
    )


def test_profile_event_angle_matches_current_code():
    """The stored angle must equal what current code calibrates on clean signal."""
    if not REFERENCE.exists():
        return
    from filemode import video_file as vc

    stored = json.loads(PROFILE.read_text(encoding="utf-8"))["video"].get("event_hand_angle_deg")
    assert stored is not None, "profile has no event_hand_angle_deg"

    fresh = vc.characterize(REFERENCE).event_hand_angle_deg
    assert fresh is not None
    # 0.05 deg ~= 0.55 ms: tight enough to catch drift, loose enough for
    # numerical noise in the fit.
    assert abs(stored - fresh) <= 0.05, (
        f"stored event angle {stored:.3f} deg differs from freshly computed "
        f"{fresh:.3f} deg by {abs(stored - fresh):.3f} deg; profile is stale.\n{REGEN}"
    )


if __name__ == "__main__":
    if not REFERENCE.exists():
        print("reference media not present — skipping")
        raise SystemExit(0)
    test_committed_profile_reads_reference_correctly()
    test_profile_event_angle_matches_current_code()
    print("profile consistency: PASS")

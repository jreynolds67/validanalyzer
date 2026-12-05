"""Export test vectors from the frozen Python reference for the C++ port.

The Python core is frozen (spec 5.2c) and serves as an independent oracle:
the C++ decoder is accepted only when it reproduces these outputs from the
same inputs. Each case is written to build/vectors/<case>/:

  audio.f64   raw little-endian float64, channel-major [channels][n]
  meta.json   sample rate, shape, left-gate lead, and per channel the
              reference f0, leg, every gap's coarse / stage-1 / final edge
              time, and the resulting cycle epochs.
  expected.txt  the same, line-oriented, for the C++ tests (no JSON
              parser there). Floats are written with repr (round-trip).

Synthetic cases are always written. The production reference is written
too if media/valid_ref_720p5994.mov exists and the optional filemode
package (ffmpeg reader) is installed. Vectors are generated, not committed:
the reference media stays out of git.

Run:  ./.venv/bin/python tests/export_vectors.py [--out build/vectors]
"""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

import numpy as np

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))

from tools.characterize import audio as audio_char  # noqa: E402
from tools.decode import pipeline  # noqa: E402
from tests.support.valid_signal import SynthConfig, synth_audio  # noqa: E402

REFERENCE_MEDIA = ROOT / "media" / "valid_ref_720p5994.mov"
REFERENCE_PROFILE = ROOT / "docs" / "profiles" / "valid8_720p5994.json"


def _channel_record(samples: np.ndarray, fs: int, ch: int, lead: int) -> dict:
    x = samples[ch - 1]
    epochs, leg, f0 = pipeline.audio_epochs(samples, fs, ch, left_gate_lead_samples=lead)
    gaps = []
    if f0 is not None and np.isfinite(f0):
        env = audio_char.narrowband_envelope(x, fs, f0)
        for g0, g1 in audio_char.find_gaps(env, fs):
            s1 = pipeline.refine_gap_start(x, fs, g0, f0)
            gaps.append({
                "coarse_start_s": g0,
                "coarse_end_s": g1,
                "stage1_s": s1,
                "final_s": pipeline.fit_gap_start(x, fs, s1, f0),
            })
    return {
        "channel": ch,
        "f0_hz": None if f0 is None or not np.isfinite(f0) else float(f0),
        "leg": leg,
        "gaps": gaps,
        "epochs_s": [float(e) for e in epochs],
    }


def write_case(out: Path, name: str, samples: np.ndarray, fs: int, lead: int,
               extra: dict | None = None) -> None:
    case = out / name
    case.mkdir(parents=True, exist_ok=True)
    data = np.ascontiguousarray(samples, dtype="<f8")
    data.tofile(case / "audio.f64")
    meta = {
        "name": name,
        "sample_rate": fs,
        "channels": int(data.shape[0]),
        "samples_per_channel": int(data.shape[1]),
        "left_gate_lead_samples": lead,
        "reference_commit_note": "frozen Python reference, spec 5.2c",
        "channels_expected": [
            _channel_record(data, fs, ch, lead) for ch in range(1, data.shape[0] + 1)
        ],
    }
    if extra:
        meta.update(extra)
    (case / "meta.json").write_text(json.dumps(meta, indent=1) + "\n", encoding="utf-8")
    lines = [f"case {name} {fs} {meta['channels']} {meta['samples_per_channel']} {lead}"]
    for rec in meta["channels_expected"]:
        f0 = "nan" if rec["f0_hz"] is None else repr(rec["f0_hz"])
        lines.append(f"channel {rec['channel']} {f0} {rec['leg'] or 'none'} "
                     f"{len(rec['gaps'])} {len(rec['epochs_s'])}")
        for g in rec["gaps"]:
            lines.append("gap " + " ".join(repr(float(g[k])) for k in
                         ("coarse_start_s", "coarse_end_s", "stage1_s", "final_s")))
        for e in rec["epochs_s"]:
            lines.append(f"epoch {e!r}")
    (case / "expected.txt").write_text("\n".join(lines) + "\n", encoding="utf-8")
    print(f"  {name}: {data.shape[0]} ch x {data.shape[1]} samples")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--out", type=Path, default=ROOT / "build" / "vectors")
    args = ap.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)

    print(f"writing vectors to {args.out}")
    for offset_ms in (7.3, -3.7):
        cfg = SynthConfig(n_cycles=3)
        cfg.first_epoch_s = 1.0 + 0.37 * cfg.frame_period_s
        samples = synth_audio(cfg, offset_ms=offset_ms)
        tag = f"synth_{'p' if offset_ms >= 0 else 'm'}{abs(offset_ms):g}ms".replace(".", "p")
        true_epoch = (round(cfg.first_epoch_s * cfg.sample_rate) - 0.5) / cfg.sample_rate
        write_case(args.out, tag, samples, cfg.sample_rate, cfg.left_gate_lead_samples,
                   {"true_first_epoch_s": true_epoch + offset_ms / 1000.0,
                    "cycle_period_s": cfg.cycle_period_s})

    if REFERENCE_MEDIA.exists():
        try:
            from filemode import mediaio
        except ImportError:
            print("  reference: skipped (filemode not installed)")
        else:
            from tools.decode.analysis import load_profile_left_lead
            samples, fs = mediaio.read_audio(REFERENCE_MEDIA)
            write_case(args.out, "reference_720p5994", np.asarray(samples, dtype=np.float64),
                       int(fs), load_profile_left_lead(REFERENCE_PROFILE))
    else:
        print("  reference: skipped (media not present)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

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

and, for the video half and the full analysis:

  frames_acq.u8  the first ACQUIRE_FRAMES luma frames, uint8 [n][h][w] --
              enough to test clock acquisition and per-frame features
              without storing gigabytes of video
  polar.f32   Python's polar features for every frame, [frames][720]
  flash.f64   Python's flash metric for every frame
  analysis.txt  geometry, band, flash vertices, period, event angle, hand
              fit, video epochs and every channel's offset/status/deltas,
              from tools.decode.analysis.analyze_features

Synthetic cases are always written. The production reference is written
too if media/valid_ref_720p5994.mov exists and the optional filemode
package (ffmpeg reader) is installed. Vectors are generated, not committed:
the reference media stays out of git.

Run:  ./.venv/bin/python python_deprecated/tests/export_vectors.py [--out build/vectors]
"""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

import numpy as np

ROOT = Path(__file__).resolve().parents[1]   # python_deprecated/: the packages
REPO = ROOT.parent                          # repository: media/, docs/, build/
sys.path.insert(0, str(ROOT))

from tools.characterize import audio as audio_char  # noqa: E402
from tools.decode import pipeline  # noqa: E402
from tools.characterize import video as video_char  # noqa: E402
from tools.characterize.video import VideoInfo  # noqa: E402
from tools.decode import analysis  # noqa: E402
from tools.decode.source import build_features  # noqa: E402
from tests.support.valid_signal import SynthConfig, synth_audio, synth_video_array  # noqa: E402

REFERENCE_MEDIA = REPO / "media" / "valid_ref_720p5994.mov"
REFERENCE_PROFILE = REPO / "docs" / "profiles" / "valid8_720p5994.json"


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


def write_analysis(case: Path, open_frames, info: VideoInfo, samples: np.ndarray,
                   fs: int, profile_path: Path) -> None:
    """Video vectors plus the full analysis, from the frozen reference."""
    frames = np.stack(list(open_frames(video_char.ACQUIRE_FRAMES))).astype(np.uint8)
    np.ascontiguousarray(frames).tofile(case / "frames_acq.u8")

    feats = build_features(open_frames, info, samples, fs, "vectors", case.name)
    np.ascontiguousarray(feats.polar, dtype="<f4").tofile(case / "polar.f32")
    np.ascontiguousarray(feats.flash_metric, dtype="<f8").tofile(case / "flash.f64")

    res = analysis.analyze_features(feats, profile_path=profile_path)
    prof = json.loads(profile_path.read_text(encoding="utf-8"))
    angle = prof.get("video", {}).get("event_hand_angle_deg")
    flashes = video_char.detect_flashes(feats.flash_metric, info)
    g = feats.geometry
    r = repr
    L = [
        f"video {info.width} {info.height} {info.fps_num} {info.fps_den} "
        f"{feats.n_frames} {frames.shape[0]} {feats.polar.shape[1]}",
        f"profile {'none' if angle is None else r(float(angle))} "
        f"{analysis.load_profile_left_lead(profile_path)}",
        f"geometry {r(float(g.center_x))} {r(float(g.center_y))} {r(float(g.ring_radius))}",
        f"band {r(float(feats.polar_band[0]))} {r(float(feats.polar_band[1]))}",
        "flash_vertices " + " ".join(r(float(e.vertex_frame)) for e in flashes),
        f"period {'none' if res.cycle_period_s is None else r(float(res.cycle_period_s))}",
        f"event_angle {r(float(res.event_angle_deg))} {res.event_angle_source.replace(' ', '_')}",
        f"hand {r(float(res.hand_rate_deg_per_frame))} {r(float(res.hand_fit_rms_deg))}",
        "video_epochs " + " ".join(r(float(v)) for v in res.video_epochs_s),
    ]
    for c in res.channels:
        off = "none" if c.offset_ms is None else r(float(c.offset_ms))
        deltas = " ".join(r(float(d)) for d in (c.deltas_ms or []))
        L.append(f"offset {c.channel} {off} {c.status} {c.n_events} {deltas}".rstrip())
    (case / "analysis.txt").write_text("\n".join(L) + "\n", encoding="utf-8")
    print(f"    video: {feats.n_frames} frames {info.width}x{info.height}, "
          f"median offset {res.median_offset_ms:+.4f} ms")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--out", type=Path, default=REPO / "build" / "vectors")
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
        # Synthetic profile: the generator's left-gate lead, and no event
        # angle, so the analysis exercises the calibrate-from-flash path.
        profile = args.out / tag / "profile.json"
        profile.write_text(json.dumps({"left_gate_lead_samples": cfg.left_gate_lead_samples}) + "\n",
                           encoding="utf-8")
        arr = synth_video_array(cfg)
        info = VideoInfo(width=cfg.width, height=cfg.height, fps_num=cfg.fps_num,
                         fps_den=cfg.fps_den, frame_count=len(arr),
                         duration_s=len(arr) / cfg.fps, field_order="progressive",
                         pix_fmt="gray")
        write_analysis(args.out / tag,
                       lambda m=None, a=arr: iter(a if m is None else a[:m]),
                       info, samples, cfg.sample_rate, profile)
        del arr

    if REFERENCE_MEDIA.exists():
        try:
            from filemode import mediaio
        except ImportError:
            print("  reference: skipped (filemode not installed)")
        else:
            from tools.decode.analysis import load_profile_left_lead
            samples, fs = mediaio.read_audio(REFERENCE_MEDIA)
            ref_samples = np.asarray(samples, dtype=np.float64)
            write_case(args.out, "reference_720p5994", ref_samples,
                       int(fs), load_profile_left_lead(REFERENCE_PROFILE))
            from filemode.video_file import open_frames as file_frames
            write_analysis(args.out / "reference_720p5994", file_frames(REFERENCE_MEDIA),
                           mediaio.video_info(REFERENCE_MEDIA), np.asarray(samples), int(fs),
                           REFERENCE_PROFILE)
    else:
        print("  reference: skipped (media not present)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

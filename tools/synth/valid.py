"""Synthetic VALID signal generation for decoder validation.

The reference recording establishes what the signal *is*; it cannot
establish whether the decoder recovers an arbitrary offset correctly,
because its true A/V offset is unknown. Synthesis with a deliberately
injected offset is the only thing that can falsify the pipeline, and it is
what spec section 12 (M3) asks for as the exit criterion.

Everything here follows the *measured* signal description in FINDINGS.md,
not the spec's original text -- in particular the gate is a hard mute on
both edges, with no raised-cosine ramps.

Timing model
------------
Video frame k is presented at t = k / fps. The epoch (cycle start) is
placed at an arbitrary continuous time, which may fall between frames --
that is deliberate. The reference file's flash vertex lands on an exact
integer frame, so it cannot exercise sub-frame vertex interpolation; here
the epoch can sit anywhere, so interpolation is genuinely tested.

The audio epoch is offset from the video epoch by `offset_ms`, following
the spec's sign convention: positive means audio late.
"""

from __future__ import annotations

from dataclasses import dataclass, field

import numpy as np


# Measured group frequencies as integer carrier cycles per sequence
# (FINDINGS.md section 1). Expressed as integers, not hertz, because the
# integer relationship is the thing that must be preserved exactly.
CYCLES_PER_SEQ = [3922, 1732, 3962, 1748, 4025, 1779, 4060, 1796]


@dataclass
class SynthConfig:
    width: int = 1280
    height: int = 720
    fps_num: int = 60000
    fps_den: int = 1001
    sample_rate: int = 48000
    cycle_period_s: float = 4.004
    gap_duration_s: float = 0.375
    right_leg_offsets_s: tuple[float, float] = (0.750, 1.500)
    channels: int = 16
    tone_dbfs: float = -20.0
    n_cycles: int = 5
    # Epoch position of the first cycle, in seconds. Non-integer multiples
    # of the frame period exercise sub-frame interpolation.
    first_epoch_s: float = 1.0
    flash_half_width_frames: float = 4.0
    flash_depth: float = 0.25
    ring_radius_fraction: float = 0.19
    # "pathological" (SDI check field, SMPTE RP 178/198) or "bars".
    background: str = "pathological"
    cycles_per_seq: list[int] = field(default_factory=lambda: list(CYCLES_PER_SEQ))

    @property
    def fps(self) -> float:
        return self.fps_num / self.fps_den

    @property
    def frame_period_s(self) -> float:
        return self.fps_den / self.fps_num

    @property
    def samples_per_cycle(self) -> int:
        exact = self.cycle_period_s * self.sample_rate
        n = int(round(exact))
        if abs(exact - n) > 1e-9:
            raise ValueError(
                f"cycle period {self.cycle_period_s} s is not an integer number "
                f"of samples at {self.sample_rate} Hz ({exact})"
            )
        return n

    @property
    def duration_s(self) -> float:
        return self.first_epoch_s + self.n_cycles * self.cycle_period_s + 0.5

    @property
    def n_frames(self) -> int:
        return int(self.duration_s * self.fps)


def channel_frequency(cfg: SynthConfig, channel: int) -> float:
    """Carrier frequency for a 1-based channel, from its integer cycle count."""
    group = (channel - 1) // 2
    return cfg.cycles_per_seq[group % len(cfg.cycles_per_seq)] / cfg.cycle_period_s


def is_left_leg(channel: int) -> bool:
    """Odd channels are left legs (one gap per cycle)."""
    return channel % 2 == 1


def fractional_delay(x: np.ndarray, delay_samples: float) -> np.ndarray:
    """Delay a signal by an arbitrary (possibly fractional) sample count.

    Applied as a phase ramp in the frequency domain, which is the exact
    band-limited interpolator -- the same thing a real resampler or delay
    line approximates. Without this the synthesizer can only place edges on
    sample boundaries, and a test built on it would silently never exercise
    sub-sample timing, which is precisely the regime the 0.1 ms
    requirement lives in.

    The signal is zero-padded before transforming so the circular
    convolution cannot wrap real content around the ends.
    """
    n = len(x)
    pad = int(abs(delay_samples)) + 64
    padded = np.concatenate([np.zeros(pad), x, np.zeros(pad)])
    size = len(padded)

    spectrum = np.fft.rfft(padded)
    freqs = np.fft.rfftfreq(size)
    shifted = spectrum * np.exp(-2j * np.pi * freqs * delay_samples)
    out = np.fft.irfft(shifted, n=size)
    return out[pad : pad + n]


def synth_audio(cfg: SynthConfig, offset_ms: float = 0.0) -> np.ndarray:
    """Synthesize the 16-channel tone sequence.

    Returns samples[channel][n]. The carrier is generated from the rational
    increment N/samples_per_cycle so that phase is locked to the sequence
    epoch and the loop is bit-exact phase-continuous, exactly as measured
    (spec 15.1, FINDINGS.md section 1).
    """
    fs = cfg.sample_rate
    n_total = int(cfg.duration_s * fs)
    spc = cfg.samples_per_cycle
    amplitude = 10.0 ** (cfg.tone_dbfs / 20.0)

    # Audio epoch = video epoch + offset. Positive offset = audio late.
    # The sequence is rendered on the sample grid and the offset applied
    # afterwards as a band-limited fractional delay, so an arbitrary
    # (non-integer-sample) offset is represented exactly rather than being
    # rounded to the nearest sample.
    epoch0 = cfg.first_epoch_s
    epoch0_samples = int(round(epoch0 * fs))
    delay_samples = offset_ms / 1000.0 * fs

    gap_len = int(round(cfg.gap_duration_s * fs))
    out = np.zeros((cfg.channels, n_total), dtype=np.float64)
    n = np.arange(n_total)

    for ch in range(1, cfg.channels + 1):
        group = (ch - 1) // 2
        cycles = cfg.cycles_per_seq[group % len(cfg.cycles_per_seq)]

        # Phase is referenced to the epoch so the carrier is locked to it.
        phase = 2.0 * np.pi * cycles * (n - epoch0_samples) / spc
        signal = amplitude * np.sin(phase)

        # Hard gate: a bit-exact mute, no ramp on either edge.
        gate = np.ones(n_total, dtype=bool)
        starts_s = (
            [0.0] if is_left_leg(ch) else list(cfg.right_leg_offsets_s)
        )
        for c in range(-1, cfg.n_cycles + 1):
            base = epoch0_samples + c * spc
            for s in starts_s:
                g0 = base + int(round(s * fs))
                g1 = g0 + gap_len
                lo, hi = max(0, g0), min(n_total, g1)
                if hi > lo:
                    gate[lo:hi] = False

        gated = np.where(gate, signal, 0.0)
        out[ch - 1] = (
            gated if delay_samples == 0.0 else fractional_delay(gated, delay_samples)
        )
    return out


# SDI check field ("pathological signal"), SMPTE RP 178 (SD) / RP 198 (HD),
# as 10-bit limited-range code values. Top half of the active picture is
# the cable-equalizer test, bottom half the PLL test. After SDI scrambling
# these produce worst-case DC content and worst-case low transition
# density respectively.
CHECKFIELD_EQ = {"y": 0x198, "c": 0x300}   # purple
CHECKFIELD_PLL = {"y": 0x110, "c": 0x200}  # grey


def y10_to_full8(y10: float) -> float:
    """10-bit limited-range luma code -> full-range 8-bit luma value."""
    return (y10 - 64.0) * 255.0 / 876.0


def full8_to_y10(v: np.ndarray) -> np.ndarray:
    """Full-range 8-bit luma -> 10-bit limited-range code (unrounded)."""
    return 64.0 + np.asarray(v, dtype=np.float64) * 876.0 / 255.0


def _static_background(cfg: SynthConfig) -> np.ndarray:
    """Static background luma, full-range 8-bit scale.

    "pathological": the SDI check field. Only its luma is carried here; the
    exact 10-bit Y/Cb/Cr codes are written by `checkfield_planes`, because
    8-bit full-range luma cannot represent 198h/110h exactly.
    "bars": eight grey bars, the original stand-in pattern.
    """
    frame = np.zeros((cfg.height, cfg.width), dtype=np.float32)
    if cfg.background == "pathological":
        half = cfg.height // 2
        frame[:half] = y10_to_full8(CHECKFIELD_EQ["y"])
        frame[half:] = y10_to_full8(CHECKFIELD_PLL["y"])
        return frame
    if cfg.background != "bars":
        raise ValueError(f"unknown background {cfg.background!r}")
    n_bars = 8
    for i in range(n_bars):
        x0 = i * cfg.width // n_bars
        x1 = (i + 1) * cfg.width // n_bars
        frame[:, x0:x1] = 20 + i * (215 / (n_bars - 1))
    return frame


def clock_mask(cfg: SynthConfig) -> np.ndarray:
    """Pixels the clock artwork draws over (everything else is background)."""
    h, w = cfg.height, cfg.width
    cx, cy = (w - 1) / 2.0, (h - 1) / 2.0
    yy, xx = np.mgrid[0:h, 0:w]
    dist = np.hypot(xx - cx, yy - cy)
    return dist <= 1.06 * cfg.ring_radius_fraction * h


def checkfield_planes(
    cfg: SynthConfig, luma_full8: np.ndarray, clock: np.ndarray
) -> tuple[np.ndarray, np.ndarray, np.ndarray]:
    """One frame as exact 10-bit 4:2:2 planes (Y, Cb, Cr), uint16.

    Background pixels get the check-field codes exactly; clock pixels are
    converted from the rendered luma, with neutral chroma. Chroma is
    co-sited with even luma samples, so a chroma sample is background only
    if both luma samples it covers are.
    """
    y = np.rint(full8_to_y10(luma_full8)).astype(np.uint16)
    half = cfg.height // 2
    bg = ~clock
    y[:half][bg[:half]] = CHECKFIELD_EQ["y"]
    y[half:][bg[half:]] = CHECKFIELD_PLL["y"]

    c = np.full((cfg.height, cfg.width // 2), 0x200, dtype=np.uint16)
    bg_c = bg[:, 0::2] & bg[:, 1::2]
    c[:half][bg_c[:half]] = CHECKFIELD_EQ["c"]
    c[half:][bg_c[half:]] = CHECKFIELD_PLL["c"]
    return y, c, c.copy()


def synth_video(cfg: SynthConfig, quantize: bool = True):
    """Yield synthetic clock frames as full-range 8-bit luma.

    Both timing elements are continuous functions of time, sampled at frame
    instants -- so a sub-frame epoch produces a correspondingly asymmetric
    sampled flash profile and a correspondingly shifted hand angle, and a
    correct decoder recovers it.
    """
    h, w = cfg.height, cfg.width
    cx, cy = (w - 1) / 2.0, (h - 1) / 2.0
    ring_r = cfg.ring_radius_fraction * h

    yy, xx = np.mgrid[0:h, 0:w]
    dist = np.hypot(xx - cx, yy - cy)
    ang = np.degrees(np.arctan2(yy - cy, xx - cx))

    background = _static_background(cfg)
    inner = dist < 0.50 * ring_r
    band = (dist >= 0.90 * ring_r) & (dist <= 1.00 * ring_r)
    ring = (dist > 1.00 * ring_r) & (dist <= 1.06 * ring_r)
    # Opaque clock face over the check field, so the field's split does not
    # show through between the centre disc and the hand band. (The bars
    # background keeps its original see-through face for continuity.)
    if cfg.background == "pathological":
        face = (dist >= 0.50 * ring_r) & (dist < 0.90 * ring_r)
        background = background.copy()
        background[face] = 45.0

    # Static outer ring segments: present so the decoder must cope with
    # them, per the spec's opaque-data-channel rule.
    ring_pattern = np.where((np.floor((ang + 180) / 30.0) % 2) == 0, 200.0, 70.0)

    flash_w = cfg.flash_half_width_frames * cfg.frame_period_s

    for k in range(cfg.n_frames):
        t = k * cfg.frame_period_s
        frame = background.copy()
        frame[ring] = ring_pattern[ring]

        # Cycle phase of this frame.
        rel = (t - cfg.first_epoch_s) % cfg.cycle_period_s
        hand_deg = 360.0 * rel / cfg.cycle_period_s - 90.0

        # Hand: smooth angular profile, inherently anti-aliased, so the
        # tracker's centroid can resolve well below one angular bin.
        delta = np.abs(((ang - hand_deg + 180.0) % 360.0) - 180.0)
        width_deg = 4.0
        profile = np.clip(1.0 - delta / width_deg, 0.0, 1.0)
        frame[band] = 60.0 + 180.0 * profile[band]

        # Flash: symmetric raised-cosine dip centered on the nearest epoch.
        interior = 140.0
        nearest = round((t - cfg.first_epoch_s) / cfg.cycle_period_s)
        dt = t - (cfg.first_epoch_s + nearest * cfg.cycle_period_s)
        if abs(dt) < flash_w:
            dip = cfg.flash_depth * 0.5 * (1.0 + np.cos(np.pi * dt / flash_w))
            interior *= 1.0 - dip
        frame[inner] = interior

        clipped = np.clip(frame, 0, 255)
        # Unquantized frames are for diagnosing whether a limit is imposed
        # by 8-bit quantization or by the estimator itself.
        yield clipped.astype(np.uint8) if quantize else clipped.astype(np.float32)


def synth_video_array(cfg: SynthConfig, quantize: bool = True) -> np.ndarray:
    return np.stack(list(synth_video(cfg, quantize=quantize)))

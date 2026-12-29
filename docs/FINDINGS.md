# Characterization Findings — M2

Independent re-derivation of `ANALYZER_SPEC.md` §3 from the production
reference, per the spec's own instruction that the toolkit must be able to
re-derive its numbers rather than hard-code them.

**Source:** `media/valid_ref_720p5994.mov` — ProRes 422 HQ, 1280×720p59.94
progressive, 16 × 24-bit PCM @ 48 kHz, 21.3213 s, 1278 frames. Container
metadata matches §3 exactly.

**Reproduce:** `python -m filemode.characterize audio media/valid_ref_720p5994.mov`

---

## 1. Confirmed

| Spec claim | §  | Measured | Verdict |
|---|---|---|---|
| Cycle period 4.00400 s | 3.1 | 4.004000 s, **0.0 µs spread across all 16 channels** | Confirmed |
| Gap duration 375 ms | 3.1 | 375.08 ms mean (374.48–375.83) | Confirmed |
| 8 left legs / 8 right legs | 2 | 8 / 8, correctly identified by gap-spacing structure | Confirmed |
| Frequency table (8 groups) | 3.2 | **All 16 channels match to 3 decimals** | Confirmed |
| Integer carrier cycles per sequence | 3.2 | All 8 groups land on the spec's integer, residual < 0.02 | Confirmed |
| Channel pairs share a frequency | 3.2 | Confirmed; leg distinguished by gap count, not frequency | Confirmed |
| Tone level ≈ −20 dBFS peak | 3.1 | −20.0 dBFS on all 16 | Confirmed |
| Inter-channel epoch coherence ~10 µs | 3.3 | **6.2 µs** across the 8 left legs | Confirmed, slightly better |

The integer-cycles-per-sequence property (§3.2) is the basis for the
carrier-phase refinement path (§6.5); it holds exactly, so that path
remains viable.

## 2. Disputed — gate shape (§3.3)

The spec describes an asymmetric gate: a ~0.6 ms decay at gap start and a
~29 ms ramp at gap end, and builds two decisions on that asymmetry. Neither
figure survives measurement.

**Both edges are instantaneous — a bit-exact single-sample digital mute.**

Evidence, from raw samples with no envelope estimator involved (CH1,
f₀ = 979.520 Hz, carrier period 49 samples). Comparing the signal against
its own least-squares-fitted carrier, extrapolated through the edge:

```
sample   actual      ideal continuation   ratio
  -3    -0.037524      -0.037403         1.0032
  -2    -0.025364      -0.025240         1.0049
  -1    +0.000000      -0.012662         0.0000   <-- gate
   0    +0.000000      +0.000124
```

The signal tracks the ideal carrier to within 0.5% at sample −2 and is
exactly zero at sample −1. No ramp, on either edge, on any of the 16
channels across all 5 cycles.

The gap *end* is equally sharp: the tone resumes as a step (consistent
with the phase-locked oscillator of §3.2).

**Correction (2026-12-05): the mute does not generally land on a zero
crossing.** The table above is CH1, a left leg, which happens to mute one
sample before the carrier's zero. Measuring the fitted carrier phase at
every mute on all 16 channels:

| Leg | Where the mute starts | Carrier phase at first muted sample |
|---|---|---|
| Left (all 8) | one sample before the epoch-locked zero | −1 sample, every cycle (e.g. 352.7° at 979.5 Hz, 356.8° at 432.6 Hz) |
| Right (all 8) | exactly on the nominal +36 000 / +72 000 sample | whatever the carrier reached there: CH2 230.5°/101.1°, CH4 153.2°/306.4°, CH6 47.8°/95.7°, … (matches N·36000/192192 to < 0.3°) |

Consequences: (a) an edge estimator whose error depends on carrier phase
— the earlier power-crossing one did, by tens of µs — reads left and right
legs differently; that was the ~116 µs inter-channel spread. Replaced by a
phase-independent model fit (spec §6.4); spread on this file is now 0.1 µs.
(b) Left-leg epochs sit exactly one sample (20.83 µs) before right-leg
epochs. Recorded in the profile as `left_gate_lead_samples: 1` and removed
by the decoder. (c) Snapping edges to zero crossings is invalid; it was
tried and slips right legs by half a carrier period. What looks like a ~12-sample rise in the raw data is just the sine
travelling from zero crossing to first peak.

**Where the spec's numbers came from.** Measuring this same file with a
Hilbert envelope reproduces them approximately — but yields ~0.6 ms on the
1 kHz tones and ~1.3 ms on the 440 Hz tones. That 1/f₀ scaling is the
signature of an estimator artifact: every envelope detector has a response
time of about half a carrier period, which here is the same order as the
transition being measured. The spec's 0.6 ms is the estimator, not the
signal. The 29 ms figure is consistent with a ±100 Hz narrowband envelope
(§6.2), whose FIR is ~40 ms long.

### Consequences

*Status: all four applied to `ANALYZER_SPEC.md` on 2026-07-19. §3.3 rewritten, §6.4 and §10 amended, §15.1 corrected, profile sketches updated.*

1. **§6.4 matched-filter template.** The template should be a step-gated
   sinusoid, not one gated by a 0.6 ms raised cosine. Worth noting the
   mute lands at an arbitrary carrier phase (near a zero crossing on left
   legs only — see the 2026-12-05 correction above), so the estimator must
   be phase-independent; the information is in the absence of subsequent
   samples, not in a transient. This tempers the §10 error-budget reasoning, which assumes a
   sharp transition's bandwidth drives the Cramér-Rao bound.

2. **§3.3's "key on gap-START edges only" rule.** The rule is still right,
   but its stated rationale ("gap-end is a slow ramp, useless as a timing
   marker") is false for this source. Gap-end is equally sharp. That is an
   *opportunity*: gap-end edges could serve as additional timing markers,
   doubling the measurement rate on left legs and quadrupling it on right
   legs. Recommend keeping gap-start as the defining epoch — it is the
   Hitomi convention and what K_cal will be pinned against — and treating
   gap-end as an optional refinement, validated before use.

3. **§15.1 generator synthesis.** As written, the generator would emit a
   0.6 ms raised-cosine decay and a 29 ms raised-cosine attack (≈1392
   samples). That signal would differ measurably from real VALID and could
   read differently on a commercial analyser. The generator should
   reproduce the hard gate. Deferred with the rest of M8, but the spec text
   needs correcting before that milestone starts.

4. Because the gate is a hard mute, `gate_decay_ms` in the source profile
   is not a meaningful field. Replaced with `gate_type`.

## 3. Video characterization (§3.4, §6.6)

**Reproduce:** `python -m filemode.characterize video media/valid_ref_720p5994.mov`

### 3.1 The decode rule holds

> Tone-gap start ≡ flash vertex ≡ hand at 12 o'clock.

| Measurement | Result |
|---|---|
| Flash events | 5, at frames 237 / 477 / 717 / 957 / 1197 |
| Flash spacing | exactly 240.000 frames, zero residual |
| Video cycle period | **4.004000 s — identical to the audio period** |
| Audio left-gap epoch | 3.95442 s (frame 237.028) |
| Video flash vertex | 3.95395 s (frame 237.000) |
| **Agreement** | **0.470 ms (0.028 frame)** |

The flash is a textbook symmetric V, 7 frames wide, mirrored about its
vertex to four decimal places (depths 0.0676 / 0.1112 / 0.1473 → **0.2036**
→ 0.1473 / 0.1112 / 0.0676). Spec §6.6's vertex interpolation is sound.

Note the vertex lands on an exact integer frame in this file, so parabolic
interpolation returns exactly 237.000 and is doing no work. That is a
property of a rendered loop whose cycle is an exact frame multiple; on a
live asynchronous capture the vertex falls between frames and the
interpolation earns its keep. **This file therefore cannot validate
sub-frame vertex interpolation** — only that the vertex is found.

Hand tracking: **1.5000°/frame** (spec 1.499), fit RMS **0.2217°** against
the spec's <1.0° target, implying 240.00 frames/revolution. At 11.12 ms per
degree, that RMS is ~2.5 ms of instantaneous video timing error, averaging
down over a multi-frame fit. The §10 budget of ≤0.5 ms via hand tracking
looks achievable but is not yet demonstrated.

### 3.2 Disputed — clock geometry (§3.4, §3.5)

**The clock is at the exact center of the coded raster.** Measured center
(639.52, 359.50) on a 1280×720 raster whose center is (639.5, 359.5); the
circle fit has 0.94 px RMS and the activity bounding box is exactly
276×276 centered on (640.0, 360.0).

The spec's (623.0, 354.5) — fraction (0.4867, 0.4924) — is **the center of
the clean-aperture frame, not the coded raster.** The reference file
carries a QuickTime `clap` atom; ffmpeg applies it at decode, yielding
1248×702 cropped 16 px horizontally and 9 px vertically per side. The
center of that cropped frame is (624, 351), which is what the spec quotes.
A DeckLink delivers the full coded raster with no such crop.

This propagated into the §3.5 predictions. Corrected values:

| Parameter | Spec (predicted) | Corrected |
|---|---|---|
| Center fraction | (0.4867, 0.4924) | **(0.5000, 0.5000)** |
| 1080 center px | (934.5, 531.8) | **(959.5, 539.5)** |
| Ring radius fraction | 0.1972 × H | **0.1896 × H** |
| 1080 ring radius px | 213 px | **≈ 205 px** |

The x error would have been ~25 px at 1080. Not fatal — §6.6 auto-acquires
the clock, which is exactly why the spec insists on it — but it would have
made a hard-coded fallback silently wrong.

**Any pixel coordinate measured from a QuickTime reference must state
whether clean aperture was applied.** The toolkit now restores the coded
raster before measuring (`mediaio`), so its numbers are directly
comparable to live capture.

### 3.3 Disputed — polar sampling band (§6.6 step 2)

The spec prescribes sampling radii **0.42–0.92 × ring radius**, excluding
the outer ring band. Measured, the hand signal lives at **0.91–1.00 ×
fitted radius**. The prescribed band would very nearly exclude the very
feature it exists to track.

The toolkit now derives the band from the picture (`measure_polar_band`)
using the *median* per-frame difference across radii — median rather than
sum specifically so that the once-per-revolution ring-band rewrites that
§3.4 warns about on live generators do not capture the band selection.

Related: below r ≈ 0.85 R there is almost no frame-to-frame activity at
all, so the "radial hand driving a pie fill" of §3.4 does not produce a
detectable full-radius luma sweep in this render. Whatever the moving
element is physically, it rotates at exactly 1.5°/frame and tracks with
high SNR. Worth re-examining on a live generator, where §3.4 notes the
fill is rendered in red/white and may carry more luma contrast.

### 3.4 Disputed — flash aperture (§3.4, §6.6 step 3)

The spec describes the flash as darkening "the pie region" and suggests a
p10-luma metric over it. Measured, the flash is confined to the **inner
disc**: over r < 0.40 R the mean luma swings 133.2 → 108.1 (std 2.28),
while over the full pie (r < 0.88 R) the same event only moves 140.0 →
132.6 (std 0.60). At the spec's aperture the p10 metric is essentially
flat and the flash is undetectable. The toolkit uses r < 0.50 R.

### 3.5 Robustness posture

Per the operator requirement that the analyzer tolerate plant video
processing, no video metric is computed against an absolute code value:

- **Flash** is the inner-disc mean divided by a surrounding-annulus mean.
  A gain, lift or gamma change scales both and cancels. The spec's
  "Y = 6 at the epoch frame" is a description of this reference, not a
  usable threshold.
- **Hand tracking** works on frame-to-frame polar differences, so any
  static level change cancels exactly.
- **Flash detection threshold** is set from the observed depth and a
  MAD-derived noise floor, not a fixed fraction of baseline — the first
  implementation used a baseline fraction and detected nothing, because
  the real dip (0.20) was smaller than the assumed one (0.27).

## 4. Decoder validation (M3, synthetic)

**Reproduce:** `./.venv/bin/python tests/test_offset_recovery.py`

The reference recording cannot validate the decoder: its true A/V offset is
unknown, so every measurement against it is self-consistent by
construction. Synthesis with a deliberately injected offset is the only
thing that can falsify the pipeline.

### 4.1 Result — M3 exit criterion met

Offsets from -100 ms to +100 ms, recovered from synthetic 16-channel audio
plus a synthetic clock:

| Method | Linearity residual (worst) | Verdict |
|---|---|---|
| Hand angle | **0.0021 ms** | PASS at 0.1 ms |
| Flash vertex | 0.0003 ms | PASS — but see §4.2 |

"Linearity residual" is the error *after* removing a constant bias. The
bias itself (+0.13 ms here) is exactly what K_cal absorbs on real hardware
(§8.1) and is not an accuracy limit. Reporting raw error instead would
overstate the problem; reporting only the residual without saying a bias
was removed would understate it.

### 4.2 The linearity test alone is not sufficient

Flash scores as well as hand above, and that is an artifact of the test's
structure: it holds the video fixed at one sub-frame phase and varies only
the audio, so any video-epoch error that depends on phase appears as a
constant and is absorbed into the bias.

Sweeping the epoch across one frame period tells a different story:

| Method | Video epoch error across sub-frame phase | Verdict |
|---|---|---|
| Hand angle | **0.0248 ms** (0.0015 frame) | PASS at 0.1 ms |
| Flash vertex | **1.6683 ms** (0.1000 frame) | FAIL — 67x worse |

This independently confirms the spec's insistence (§1.1, §6.6) that hand
tracking is mandatory rather than a refinement. Both tests are kept; either
alone is misleading.

The flash limit is **luma quantization**, not interpolation. Rendering the
same signal unquantized drops its error from 1.67 ms to 0.33 ms
peak-to-peak. The flash vertex is derived from a handful of frames around
each pulse, so quantization cannot average down; the hand is measured on
every frame and fitted across hundreds. (The synthetic clock's interior is
uniform, making quantization perfectly correlated across pixels — real
10-bit capture of a textured pattern will do better, so 1.67 ms is a
pessimistic bound, not a prediction.)

### 4.3 Bugs found by synthesis

Both produce plausible, self-consistent wrong answers and neither was
visible during characterization:

- **180 degree error in the hand angle.** Bin 0 of the polar grid is
  theta = -180 deg, but the bin-to-angle mapping added 180 instead of
  subtracting it. A constant angular offset leaves the fitted *rate*
  untouched — so characterization reported a perfect 1.4999 deg/frame — and
  corrupts only the epoch, by exactly half a revolution (2002 ms on a
  4.004 s cycle). Present in both the characterizer and the decoder.
- **Centroid window narrower than the hand.** Integrating over +/-2.5 deg
  when the hand spans 4 deg truncates its profile asymmetrically, and the
  resulting bias swings with sub-frame phase: 0.49 ms peak-to-peak, versus
  0.025 ms once the window covers the whole hand. The window is now derived
  from the measured hand width.
- **Right-leg epoch parity.** Right-leg gap spacings alternate short/long,
  and which parity holds the short one depends on where the recording
  starts. Assuming index 0 subtracted the across-cycle spacing on half of
  all inputs, scattering right legs by ~390 us.

### 4.4 Known limitation — inter-channel spread

All 16 channels agree to **0.139 ms** peak-to-peak at a fixed injected
offset. This is a static per-channel bias, not drift: left legs read ~53 us
earlier than right legs (right-leg epochs average the intra-cycle offset
across gaps and are correspondingly quieter), and the residual scatter does
not track carrier frequency.

That is within §10's +/-0.05 ms audio-edge budget about the mean and far
inside the +/-1 ms accuracy claim, but it exceeds the 0.1 ms display
resolution — so **adjacent channels may differ in the last displayed
digit** on an otherwise perfect signal. Not yet root-caused.

## 5. File input mode (spec §5.2a)

Round trip: render a VALID file with a known baked-in offset, measure it
back. Differential error between a −7.3 ms and a +12.5 ms file:
**0.0002 ms** against an expected 19.8 ms delta.

Measuring the production reference through file mode gives **+0.4620 ms**,
against the **+0.470 ms** obtained independently by the M2 characterization
cross-check — two different code paths agreeing to 8 µs.

### 5.1 Bug found — the event hand angle is not a constant

First run on the real reference read **−401 ms**. The tracked feature was
correct (rate +1.5005°/frame), but the decoder hard-coded the event angle
at −90°, and on the real clock the hand is ~36° from there at the epoch —
36° of a 4.004 s cycle is 401 ms.

Diagnosis: the reference's polar band contains *two* features 35.5° apart,
one brighter and one darker than background. The tracker follows the bright
one, which is not the element the flash is aligned to.

The spec was already right about this and the implementation was wrong:
§6.6 step 5 calls the event angle *calibrated*, and §14's profile carries
`event_hand_angle_deg`. It is now derived per source by evaluating the
fitted hand angle at the flash epochs — the flash fixes *where* the epoch
is (coarse, unbiased in the mean), and the hand supplies sub-frame
precision *between* flashes. That is §6.6's prescribed cross-check, used as
a calibration rather than only a validation.

This is a good argument for keeping flash detection even though hand
tracking is 67× more precise: the two are complementary, not redundant, and
the hand method cannot self-start without it.

### 5.2 Note on hand-fit quality, real vs synthetic

Hand-fit RMS is **0.21°** on synthetic signal but **~10°** on the
reference when tracked by absolute residual, because `argmax` occasionally
latches onto the wrong one of the two features. The 3σ outlier rejection in
the fit absorbs this — the final numbers agree with characterization to
8 µs — but the raw tracker is markedly less clean on real artwork than on
synthetic. Worth revisiting when live-generator recordings exist; a
two-feature-aware tracker would likely recover the missing precision.

## 6. Robustness verification (operator requirements)

Both operator robustness requirements are now tested rather than asserted.
Baseline is a synthetic file with +12.5 ms baked in; each row is the same
file after processing.

### 6.1 Audio level — passes unchanged

| Level change | Measured | Error |
|---|---|---|
| −26 dB (tone at ~−46 dBFS) | +12.8328 ms | **0.0000 ms** |
| +14 dB (tone at ~−6 dBFS) | +12.8328 ms | **0.0000 ms** |

Identical to four decimals across a 40 dB range. The level-normalized
envelope (§6.2) and the power-ratio edge estimator carry no absolute
threshold, so this behaves as designed.

### 6.2 Video processing — required two fixes

The original claim, that the flash ratio metric makes detection immune to
"gain, lift or gamma", was **wrong**. It holds for *linear* operations
only. Gamma is non-linear, and a ratio of spatial means is not preserved
under it. Measured with the first implementation:

| Processing | Error (initial) | After centroid vertex | After profile event angle |
|---|---|---|---|
| Lift +25% (linear) | −0.008 ms | −0.020 ms | **−0.022 ms** |
| Contrast 0.5× | +0.70 ms | −0.21 ms | **−0.025 ms** |
| Crushed contrast+lift | +0.23 ms | −0.12 ms | **−0.000 ms** |
| Gamma 2.2 | **+1.01 ms** | −0.29 ms | **−0.002 ms** |
| Gamma 0.45 | **−1.10 ms** | +0.14 ms | **+0.004 ms** |

Two independent fixes, in order of importance:

1. **The event hand angle belongs in the source profile, not in a per-file
   calibration.** It is a property of the generator's artwork, not of the
   transmission path. Deriving it per measurement makes the reading inherit
   the flash vertex's sensitivity to non-linear processing; supplying it
   from the profile leaves timing to the hand, which is robust. This is the
   dominant effect — worst-case error 0.29 ms → 0.025 ms.
2. **Flash vertex by centroid, not 3-point parabola.** For any pulse
   symmetric about its vertex the centroid returns the vertex regardless of
   the pulse's *shape*, while a parabola through the three deepest samples
   depends on local curvature, which non-linear processing changes. Worst
   case 1.10 ms → 0.29 ms, and flash phase sensitivity 1.67 ms → 1.11 ms.

**Update, Dec 2026 (audit 3, C++ reader):** the near-zero gamma column
above does not hold for the shipping C++ reader. With the profile's event
angle, the 720p reference through a luma LUT reads −0.57 ms at gamma 2.2
and +0.34 ms at gamma 0.45 (generator loopback −0.53 / +0.36 ms); contrast
0.5× ~0 and lift +25% −0.015 ms still cancel. The bias is the hand's
leading-edge centroid moving ~0.1 px under a non-linear transfer. The
error budget (spec §10) now carries it as its own term.

Operational consequence: **run the decoder with `--profile`.** Without it
the analyzer still works, but it re-derives the event angle from the file
in front of it and is ~10× more sensitive to plant video processing.

## 6.3 1080p59.94 re-renders of the reference (2026-12-06)

Two 1080p59.94 files supplied by the operator, both **re-renders of the
720p reference by an editor**, not native 1080p generator output: an
H.264 version and a ProRes 422 (Standard) version, each with the 16
channels as 16 mono tracks. Run through the C++ live loop with
`valid analyze` (then named `valid_replay`) and the scaled profile `valid8_1080p5994.json`.

| | 720p ProRes (original) | 1080p ProRes | 1080p H.264 |
|---|---|---|---|
| Offset, left / right legs | +0.472 / +0.474 ms | +0.482 / +0.484 ms | +0.468 / +0.490 ms |
| Per-cycle std | 0.010 ms | 0.009–0.012 ms | 0.021–0.027 ms |
| Video epoch vs 720p, per cycle | — | +8 to +13 µs | +1 to +59 µs |
| Clock centre / ring (fraction of picture) | 0.50003, 0.50002 / 0.1897 | 0.50008, 0.49994 / 0.1893 | 0.50010, 0.49985 / 0.1896 |
| Channels LOCKED | 16/16 | 16/16 | 16/16 |

- **Geometry scales.** The clock is the same fraction of the picture at
  1080 as at 720 (operator's statement, confirmed), so the scaled profile
  holds.
- **Audio** in both 1080p files is bit-identical to the reference's,
  delayed by exactly 1 sample (20.8 µs), so the expected reading is
  720p + 0.021 ms. Differences between the two 1080p files are video only.
- **H.264 roughly doubles per-cycle video jitter** (±0.03 ms) and splits
  the left/right medians by 0.022 ms over four cycles; ProRes behaves like
  the 720p original. Uncompressed 2110-20 should behave at least as well
  as ProRes.
- **Attribution caveat — do not read the small offsets as analyzer
  behaviour.** The 1-sample audio delay, the ~11 µs steady video shift of
  the ProRes file, and the residual ~0.01 ms between 1080p ProRes and
  720p (+0.482 vs an expected +0.493) may all have been introduced by the
  editor's re-render (timeline conform, scaling, audio export) rather than
  by the analyzer. These files cannot separate the two. A native 1080p
  generator capture is needed for that, and before the 1080p profile is
  marked verified.

## 6.4 Coherence and polarity (2026-12-11)

Carrier-phase coherence (spec §3.6, §6.5) is in `valid`: per channel, a
least-squares sine fit over ±1.5 s of clean tone about each edge-derived
epoch locates the carrier's zero; the gate edge picks the carrier cycle,
the phase the position within it. Coherence = that time minus the median
over all channels, in samples (median of the last 5 cycles). Polarity: a
carrier ~180° from where the edge puts it is inverted (the edge fit is
polarity-blind). Never used for lip sync.

**Redefined 2026-12-13: phase offset only.** Carrier-minus-median-carrier
included the gross delay, so a leg 12.5 ms late read +600 samples, the ms
column in another unit. Coherence is now each leg's carrier zero minus its
*own* gate edge, relative to the median leg. A plain delay moves carrier
and edge together and reads ~0 however large; only a phase shift with no
matching envelope shift (EQ, filters, a converter) shows. Range is ±half a
carrier period by construction (the edge picks the nearest carrier zero).
Loopback (`ctest -R coherence`): delays of 12.5, 34.7, −20 and 342.6 ms
and fractional ones read **within 0.006 samples of 0** (the edge fit's
small fractional-sample bias, below the 0.01 display step); carrier phase
shifts of 1.2, −0.5, 2.0, 0.1 and 0.02 samples, alone or on top of those
delays, read back within 0.006 samples, with and without dither; polarity
unchanged.

**Redefined again 2026-12-16: tone timing against a reference channel.**
The MatchBox manual measures coherence as the relative delay between
stems in samples, against a reference input that reads 0.00. The
phase-only reading hid the case coherence exists for: Ls one sample
(0.02 ms) late read 0.00 here and 0.0 ms in the ms column. Coherence is now
each channel's carrier zero minus the reference channel's carrier zero in
the same cycle (the gate edges pick the cycle, so nothing wraps and it
works on GLITS), median of the last 5 shared cycles. A delay shows in both
columns (10 ms = 480 samples). The reference is ch1 by default, checked
each pass against the median of ch1-6 (all measuring channels when fewer
than 3 of those measure); more than 0.1 samples off, it is flagged, and an
automatic reference moves after 2 cycles to the first good channel in 1-6
(back to ch1 once it is within 0.05 for 2 cycles). An operator-chosen
reference (web UI ○, or the `coherence_ref` control) is never moved, only
flagged. With none of ch1-6 measuring, the same rules run over ch7 and up
(marked fallback). Loopback (`ctest -R coherence`): delays from 0.01
samples to 342.6 ms (16445 samples), phase shifts and both together read
back within **0.0005 samples** of delay+shift minus the reference's, with
and without dither; ch1 one sample late moves the reference to ch2 (ch1
then reads +1.00), or stays and is flagged when chosen; ch1-6 silent falls
back to ch8 (ch7 is 34.7 ms off).

- **Blind loopback** (`ctest -R coherence`): keyed skews of 0.01, 0.03,
  0.1, 0.5, −0.25 and 47.3 samples and two inverted legs, with and without
  TPDF dither, read back to **0.0004 samples** worst case; every inversion
  flagged, no false ones.
- **Real recording** ("VALID 1080P 16 channels.mov"): all 16 legs coherent
  to **0.0003 samples**, all polarity normal. Carrier minus gate edge is
  **+0.500 samples on every leg, left and right alike** — the edge fit's
  `t0` is half a sample before the first muted sample by construction (a
  constant that K_cal absorbs), and with `left_gate_lead_samples` = 1 the
  two legs' audio epochs are identical (ch1/ch2 epochs equal to 1 µs).
- **§4.4's left/right spread is not audio.** On that recording left and
  right audio epochs agree exactly, yet the headline medians differed by
  0.0115 ms because the two legs' first cycle was paired against video
  epochs from different refits of the sliding video window (ch1 0.4982 ms,
  ch2 0.5212 ms for the same cycle). Fixed (Dec 2026): each cycle's video
  epoch is frozen the first time it is settled in the window and every
  channel pairs with that one value.
- **Generator bug found:** it muted left legs *on* the carrier's zero, not
  one sample before (spec §3.3, §15). Muting a sample that is already 0
  leaves the edge fit free within that sample, so loopback left legs read
  1–2 samples off right legs. Fixed; loopback legs now agree as on the
  real recording.

## 6.5 MatchBox Glass (2026-12-11)

Two recordings, in Jack's `media/` folder (not in git):

- **`glass_ref.mov`:** a ReplayKit screen recording of the iOS app, 16.1 s. It is HEVC 1206×2622 with variable frame rate (60 fps during fades) and 44.1 kHz audio, and it holds 4 cycles.
- **`Glass through camera.mov`:** the real app held by hand in front of the Mac's built-in camera, recorded in QuickTime. It is 1280×720 at 30 fps CFR with mono 48 kHz audio from the Mac mic, 16.6 s long. Its audio track starts 0.1568 s after the video.

**Signal** (spec §4, revised):
- **Fade:** a Hann blend to ~26 % grey, 134 ms wide, peaking at 0.80. Hann fit rms is 0.002; triangle 0.037; sine 0.019.
- **Fade centres (ReplayKit):** 2.8996, 6.9012, 10.9013, 14.9030 s.
- **First clicks (ReplayKit):** 2.90073, 6.90150, 10.90224, 14.90297 s. Click − fade = +1.1, +0.3, +0.9, 0.0 ms.
- **Burst:** starts +200.3 ms after the first click and lasts 800 ms.
- **QR code:** changes every 1.000 s, 0.5 s before each fade.

**Through the camera** (`valid`, `test_glass <file>`):

| Cycle | Fade centre | Peak α | First click | Raw (UNCAL) |
|---|---|---|---|---|
| 1 | 1.6868 | 0.54 | 1.76707 | +80.2 ms |
| 2 | 5.6944 | 0.62 | 5.77600 | +81.6 ms |
| 3 | 9.7059 | 0.51 | 9.78079 | +74.9 ms |
| 4 | 13.7401 | 0.62 | 13.79388 | +53.8 ms |

- **The phone was found automatically:** at (72, 240), 792×384, which matches its outline by eye.
- **Clicks:** all 7 found in every cycle, within 0.04 ms of each other after the 25 ms spacing is removed. The burst sits 46–50 dB over the room.
- **Cycles 1–3 agree within ±3.5 ms,** hand-held at 30 fps; the headline is +80.2 ms, LOCKED.
- **Cycle 4 is a recording artifact.** QuickTime repeated a frame at 11.632 s (two identical frames), which moves later video by about a frame. A hardware capture does not do this, and the step reset shows it as a step.
- **The +80 ms is not a plant reading.** It is the webcam path plus the phone's screen and speaker latency, plus about 1 ms of air.
- **Period and scatter:** both sides run at about 4.009 s with ±4 ms cycle-to-cycle scatter. Meanwhile, in the first 10 s, the QR changes stayed on an exact 1.000 s grid (to ±1 frame) and the fade drifted about +8 ms per cycle against them. So the scatter is the phone's own flash/click schedule, not the recording's timeline. Lip-sync is unaffected, because each fade is paired with its own clicks.

**Replay of `glass_ref.mov`:** −1.7 ms headline (ReplayKit truth +0.6 ms). The error is the variable-frame-rate file decoded to 120 fps CFR by `FileSource`. It is a file artifact and does not apply to a camera.

**Synthetic camera scenes** (`ctest -R glass`, read blind):
- **Scene:** a textured phone 160×90 drifting in a 640×360 picture, with the Hann fade integrated over the shutter. Audio has clicks, our own multitone burst, reverb taps to 80 ms, and room noise.
- **Rates and offsets:** 59.94, 50 and 30 fps, offsets −120 to +81 ms, shutter ¼–1 frame, and noise to −40 dBFS.
- **Result:** every cycle within 0.25 ms of the key, except 30 fps at 1.3 ms. The noise-only channel never produces a train.
- **Bias:** the reading is about 0.2 ms below the key. That is the 50 % onset crossing measured against the wavelet's true start, a constant for K_cal.

**Two FileSource fixes** were needed for these files:
- **Audio start time:** a recorder's audio start is now applied (padded or trimmed) when audio and video come from one file. Without it, the camera file read −77 ms.
- **Oversized frames:** HEVC from iOS decodes to the coded raster (1216×2624), larger than the display size, which broke the pad filter. Frames are now cropped to the display size before padding.

## 6.6 The clock ring's BLITS map (2026-12-11)

Both reference recordings (720p ProRes and the 1080p ProRes) carry coloured
blocks in the clock's ring band, revealed under the hand's dissolving tail.
Measured per frame and angle:

- The whole picture repeats bit-exactly every 720 frames (12.012 s); between
  turns **only** the ring band (1080p radius ~185-203 px) differs. The audio
  (VALID tones) repeats bit-exactly every 4.004 s and has no 12 s content.
- The blocks are a timeline of a 12 s BLITS sequence over three turns
  (nominal seconds, x1.001 at 59.94; t = 0 is a VALID epoch):
  - 0-4.8 s: six 0.6 s blocks with 0.2 s black after each, in Tech 3304
    order L R C LFE Ls Rs = red, green, yellow, purple, lavender, blue;
  - 4.8-9.9 s: red (L and R 1 kHz) 1 s, then 4 x (0.3 s green = L break,
    0.3 s red), then red steady;
  - 9.9-10.1 s black, 10.1-11.8 s grey (2 kHz), 11.8-12.0 s black.
- So Hitomi's "12 s" BLITS is most likely Tech 3304 with a 1.7 s 2 kHz
  section and 0.2 s silences. The earlier guess (section 2 cut short) was
  wrong. **Unconfirmed in audio**: no MatchBox BLITS recording exists yet.
- The hand still turns once per 4 s cycle; the BLITS phase is painted into
  the ring over three turns rather than slowing the hand (corrects the guess
  in spec §3.7).
- Both files start 2.33 frames into the ident turn; their timecodes differ
  (00:00:00;00 vs 01:00:00;00), so the map is not tied to timecode.

Implemented: block codes and the map in `cpp/include/valid/blits_ring.hpp`;
the generator paints it (`ClockConfig::circle`, default `Blits`) and its BLITS
tones default to this 12 s variant locked to three cycles
(`--blits-variant hitomi|ebu`); the reader reports the turn and BLITS phase
from the ring luma alone (`video::read_ring_turn`, status `ring_turn`,
`ring_phase_s`). On both references the read phase is within 15 ms of the
truth at every status line.

## 6.7 Accuracy and longevity audit (2026-12-12)

Every accuracy claim was re-measured on the C++ reader against generator
ground truth (known offsets, in-app loopback, no metadata) and against the
reference media on the Mac.

| Claim | Result |
|---|---|
| Offsets ±1601 ms recovered | Exact after the loopback bias below, all 16 channels |
| Sub-sample steps | Recovered to 0.0002 ms |
| Coherence / polarity | 0.0005 samples (tone timing against the reference channel since Dec 16, see §6.4); inversion flagged on every channel |
| Step change settles | 4–8 s |
| Stream time up to 1e9 s | Within 0.0004 ms |
| Audio −20 dB | 0.0000 ms change |
| Known delays, reference file (Mac) | Audio 5/20/100 ms exact; video +1/+2 frames within 0.0024 ms |
| References (Mac) | 720p +0.4773, 1080p ProRes +0.4793, 1080p H.264 +0.4765 ms |
| Gamma 2.2 / 0.45 | **Fails the old claim**: −0.57 / +0.34 ms (see §6.2 update) |
| Audio SNR | 7 dB still LOCKED (worst cycle 0.70 ms); below ~6 dB now reads LOW_SNR |
| Picture noise | Lock-on now works to σ = 4 code values (failed at σ = 1); readings within 0.05 ms of clean |

**Loopback bias.** The generator looped into the reader reads −0.096 ms
at 720p and −0.126 ms at 1080p on every channel, at any offset. −0.0104 ms
of it is audio: the edge model places the gate edge half a sample before
the carrier zero (`car-edge +0.500` in `valid analyze`), a convention the
Python oracle shares, so it applies to real signals too. The rest is the
hand's leading edge on the generator's artwork against the profile's event
angle (a few hundredths of a pixel). It is a constant, below the 0.1 ms
display step at 720p, and calibration (K_cal) absorbs it with the card's
skew; it is not changed in the reader so that the oracle comparison stays
exact.

**Longevity.** Service soak 34 min and analyzer stress 2 h: memory, file
descriptors and threads flat. Fixed from this audit: channels that are
muted or change tone now re-lock (they stayed at a garbage f0); lost audio,
lost video or a stalled input no longer leave a frozen LOCKED (NO_TONE,
NO_VIDEO_EVENT, NO_INPUT within 2 s); stream time that restarts lower no
longer halts the reader; the log rotates daily with 30-day retention and
reports write failures; a DeckLink input that is missing or fails is
re-opened every 5 s; analysis threads are kept rather than recreated every
pass; untagged files decode the same on every ffmpeg build
(since 2026-12-25 tagged ones too: ffmpeg 8 converted the luma of coloured
areas of a BT.709 file on its way to gray, magenta 121 instead of 100).

## 6.8 DeckLink IP HD Optical: when a picture is copied matters (2026-12-24)

Measured in 1080p59.94 with 16 channels, Desktop Video 16.6, on a PCIe 2.0
x4 slot of a Xeon E5-1650 v3.

**The fault.** With the card sending one stream and receiving two, the
received sound jumps: pieces of it are displaced, by multiples of 32 samples
(416, 448 or back by 32 most often), 140 to 260 times a second, on both inputs.
The pieces do not follow the stream's 6-sample packets, and the packets on the
wire are in order. One input alone is clean. It is not specific to VALID
(CasparCG 162 to 258 a second), to the source, the number of channels, or
SysMain (145 and 140 a second with SysMain disabled).

**The cause.** Scheduled playback copies each picture into the card at a
moment of the driver's choosing. Sending with `DisplayVideoFrameSync`
instead lets the program choose it, and the fault follows that moment: no
jumps when the copy starts 11.7 to 12.9 ms after a frame boundary (but for
one run at 12.5 ms with 0.5 a second), jumps outside. A copy takes about
3.7 ms alone and 4.2 to 5 ms beside two inputs.

**What VALID does.** On an ST 2110 card in 1080p59.94 the generator sends
each picture 12.65 ms into the frame and writes the sound continuously
(`timed_send.cpp`). In the same build with two inputs, scheduled sending
locked 0 of 16 channels in 50 s and timed sending 16 of 16.

**The other formats.** Measured the same way, one output into both inputs, in
1080p50, 1080p29.97, 1080p25, 1080p24, 1080p23.98, 1080i59.94, 1080i50,
720p59.94 and 720p50: no jumps at any moment tried (every millisecond of the
first 20 of the frame, or all of a shorter one). They are timed too, so that
picture, sound and latency are counted alike in every format. There is a
difference: a picture whose copy ends before the next frame boundary leaves at
that boundary, where one sent at 12.65 ms in 1080p59.94 leaves at the second.
Sound leaves at the second boundary after the first of it was written, in
every format. So these formats' sound is started one frame before the first
picture. Started together, the loop read one frame out; started a frame apart,
every start put every sample within one or two of the same place (35 to 38
samples, 0.73 to 0.79 ms). In 1080i59.94 and 1080i50 scheduled sending left two
inputs without a usable reading, as in 1080p59.94; timed, both lock 16 of 16.
With two inputs both read 0.74 to 0.81 ms in 1080i59.94, 1080i50, 1080p50,
1080p59.94 and 720p59.94, with a latency of one frame in each. (That frame is
the card's input's and is taken off since: 6.11.)

**A late picture.** A copy that ends after the boundary makes its picture leave
a frame later, and the card stays that way: the following pictures leave late
too, though they are sent on time, until one is copied within about the first
half of a frame (sent by 4 ms in 1080p59.94, 7 in 1080p50 and 720p59.94, 8 in
720p50, 14 in 1080p29.97 and 1080i59.94, 17 in 1080p25 and 1080i50, 18 in 1080p24
and 1080p23.98). The sound does not move with them, and the time in the QR code
does not either. With the generator sending 1080p50 at 8 ms, one picture held up
by 14 ms left VALID LOCKED at -19.22 ms instead of 0.78, with a latency of 40
instead of 20 ms. The other formats are therefore sent 3 ms into the frame, 5 ms
at the latest: one late picture is followed by one in its place, and the same
test reads 0.78 ms throughout.

1080p59.94 stays at 12.65 ms, since its sound is clean nowhere earlier. Started
from 12.1 ms on, it leaves at the second boundary, at 12.0 ms at the first:
the edge is a copy that ends about 1 ms before the boundary. A copy takes 3.5 ms
at least here, so 12.65 ms is 0.6 ms past it, and a slower copy only adds to
that. Pictures held up by 8, 22 and 38 ms left the reading at 0.79 ms. A PC that
copies in under 3 ms would start on the wrong side; there the moment has to be
measured again.

**The start.** Picture and sound start together, and the loop reads 0.75 to
0.78 ms from one start to the next (one audio sample; ten of ten), and 0.81 once
since. One start in the tests read 0.63 ms, about one 6-sample packet less (6.11), and
kept it while the inputs were reopened, so it comes from the output. Scheduled
playback has done it too. The card reports nothing; starting the output again
restores it.

**What can still break it.** A copy held up beyond the window. Copies of 5.8
to 7.3 ms, about ten a second, tore the sound of an input, which then stayed
about 1 s out of place until the input was reopened; the card reports
nothing. The holder was SysMain's memory work every 15 minutes, and an hour
with SysMain disabled had no jump. Any other heavy program can do the same:
VALID's own test suite beside it brought copies of 16 ms and overflows, so
two inputs leave this PC little room. So VALID counts copies over 5.4 ms.
With two inputs, five of them in a second withhold both inputs' readings
until the copies have been calm for three seconds and the inputs were
reopened, at most once a minute.

**An input that comes back.** When input 2 lost its source and got it back
(a router take), input 1's sound moved by 64 samples and stayed there: it
read LOCKED at -0.565 instead of +0.769 ms, and worse after the next take.
So when the card also sends, an input whose signal comes back is reopened
together with the other, all stopped before any starts, and nothing is read
from either until then (`InputGroup`, `capture.cpp`). A take on one input
therefore interrupts the other's reading for a few seconds too.

**Not covered.** Two different sources in the formats other than 1080p59.94
were not available to test.

## 6.9 DeckLink IP HD Optical: a short break displaces the sound (2026-12-24)

**The fault.** After an input was reopened, now and then every channel read
the same few tens of milliseconds wrong, LOCKED, until something else
restarted the input.

**The cause.** Reopening did not do it. A break of about 5 ms in the incoming
sound stream leaves the card's received sound out of place by another amount
each time (the reading moves by -15 to +48 ms), and the card reports nothing:
no lost signal, no gap in the packet times. When the picture breaks with it, VALID sees the
signal go and reopens the input, which is why the fault looked like the
reopening's.

| what was tried on displaced sound | put right |
|---|---|
| closing and opening the input | 0 of 5 |
| switching the input's sound stream off and on (`IDeckLinkIPFlow`), off for 0 to 500 ms | 35 of 35 |

A sound break of 300 ms or more heals by itself. A break of the picture alone
displaces the sound too, but there reopening the input is enough. After the
stream was switched, the old displaced sound can go on for 2.1 s.

While the input runs, switching its sound stream does not disturb the
picture: ten of ten without a missing frame, the sound silent from about
50 ms to 2.1 s after the switch with its packet times going on, then right.
An input opened after the switch can deliver the old, displaced sound for
those 2.1 s. Ten switches on input 1 moved nothing on input 2, and the card's
NMOS receivers stayed active and unchanged.

**What VALID does.** Every reopen on an ST 2110 card also switches the
input's sound stream off and on, if it carried sound in the last ten seconds
(one that the router has switched off stays off), and leaves the sound out
for the next 3 s (`DeckLinkSource::restart_sound`).

A break in the sound alone gives no sign but the readings, and a real change
of the source looks the same: every LOCKED channel moves by the same amount.
So a move of 0.5 ms or more is shown at once, like any other, and checked
afterwards. When no other move came for 10 s, the sound stream is switched
off and on with the input running (`check_moved`, `check_sound`,
`service.cpp`). The last reading stays on show until the channels are LOCKED
again. A real change is still there then; the card's fault is gone, and the
log says which it was. `/api/status` has `"checking": true` from the move to
the end of the check.

With the generator looped into the card (1080p59.94):

- Before: a displaced value stayed LOCKED (-9.1 ms after a sound break of
  5 ms; 34.2, 35.4 and 40.8 ms after breaks of sound and picture).
- Breaks of the sound alone: shown LOCKED after about 3 s, corrected about
  20 s after the break, 5 of 5 with one input. With both inputs running one
  took 45 s. In a second try slow picture copies tore the sound of both
  inputs (6.8): input 2 read -4.2 instead of 1.1 ms LOCKED and the check
  took that for real. The tear came before the check, and switching the
  sound stream does not cure it.
- Breaks of sound and picture: corrected by the reopen, never shown, 9 of 9.
- Real changes (the generator's offset): 7 of 7 showed and stayed. They took
  8 to 20 s to show, and 8 to 17 s in the build without the check, against 3 s
  for a shift by the card. The rest is the generator's: it computes the new
  sound first and starts it at the end of its 4 s cycle. In the three slowest
  the card also lost one frame's sound 7 to 9 s after the change was sent,
  and the reader started over (10 s); not looked into yet.
- With 12 threads of load the analysis lags: one break was corrected 140 s
  after it.

**The price.** The card's fault is on show for about 20 s before it is
corrected. During a check (about 8 s) the page holds the last reading, and the meters
and Listen are silent for 2 s of it.

**Not known.** What makes such a break in practice: one came about while the
PC was very busy. An input that opens with its sound already displaced and
does not lose its signal has nothing to compare with; the reopen after every
start covers it.

## 6.10 DeckLink IP HD Optical: sound out of place from the launch (2026-12-24)

Twice in one day the loop read a wrong value, LOCKED on all 16 channels, from
the first reading on. The card reported nothing either time.

**After a PC start: -13.50 ms instead of +0.77.** VALID started 43 s after
Windows did, while the PC was still busy (734 pictures dropped as the reader
fell behind). The reopen two seconds after the start did not help. Taking
the input's route away and making it again brought back +0.76, so the sound
was displaced on the receiving side.

**29.05 ms instead of 0.77, on the sending side.** Seen after an afternoon of
starts in several formats. It stayed through seven new starts of VALID, with timed
and scheduled sending alike, through reopened inputs and new routes; both
inputs read it, while a plant source on the same input read its usual 1.08.
A picture and sound test outside VALID measured the same displacement. One
run of the output in 1080i59.94 cleared it.

**The trigger is not known.** About 45 starts did not bring it back: after
format changes, eight idle minutes, VALID killed while sending, routes made
while sending, and sound torn on purpose. The cure of the second is one
observation.

**What VALID does at every launch.** It waits until the PC has been up for
two minutes. On an ST 2110 card the output first sends a second of black and
silence in another format. The inputs are reopened after two seconds of
signal and once more a minute after the launch, each time with their sound
stream switched off and on (6.9), which would also have cured the first of
the two. Nothing is LOCKED during a reopen. The page keeps its booting screen
until the readings are back after the second one: once in 11 launches with two
inputs both read -0.55 ms LOCKED until then (2026-12-25).

## 6.11 DeckLink IP HD Optical: what it reads by itself (2026-12-23)

Desktop Video 16.6, the generator looped from the card's output to its input
as an ST 2110 stream, unless it says otherwise.

**Lip sync.** The loop does not read zero. With timed sending it reads 0.73
to 0.79 ms in every format (6.8). With scheduled sending it read the same but
for 1080p29.97, about -0.2 ms.

All of it is in the sound; the picture has none. Packet captures at
1080p59.94 (2026-12-25) split it: 0.64 ms comes from the card's input, 0.14 ms
from its output, and VALID's own reading adds -0.01. The input's share was
0.64 ms, within 0.04, in 720p59.94 and 1080i59.94 too, and on a source off house
timing; the output's was 0.13 to 0.15 by format. No correction is applied,
and `K_cal` has not been stored.

It is steady: 11 starts of the output, 20 of the input, 11 of VALID and 39 in
a test program all read 0.75 to 0.83 ms. The start that is one packet
(0.125 ms) lower was seen twice in all (0.63 and 0.67); what brings it about
is not known. A PC switched off and on has not been tried.

**Latency.** The picture comes back one whole frame and about 2.4 ms after
it left, in every format tried. The card's low-latency setting does not
change it. The 2.4 ms is mostly the handover to the PC. The extra frame is the
input's: in packet captures of the card's output the event picture's frame
starts on the network at the QR's T, within 0.04 ms, in 1080p59.94,
1080p29.97, 720p59.94 and 1080i59.94. VALID takes both off (`first_line_ns()`), so the loop reads
about 0. The card stamps pictures on its own frame boundary, so Latency moves
in whole frames there.

**Sources off house timing (2026-12-25).** The loop was sent through a format
converter whose vertical reference offset moves the picture within the frame,
at 1080p59.94. Packet captures of the converter's output gave the real delay
at offset 0 and 562 lines; at 281 and 843 it is calculated.

| offset | picture delay | Latency | lip sync expected | lip sync read |
|---|---|---|---|---|
| 0 | 16.62 ms | 16.55 to 16.78 ms | -15.21 ms | -15.19 to -15.21 ms |
| 281 lines | 4.15 ms | -0.06 ms | -2.69 ms | -2.69 ms |
| 562 lines | 8.31 ms | -0.06 to 0.11 ms | -6.86 ms | -6.87 ms |
| 843 lines | 12.5 ms | 0.06 ms | -11.03 ms | -11.04 to -11.11 ms |

Lip sync is right everywhere. Latency is low by the time from the last frame
boundary to the picture's start, up to one frame. The converter's 1080i59.94
output read one field low even at offset 0, because its first field starts
half a frame off the grid. The time from stamp to callback, the stream times
and the sound sample counts are the same as for a source on house timing, so
VALID can neither correct this nor warn.

The step-by-step timing is in "DeckLink IP card: timing and latency reference"
(https://claude.ai/artifact/1ZAMSiyc3Ryfxyhngi9vSW).

**The stamps on its own output are old.** The RTP timestamps the card puts on
the streams it sends were 4.077 s behind PTP, on picture and sound alike, and
not on the frame grid, though the packets leave on time. Starting VALID again
or changing the format does not cure it, and the SDK has no setting for it.
VALID does not use them, but a receiver that goes by timestamps may have
trouble with this output, and so, it seems, has the card itself (6.22). Since
VALID switches the output on itself they have been right (6.23).

**No RTP timestamps.** The SDK offers them for each frame, but the card
refuses: `E_NOTIMPL` on the input and `E_FAIL` on the output, on every
frame, in a small program without VALID too. The counter of dropped network
packets, the PTP margin of error and the count of lost PTP locks are not
implemented either; the card reports only that PTP is locked. So transport
timing cannot be measured on this card, the QR code's time comes from NTP, and
VALID cannot see a packet lost on the way in. The code uses the timestamps if
a driver ever gives them.

**A start is not always clean.** An input opened while its signal is still
settling keeps picture and sound a wrong distance apart until it is opened
again: 17.5 to 58 ms seen. A picture interrupted while the input runs does
the same in whole frames (16.7, 33.4 and 50.4 ms). Neither gives a sign.
VALID reopens the input after each (spec §5.2).

**Not known.**
- Loop readings of 5.4, 7.1 and -10.6 ms after quick source changes on
  2026-12-23. Turning the card's outputs off and on cured it. They were seen
  before the displaced sound of 6.9 was understood, and could not be repeated.
- At some openings one group of channels sat one sample (0.02 ms) from the
  others for the whole run, seen in a test program. That is within reach of
  the coherence column, which shows 0.01 samples.

## 6.12 DeckLink IP HD Optical: repeated and lost sound (2026-12-23)

**One packet in about 3000 is an old one.** Two to three times a second the
card delivers, on all channels, the 6 samples (0.125 ms) from exactly 3072
samples (64 ms) before in place of the right ones. The samples on both sides
are right. It happened with every ST 2110-30 sender that carried usable
sound, replay servers and a sync generator among them, idle PC or busy, and
with 2, 8 or 16 channels captured. It does not happen on the card's own
loop. The switch port counted no errors or drops. The card is the likely
cause, but that is not proven.

It upset the tone and gap fits: on one source 4 channels never locked. The
packets are now found and redrawn before the measurement
(`repeat_repair.hpp`), after which all 16 did, with 216 repairs in 80 s.
The Status tab shows the count, and a steadily rising one is normal. Sound
that itself repeats every 64 ms, such as a steady 1 kHz tone, hides the
fault, so it is left alone there.

**A late callback loses a frame of sound.** When the PC is busy the SDK's
callback can run late. The next one follows about 1 ms later with a picture
and no sound, and that sound (800 or 801 samples) never comes. A small
program without VALID shows it too. The callback thread now runs at the
highest priority on Windows: 7 losses in 60 s of heavy load became none on a
plant source, and 1 stayed 1 on the loop. An overloaded PC can still do it; 6.13 says
what VALID does then.

## 6.13 DeckLink IP HD Optical: a picture without its sound (2026-12-25)

With two 1080p59.94 inputs and the output running, the card now and then
hands over a picture without a sound packet, and that sound never comes: 10
times in 21 minutes, nine of them one picture's 800 or 801 samples, once two pictures'
1602. The next packet is in its right place. The driver's callback was on
time in each case, and only one input was affected at a time.

A gap in the packet times restarted the measurement, so an input lost its
readings for about ten seconds each time. VALID now puts silence in the gap
(two pictures at most, three times a minute) and goes on. Nothing is timed
on an edge within 50 ms of it. With pieces taken out at random places in the
signal, every remaining VALID and BLITS reading was the same as with the
sound whole, to 0.0001 ms, and all channels stayed LOCKED. A change of the
source or the card's own displacement (6.9) at the same moment still shows.

The count is on the page (Settings, Status: Missing audio filled) and in the
log (`audio_filled`).

## 6.14 DeckLink IP HD Optical: the source changes its format (2026-12-25)

A format converter feeding input 2 was switched by hand between 1080p59.94,
1080i59.94 and 720p59.94.

**The card is not told.** The card takes a stream for what its description
(SDP) says. When the sender changes its format and the receiver is not given
the new description, the card reports nothing and writes each line where the
old description puts it. In a 1080p input, 720p lies in the top left corner
and 1080i in the top half (its packets number the lines of a field 0 to 539);
the rest of the frame keeps old pictures. No channel was LOCKED in the 4.5
minutes this lasted. The QR code could still be read, so Latency showed a
number. Back in 1080p59.94 the input read right again by itself.

**The card is told.** It reports the new format and delivers no picture until
the input is opened in it. VALID used to log that and wait.

**What VALID does now.** A reported format is followed: after half a second
the input is opened in it, a reader with that format's profile and `K_cal`
takes over, and once the picture is steady all inputs are reopened together,
for the reason in 6.8. So the other input loses its reading too, once. A
format the card refuses, or VALID does not know, is logged and the input
stays as it was. A format without a VALID profile (the 24 to 30 Hz ones) is
shown but not timed.

A picture in the wrong frame is found from the test signal itself
(`raster_check.hpp`). The flash draws a line across the whole picture at half
height; at row 360, ending at column 1280, it is 720p in a 1080 frame, at row
270 it is 1080i. After two flashes that agree, the page says
FORMAT_MISMATCH and what to do, the measurement starts again, and Latency and
Content are withheld.

**On the card** (about 20 changes, 6 starts). A new description is followed in
3 to 4 s, and 16 channels are LOCKED again after 30 to 32 s at the usual
value; the other input is interrupted once and returns to its value. An input
that starts on a source already in another format follows it in about 3 s.
With a wrong description FORMAT_MISMATCH names the right format 8 to 10 s
after the input is opened, nothing is LOCKED, and it goes 3 to 4 s after the
right description. A 1080i input given a progressive picture gets none from
the card: no input.

**Not covered.** A source at half the picture rate in the same raster does not
show in the picture. Simulated with every picture repeated, 1080p29.97 in a
1080p59.94 input locks 8.3 ms away. On the card nothing was LOCKED in 55 s
(34 s the longest stretch without a reset), but there is no warning either.
A signal without the flash line is not judged. Two inputs on one multicast
with different descriptions disturb each other: the rightly described one said
FORMAT_MISMATCH too. Give both the same description.

## 6.15 Two inputs: the analysis must not fill the PC (2026-12-25)

Twelve logical processors (Xeon E5-1650 v3), two 1080p59.94 inputs and the
generator, both inputs made to search for their tones again every 25 s, two
runs of 5 minutes each:

| analysis + tone search threads, per input | pictures without sound | missed output pictures | output restarts |
|---|---|---|---|
| 8 + 3 | 9 | 17 | 4 |
| 8 + 3, below normal priority | 9 | 0 | 0 |
| 3 + 1 | 0 | 0 | 0 |

The once-a-second burst of the analysis filled every processor, and the card's
callback and the sender lost their moment. So with two inputs each has a
small fixed set of threads: half the machine's logical processors, shared
out. The price is that under this load the readings ran up to 5.4 s behind
live, against 3.9 s. Locking took 12 to 16 s, about as before.

Since then each input is also measured from start to end on a thread of its
own, and both inputs' preview pictures are encoded all the time. On the same
PC that takes 31 % of the processor without a page open and 35 % with two pages
listening, their browsers on that PC too, against 40 % and about 50 % (one
page) the day before. Nothing was lost. Only this PC has been measured.

Those figures are for the default preview, 720p at 30 pictures a second. The
1080p60 preview, same test:

| preview | VALID, no page | VALID, two pages | whole PC, no page | whole PC, two pages |
|---|---|---|---|---|
| 720p30 | 31.3 % | 35.3 % | 32.6 % | 47.2 % |
| 1080p60 | 37.8 % | 51.9 % | 39.1 % | 76.4 % |

1080p60 reached 57 to 60 pictures a second and nothing was lost either, but it
leaves little room, so 720p30 stays the default.

## 6.16 DeckLink IP HD Optical: sound that slips by about a second (2026-12-25)

Seen twice, on input 2, while input 1 had no signal and the inputs' sound
streams were switched off and on often. All 16 channels moved by whole blocks
of 64 samples, then jumped by about 981 ms and read that, LOCKED, for some 40 s,
until the input was reopened. The card reported nothing. Switching the sound
stream (6.9) does not cure this one. What brings it about is not known: later
runs with the other input dark were clean.

The first time, the 981 ms came with the switch that was to check the move
before it (6.9), and the check believed what it read. So now:

- After the switch only the value from before the move or the one after it
  counts (within 0.5 ms). At any other nothing is LOCKED and the inputs are
  reopened, once a minute at most. What is read after that is believed, unless
  it is whole blocks away (6.19).
- A move of all channels by whole blocks of 64 samples (1.33 ms, to within 1.5
  samples, see 6.19) is not LOCKED either, and the inputs are reopened at once, unless
  that was done in the last minute; then it is checked as in 6.9. About one
  real change in 20 looks like that, 4 ms among them, and is LOCKED some 15 s
  later than others.

A move that falls inside the short silence that marks the event was not noticed
at all until now, in 6.9's check either: half the channels are timed by the end
of the silence and half by its start, so the halves step one cycle apart. A step
of some channels is now held against the next cycle once more
(`valid/common_move.hpp`).

The mock card can do both (`MockCard::misplace_restart`, `displace_sound`). On
the card (four minutes with two inputs, changed offsets, and 20 switches of the
sound stream with input 1 dark) none of 6,314 LOCKED values was near a second
off, but the fault itself did not occur, so the new checks have not met it yet.

## 6.17 A clip that jumps (2026-12-25)

A server that loops a clip jumps in picture and sound at once, to any point of
the 4 s cycle. The picture side starts again there (the hand's phase breaks), but
two kinds of jump gave a wrong value, LOCKED on its first cycle:

- **A dip in brightness before the first flash after the jump**, of 2 to 13 % of
  the picture's middle in the test, was taken for the flash. All 16 channels were
  wrong by the same amount, up to 1.3 s, for one or two cycles. The clock's
  event angle is now kept over the jump: one flash is enough if it finds the
  hand where the flashes before did (within 2 degrees), and any other angle needs
  two flashes that agree. Before the very first two flashes there is nothing to
  compare with, and one dip can still mislead.
- **A jump inside the gap that marks the event in the sound.** The gap's start is
  worked out from its end and lies before the jump, so the mark was paired with
  the old picture: the left legs were up to 670 ms off for one cycle. Marks from
  0.8 s before to 0.1 s after a jump are left out.

In the 12 s after a jump a step of more than 100 ms is shown at once but LOCKED
only when a second cycle agrees.

## 6.18 The clock search: something else in the picture moves more (2026-12-25)

**What was seen.** Our output at 1080i59.94, read back on the card. In 3 of
36 searches the clock was found at (957, 547) with radius 197 px instead of
(959.5, 539.5) with 203. In one run of 20 minutes the hand then seemed to
change phase on every third turn, and the picture fit started over every
12 s, 100 times. The readings stayed right (one sample apart).

**Cause.** The search adds up what moves for one turn and takes the largest
moving area. When the title line above the clock changes once in that time,
half of it (653 x 85 px) is a larger area than the narrow ring the hand
moves on. It was turned down as a clock, and a square 1.4 times the circle
fitted to it was left out before looking again. That square reached down over
the top right of the ring, and the circle was fitted to what was left. Without
the card, one 1080i picture without its title line gives the same wrong
position: (956.7, 546.8), 196.6 px.

**Fix.** Only the moving area itself is left out, 12 px wider all round, up to
four such areas. The log names them when the clock is then found ("clock
search: left out what else moved"). `live_robust_damaged_picture` holds it.

**On the card,** with a saved title line, 1080i59.94, a new start each time:
without the fix the position was wrong in 4 of 4 starts ((957, 546), radius
197 px), with the fix it was right in 6 of 6 ((959.5, 539.5), 203 px), and the
log named both halves of the title line.

**Why the title line changed.** It is the start, not a fault in the output. The
output begins with the generator's own settings. The saved text
(`generator_text.json`) is applied after that as a change (`Panel::start` in
`genpanel.cpp`), and the new pictures go out when they are ready. Pictures
saved from the input show the clock without any text first, then the title and
the two labels appear once, during the clock search. In 106 pictures saved
later the title did not change at all. Without a saved text nothing changes, so
a test without one does not show the fault.

**Other picture faults** were tried without the card (20 kinds: fields skipped,
repeated or swapped, pictures shifted, black or grey). One black or half black
picture still moves the circle by up to 6 px, which the hand band then takes up.

## 6.19 DeckLink IP HD Optical: slips that 6.16 missed (2026-12-25)

An audit of the logs from the card found three ways in which displaced sound was
still LOCKED.

**A slip of one block, called real.** The sound had moved by exactly 64 samples,
but the picture's reading moved by 6 samples in the same cycle, so the
difference between the two was no whole block. On that source the picture's
reading wobbled by more than a sample in one cycle of four. The sound is now
held against its own mark from the cycle before, less the test signal's cycle,
unless picture and sound jumped together. Two slips in the logs that went to
the slow check are found this way, and so is one in which some channels moved
by another amount than the rest: three channels of four must agree, and none may
have stood still. The tolerance is 1.5 samples, as the 981 ms jump was a sample
more than whole blocks.

**Sound in pieces.** For two minutes the channels stepped again and again, each
by another amount (-3 to +4.3 ms), LOCKED all along. No rule looked at that, as
the channels did not move together. Now, when two channels or pairs step again
within four cycles, at the same time but by different amounts, nothing is LOCKED
until they are steady. With three such, or two that go on, the inputs are
reopened as well, once in ten minutes at most: a source that is itself so would
otherwise have them reopened for ever. Someone who adjusts one channel or pair
after the other, or all of them once, is not affected.

**A reopen that comes back a block out.** Seen once in 11 launches (-0.55 ms
instead of +0.77). The values from before a reopen are now kept and the first
LOCKED ones after it are held against them. When all are away by the same whole
number of blocks, the inputs are reopened once more at once, and what is read
then is believed. There is no second reopen when the value is the one that led
to the first (a real change by whole blocks) or when the QR code is another
source's.

The rules were tried on the logs from the card: every slip in them is found, and
nothing is reported in the clean stretches. The faults have not come back on the
card since, so its cure is proven on the mock card only.

Not covered, as they have never been seen: pictures that arrive a frame or two
late without a loss of signal, sound that creeps by less than 0.5 ms per cycle,
and half of the channels moving by a block while the others stand still. They
look like changes of the source.

## 6.20 DeckLink IP HD Optical: old rows in the picture (2026-12-25)

**What was seen.** A plant source that read 1.1 ms dropped to 0.7 to 0.9 ms
for 16 s now and then, LOCKED on all channels. The sound was exact in every
turn. About 1 of 20 flashes was timed 0.2 to 1.5 ms late, and each stays in
the reading for the four turns the window holds.

**Cause.** Like the sound (6.12), the picture sometimes holds packets from
before: parts of rows, bit for bit from one or two pictures earlier. A probe
without VALID kept the clock's inner disc of every picture round 133 flashes,
with the same source on both of the card's inputs. 51 flashes had odd half
rows, 166 in all, the same on both inputs, and 147 were exact copies. They
came at other places each time the source's clip repeated, so they are not in
the clip. The card's own loop has none. Whether the card or something before it
does this is not proven.

In a still picture an old row cannot be seen. In the flash it is too bright
while the disc darkens and too dark while it lights up again. Both make the
flash late, and the average over the whole disc took that in.

**Fix.** `video::flash_vertex`: every half row of the disc is timed on its
own. In a clean flash they agree to under 0.001 pictures. Those that do not
are left out, and the flash is timed as before from the rest. Picture noise
pulls all half rows by about as much, so one counts as damaged only when it
pulls eight times as far as is usual in that flash. A flash with nothing to
leave out keeps the value it had. `live_robust_old_rows` puts old
rows into the generator's picture: with 20 % of the middle rows old in every
seventh picture the readings stay within 0.014 ms.

On the card, the same plant source on input 2: with the fix all 226 turns in
15 minutes read 1.097 to 1.117 ms. In 14 undisturbed minutes without it,
soon after, 54 of 210 turns read below 1.05 ms, down to 0.92. The loop reads
0.77 ms with both.

**Not covered.** Old rows elsewhere in the picture only touch the hand's angle,
which is fitted over 16 s and does not show them. Over half of a flash's half
rows damaged is not repaired.
With noise in the picture old rows are only found when they stand out from it:
with a standard deviation of 2 of 255 levels the readings of the damaged
pictures lie within 0.11 ms (0.32 before), with 4 levels within 0.25 (0.39).
Noise alone changes nothing: the readings are the same as without this step.

## 6.21 DeckLink IP HD Optical: the other input joins the same stream (2026-12-25)

**What was seen.** With two inputs running, input 1 was switched to the stream
that input 2 already received. VALID reopened both, as after every loss of
signal (6.8), and input 2 came back LOCKED on all channels at a wrong value:
-9.6 to +46 ms, in all 19 cases that gave a reading. Three more gave none. It
stayed until the next reopen. Input 1 was right each time, and so were both
when input 2 joined input 1's stream (5 of 5) or when input 1 went to a stream
of its own.

**Cause.** The card's; why it happens is not known. The reopen does switch each
input's sound stream off and on (6.9), but with the inputs closed, and that does
not put this sound back. One more switch with the input running does: 9 of 9.

**What VALID does now.**
1. In a reopen, an input whose own signal never went, beside one whose signal
   did, has its sound stream switched off and on once more 3 s after the start,
   before any of its sound counts. The sound counts 3 s after that. So its
   reading comes back about 3 s later than before; there is no extra reopen.
2. When all channels of such an input come back away from their value before the
   reopen by the same amount, and not by whole blocks (6.19), nothing is LOCKED
   until one more switch of the sound has shown whether the move is real. When
   that switch leaves the sound at a third place, the inputs are reopened once
   more, a minute after the last such reopen at the soonest, and what is read
   then is believed, as in 6.19.

**On the card.** Two inputs at 1080p59.94, with VALID's own output and a plant
source, 98 minutes:

| case | times | wrong |
|---|---|---|
| input 1 joins input 2's stream | 16 | 0 |
| input 2 joins input 1's stream | 6 | 0 |
| both change to the same stream at once | 12 | 0 |
| VALID started with both on the same stream | 3 | 0 |
| both left alone on the same stream | 15 min | 0 |

In the first hour, which holds all but the starts, 19 520 channel readings were
LOCKED. Every one was at the value of one of the two sources, and at the right
one at the end of every step; for up to 3 s after a switch the old value can
still be shown.

The second step was not needed there. It was in the tests of 6.22, three times,
each after VALID had reopened both inputs because of a sound out of place. One
input had stayed on its own stream: +35.40 ms became +0.78 ms, and nothing was
LOCKED at the wrong value. The other two were an input with a plant source's
picture and our output's sound, and the next part of the test began before they
had settled. In one of them the second switch did put the sound at a third
place. That the reopens then end is shown on the mock card only.

## 6.22 DeckLink IP HD Optical: sound from one source, picture from another (2026-12-25)

An input can take its picture from one sender and its sound from another. Two
sources that both send VALID are then as far apart as their cycles happen to
be, so the reading is large and right. To test it, both inputs were crossed at
the same moment: the distance between the sources drops out, and the two
readings must add up to what they add up to uncrossed.

| sources crossed | distance | sum expected | sum read |
|---|---|---|---|
| two plant sources | 1.69 s, 1.60 s | 2.23 ms | 2.20 to 2.23 ms |
| this card's own output and a plant source | 0.92 s | 1.87 ms | 83.7, 73.7, 72.7 ms |

**Two plant sources are right,** in all five crossings, and so is each input
after it is put back. Offsets past 1.6 s are shown as RANGE_WARNING, not LOCKED.

**The card's own output is not,** when it is mixed with another source. The
sums show that without knowing the distance. With the distance taken from each
source received whole, our picture with the plant's sound read about 45 ms late,
the same every time and on both inputs. The plant's picture with our sound read
roughly 16 to 37 ms late, another amount from time to time, and in 5 of 16 tries
the card gave no sound at all. How the error splits between the two is
approximate: the distance is known to a few milliseconds at best. All readings
were right again once picture and sound came from the same source, and an input
that stayed on one source kept its value.

**Cause.** Not proven. The likely one is that this output's RTP timestamps are
about 4 s old (6.11): the card seems to place the sound against the picture by
them, in a buffer of 64 ms (6.12). VALID cannot see the timestamps, so it can
neither correct this nor warn.

**So:** do not judge a sound by the picture of VALID's own output on this card,
or the other way round. (This was measured with timestamps 4 s old, see 6.23.)
Both plant sources tried were of the same make; others
have not been tried.

## 6.23 DeckLink IP HD Optical: a restart of Windows (2026-12-26)

**What the card forgets.** After a restart of Windows its output streams are
off and nothing is connected to its inputs. It shows that nowhere but on its
own NMOS page (`master_enable` false for every sender and receiver, no
description at the receivers). The SDK takes the pictures as if all was well:
VALID counted 34,000 as sent on time while nothing reached the network, and a
receiver came back the moment `IDeckLinkIPFlow::Enable` was called for the
output, without a new route. Starting only VALID again loses nothing. A test
program had switched the streams on at every start until then, which hid this.

**What VALID does.** It switches the picture and sound streams of its output on
at every start (`Output::switch_on`), and says so on the page if the card
refuses. What each input is connected to is kept in `input_routes.json`
(`RouteFile`), and connected again when an input is opened with nothing in its
place (`Input::remember`). An input that has a route is never touched. The
card's own output has new RTP source numbers after a restart, so its present
description is used, not the one kept.

| | without | with, five times |
|---|---|---|
| card before VALID opens it | all off, no route | all off, no route (read in three of the five) |
| output on the network | no, until switched on by hand | yes |
| input | no signal | 16 channels LOCKED at 0.748 to 0.781 ms, 204 to 205 s after Windows started |

The last of the five had both inputs on, the first on the card's own output and
the second on a plant source. Each got its own route back: 0.777 and 1.125 ms,
16 channels each. The recorder began too late in the last two to see the card
before VALID opened it; the times there are from VALID's own log. No picture of the output was missed in any of them. The card's
output showed its last picture when idle in the first three and black in the
last two; that makes no difference.

**Ten starts of VALID alone, both inputs on.** All ten kept both routes. All 16
channels of each input were LOCKED 32 to 36 s after the start, and again after
82 to 86 s, when the inputs have been reopened once more (6.10). The last value
of each start was 0.785 to 0.823 ms on the first input and 1.108 to 1.144 ms on
the second. No picture was missed, and none was sent more than 0.15 ms late.

**A route the router took away comes back too.** Disconnecting a receiver over
NMOS leaves the description in the card, and no call says whether a stream is
on. So VALID cannot tell an input that was disconnected on purpose, and after a
restart of Windows it connects that one as well. A start of VALID alone leaves
it disconnected.

**The age of the output's timestamps (6.11) went with it.** An analyzer read
4.077 s before the first restart and 1.081 s after it, when the output was
switched on by hand ten minutes after VALID had begun to send. After all
five restarts in which VALID switched it on while opening the card, it read
0.6 ms for the picture and 0 to -0.02 ms for the sound. Starting only
VALID did not change the 1.081 s, and switching the output off and on for a
second while it sends did not change the 0.6 ms. It may be set when the output is first switched on
after a start of Windows; that is a guess.

**A start of VALID alone makes the analyzer's highest picture value jump.** It
was 0.622 ms before the ten starts, and 34, 434 and 517 ms when it was read
during them, each time with a new start in between. The lowest value stayed at
0.611 ms and the sound did not jump. VALID counted nothing late while it was
running. The card shows its idle picture while VALID is closed, so a few
pictures may be off where one takes over from the other; that is a guess, and
the highest value over a long run without a start has not been read yet.

**A change in Desktop Video Setup while VALID runs.** When the idle picture was
changed there, the card reported the input as not connected for 29 s. The
picture and sound kept coming and all 16 channels stayed LOCKED.

**Not known:** a cold start with the power off, and whether mixed sources
(6.22) read right now that the timestamps are.

## 6.24 Latency while the operating system corrects its clock (2026-12-26)

Our own output on the card should read about 0. Over two hours its Latency
followed the rate at which Windows was correcting the PC's clock (from the
time server's replies in VALID's log, readings over 5 cycles). The marks (\*)
and (†) are explained at the end of this section:

| PC clock runs | own output, on the card (\*) | simulated, own output (true 0) | simulated, another source (true 40) |
|---|---|---|---|
| 10 ppm slow (not corrected) | -0.10 | -0.2 to -0.1 | 39.5 to 39.9 |
| 30 ppm fast | -0.17 | -0.2 to 0.0 | 39.9 to 41.3 |
| 70 ppm fast | -0.46 | -0.4 to -0.2 | 39.9 to 43.2 |

The first reading after a start was once -1.5 ms. Lip sync was not affected:
it uses no clock of the PC.

Times taken a few seconds apart did not fit together. The reader puts stream
time on the PC's clock by the earliest arrival of the last 10 s, the QR's T is
taken about 3 s before its event, and the time server's correction is up to
64 s old. The simulation is VALID's own `Clock`, `Timeline` and `Monitor` on a
made-up clock.

VALID now takes all these times from the PC's steady counter, which Windows
does not correct (`utc::system_ns()`), and the time server puts it on UTC.
Without a time server the system clock's time is used, as before.

Tried on the card on 2026-12-27 (†): the PC's clock was set 250 ms back once, and
the two builds took turns while Windows corrected it by about 4 ms a minute
(65 to 71 ppm). Our own output on both inputs, 1080p59.94, the last 7 of each
10 minutes, readings over 5 cycles, median (lowest to highest), still without
the two changes below:

| build | input 1 | input 2 |
|---|---|---|
| before | -0.43 (-0.50 to -0.36) | -0.42 (-0.49 to -0.35) |
| steady counter | -0.10 (-0.14 to -0.05) | -0.09 (-0.14 to -0.04) |
| before | -0.43 (-0.50 to -0.36) | -0.41 (-0.48 to -0.34) |
| steady counter | -0.10 (-0.13 to -0.04) | -0.10 (-0.14 to -0.05) |

In the first run of the build before, Latency was -0.09 until Windows began
correcting and -0.43 from then on. Lip sync stayed at 0.75 to 0.79 in all four.
Only our own output was tried, not another source.

The steady counter alone was not enough. The appliance's runs 9 to 12 ppm slow
(it differs by start of Windows), so between the time server's replies, 64 s
apart, VALID's UTC fell behind. Against the house's frame grid, in that build's
log with the card's own frame boundaries: 0.27 to 0.42 ms low on average by
run, 1.43 ms at worst. (\*) Our own output hides that, another source's Latency
would not. The -0.10 ms that remained on our own output had another cause: the
QR's T followed VALID's clock only once it was 0.2 ms off, so it trailed by
0.1 ms on average, behind a clock that runs slow. The build before the steady
counter showed the same: -0.09 while the PC's clock ran slow, +0.02 while it
ran slightly fast. (\*)

- VALID learns the counter's rate from the time server's replies and takes it
  into account between them, and in the 10 s of arrivals. On the appliance's
  network that takes three to four minutes after a start; until then the error
  is as above. `clock.counter_ppm` in the status is the rate, null until it is
  known. A step of the server or a change of the rate is learned anew.
- T is taken from the clock as it is, once a second. The beacon holds it
  through an event, as before.

The same logs' replies put through the new `Clock`: 0.03 ms or less off on
average by run, 0.17 ms at worst, once the rate was known. In the simulation
our own output then reads 0.00 and another source 40.00, at any rate from
-10.8 to 60 ppm.

Tried on the card on 2026-12-27 (†), three starts of 15, 15 and 48 minutes: the
rate was known after three to four minutes and stayed at -10.9 to -11.2 ppm.
VALID's UTC then stood within 0.03 ms on average, 0.11 ms at worst, of the
card's frame boundaries in PTP time. Where the card's own timing was right (see
below), our own output read 0.01 ms, always between -0.02 and 0.02. Only our own
output was tried, not another source.

**Latency wrong by whole milliseconds after a start: the card.** (†) In 11 of 30
starts that evening our own output read 2 to 9 ms low, steadily until the next
start, with lip sync right: 6 of 10 with this build, 2 of 10 with the steady
counter alone and 3 of 10 with the build before it. The builds took turns. That
is too few to compare the rates, but VALID's clock isn't involved. The card's
own values show the fault: the input's frame boundary was off from the output's
by the amount that Latency was off, to 0.1 ms, in every wrong start whose build
logged them (8 of the 11).

The whole milliseconds have a reason. The card's frame grid should run from the
PTP epoch. That evening the output's grid began at a whole second of PTP time
instead: in 20 of 20 starts, to 0.005 ms, by an independent PTP-locked
analyzer. 60 pictures last 1001 ms, so a grid that begins N seconds later lies
N ms earlier. At a wrong start the inputs' grid began 2 to 9 s after the
output's. At a right one the card had put its output on the inputs' new grid as
they came up.

Until that afternoon the output was on the house grid. (\*) It has been off
since one start of VALID, a few minutes after the card's RTP timestamps had
jumped, at which the card's output stopped for 85 s and its clock was stepped
10 times. After two earlier jumps that day the grid was right again at the next
start. Neither losing and regaining PTP nor a restart of Windows cured it, and
PTP read as locked. Not known: what makes the card do it.
In that state another source's Latency should be wrong too, even when our own
output reads 0 (not tried).

**After a power-off** (2026-12-28, the PC fully unplugged, VALID since then the
only one of our programs on the card, so without a mark): 10 of 10 starts with
this build were right. The output's first packet came 0.622 to 0.627 ms after
the house's frame boundary, as on the house grid, and the inputs' frame
boundaries were within 0.07 ms of the output's. Our own output read 0.00 to
-0.01 ms (median per start; every reading over 5 cycles -0.02 to 0.02). In 5 of the starts it was on
both inputs, in the other 5 input 2 had a plant sender without a QR time, so no
Latency. All 32 channels locked in every start. Each start ran for two minutes,
too short to learn the counter's rate.

A run of 20 minutes the next morning, also with VALID alone, did learn it, after
2 min 47 s: -10.62 to -10.48 ppm. From then on our own output read -0.01 to
0.02 ms on both inputs, and VALID's UTC was within 0.02 ms on average, 0.07 ms
at worst, of the card's frame boundaries. No picture was dropped. Behind the
booting screen input 2 read 0.05 to 0.06 ms for 8 s: in the first half minute
the time server's replies come every few seconds, each moved VALID's UTC by up
to 0.1 ms, and there were only the first few cycles to take the median of.

The counter's rate is set when Windows starts. Against the card's pictures,
which follow PTP and need no time server, it was -10.48 ppm in that run, as
learned, and on 2026-12-26 and 27 it changed only over a restart of Windows:
-9.3, -11.3 to -11.7, -9.5, -11.0, and -10.4 to -10.5 since the power-off. So it
has to be learned anew at each start of VALID, as it is.

(\*) Found while two programs had the card open, at least at times: VALID, and a
test program that switched routes through the driver, about a second each time,
or that made the card lose PTP and find it again. DeckLink cards are not meant
for that, so it may have caused or changed what was seen. To be repeated with
VALID alone. For the grid that went off: by its own log the PTP program had
closed the card three and a half minutes before that start, and VALID had run
beside it until then.

(†) VALID was the only one of our programs on the card, but this was after tests
under (\*), without the power having been off since. The card's state may come
from them. Repeated after a power-off so far: the starts, see above. The builds that took turns ran on
the card in the same state.

Not dependent on the card: the simulation, the rate of the PC's counter and the
replay of the time server's replies. Not known: whether the card maker's own
background programs hold the card open; they ran in every test.

## 7. Not yet verified

- **Native 1080p59.94 render (§3.5).** The deployment format. The decoder
  is shown working at 1080 geometry on editor re-renders of the 720p
  reference (§6.3), but not on the generator's own 1080p output (stroke
  widths, anti-aliasing). Requires a native 1080p capture. The 1080p source
  read on the card so far is the 720p clip, converted. Audio findings above
  are raster-independent and do carry over.
- **Non-59.94 formats.** Per §1.1 the analyzer must tolerate 720p and
  50 Hz sources. All audio findings here are raster-independent, but the
  *cycle period is not frame-rate-independent*: this source measures
  4.00400 s (240 frames at 59.94), while a 50 Hz source would run a
  commensurate 4.000 s / 200 frames, and §3.7 shows tone length is an
  operator-settable knob besides. The measured-period tracking of §6.3 is
  therefore load-bearing and must never be short-circuited with a
  constant. No 50 Hz reference material is currently available to
  characterize against, so 25 and 50 Hz are not offered (2026-12-25).
- **The rest of the list for the DeckLink IP HD Optical** is in §6.8 to
  §6.23, under "not known" and "not covered".
- **Glass through a broadcast camera and a DeckLink.** Only a Mac webcam recording exists (§6.5). Cycle scatter, rolling shutter and K_cal per phone model still need real hardware.
- **Progressive pictures sent as interlaced (PsF).** A 1080p29.97 render
  tagged as interlaced reads 8.35 ms low (sound early): half a field pair,
  because both fields show the same instant while the reader takes the second
  one as half a frame later. Seen with a file (2026-12-25), no such plant
  signal tried. A true 1080i59.94 source is right.
- **Gap depth / mono-sum diagnostic (§6.3).** The gap floor is not
  perfectly silent — low-level carrier leakage around −60 dBFS is present
  near the end of some gaps, far below the −20 dB full-break threshold, so
  the diagnostic is unaffected. Worth confirming on plant signals. The
  diagnostic is built (Dec 2026, `MONO_SUM_SUSPECT`): a loopback pair
  summed to mono dips by −6.7 dB and is flagged within 8 s; no real
  mono-summed capture has been checked yet.

## 8. Method notes

Two bugs found and fixed during this work, recorded because both produce
plausible-looking wrong answers:

- **Phase unwrapping across gaps** biased every frequency estimate ~4.5%
  low. The tone is gated off during gaps, so the phase there is noise;
  unwrapping through it drops cycles. Frequency is now estimated only on
  the longest contiguous tone segment. Channels 2 and 6 then failed
  downstream too — their f₀ was off by +200 Hz, so the ±100 Hz demod
  lowpass rejected the actual tone and leg detection collapsed.
- **`scipy.signal.hilbert` wraps circularly**, contaminating the edges of
  any short window it is called on. Compute the analytic signal once over
  the full channel and slice afterwards.

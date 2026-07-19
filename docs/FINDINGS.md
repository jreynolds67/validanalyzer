# Characterization Findings — M2

Independent re-derivation of `ANALYZER_SPEC.md` §3 from the production
reference, per the spec's own instruction that the toolkit must be able to
re-derive its numbers rather than hard-code them.

**Source:** `media/valid_ref_720p5994.mov` — ProRes 422 HQ, 1280×720p59.94
progressive, 16 × 24-bit PCM @ 48 kHz, 21.3213 s, 1278 frames. Container
metadata matches §3 exactly.

**Reproduce:** `python -m tools.characterize audio media/valid_ref_720p5994.mov`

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

The gap *end* is equally sharp: the tone resumes as a step, landing on a
carrier zero crossing (consistent with the phase-locked oscillator of
§3.2). What looks like a ~12-sample rise in the raw data is just the sine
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
   mute lands *on a zero crossing*, so the edge carries no wideband click —
   the information is in the absence of subsequent samples, not in a
   transient. This tempers the §10 error-budget reasoning, which assumes a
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

## 3. Not yet verified

- **All video claims (§3.4–3.6).** No video characterization run yet.
- **1080p59.94 geometry (§3.5).** The deployment format. The spec's clock
  geometry there is explicitly predicted, not measured, and this reference
  is 720p — so it cannot be validated from available material. Requires a
  real 1080-line capture once the DeckLink arrives. Audio findings above
  are raster-independent and do carry over.
- **Non-59.94 formats.** Per §1.1 the analyzer must tolerate 720p and
  50 Hz sources. All audio findings here are raster-independent, but the
  *cycle period is not frame-rate-independent*: this source measures
  4.00400 s (240 frames at 59.94), while a 50 Hz source would run a
  commensurate 4.000 s / 200 frames, and §3.7 shows tone length is an
  operator-settable knob besides. The measured-period tracking of §6.3 is
  therefore load-bearing and must never be short-circuited with a
  constant. No 50 Hz reference material is currently available to
  characterize against.
- **Glass signal (§4).** Not yet examined.
- **Gap depth / mono-sum diagnostic (§6.3).** The gap floor is not
  perfectly silent — low-level carrier leakage around −60 dBFS is present
  near the end of some gaps, far below the −20 dB full-break threshold, so
  the diagnostic is unaffected. Worth confirming on plant signals.

## 4. Method notes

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

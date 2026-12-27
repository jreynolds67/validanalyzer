// VALID audio decoder: carrier frequency, gap detection, gap-start edge
// timing, cycle epochs (spec 6.1-6.4, 7 step 1).
//
// C++ port of the frozen Python reference (python_deprecated/tools/characterize/audio.py,
// python_deprecated/tools/decode/pipeline.py at commit 61b5f13). Accepted against vectors
// exported by python_deprecated/tests/export_vectors.py: epochs must agree within 1 us.
#pragma once

#include <optional>
#include <limits>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace valid::audio {

// Envelope threshold (fraction of tone level) and minimum gap length.
inline constexpr double kGapThreshold = 0.5;
inline constexpr double kMinGapS = 0.050;

struct FrequencyEstimate {
    double f0_hz;   // NaN if no usable tone segment
    double stderr_hz;
};

// Longest run of tone-present samples, trimmed by 40 ms at each end.
std::pair<std::size_t, std::size_t> longest_tone_segment(std::span<const double> x, int fs);

// Carrier frequency: FFT peak + parabolic interpolation, then the slope of
// the unwrapped demodulated phase over one contiguous tone segment.
FrequencyEstimate estimate_frequency(std::span<const double> x, int fs);

// Mean power of the f0 component of x (a single-bin DFT at the exact
// frequency) and the mean power of x. A gated tone at f0 gives
// at_f0 / total = its on-time share; another tone gives ~0.
struct ToneEnergy { double at_f0 = 0, total = 0; };
ToneEnergy tone_energy(std::span<const double> x, int fs, double f0);

// Normalised narrowband envelope (quadrature demodulation, 1921-tap FIR,
// group delay removed). 1.0 = tone level.
std::vector<double> narrowband_envelope(std::span<const double> x, int fs, double f0,
                                        double bw_hz = 100.0);

struct Gap { double start_s, end_s; };

// Gap depth (spec 6.3). A VALID gap is a full break (below -20 dB); with
// the two legs of a pair summed to mono each gap is only a dip (one leg
// still sounding, about -6 dB). Counts gap-length (0.25-0.5 s) drops below
// -2 dB in the narrowband envelope at f0, split by their floor.
struct GapDepths {
    int breaks = 0;        // floor below -20 dB
    int dips = 0;          // floor between -20 and -4.4 dB
    double dip_db = 0;     // median dip floor, dB re tone level
};
GapDepths gap_depths(std::span<const double> x, int fs, double f0);
std::vector<Gap> find_gaps(std::span<const double> envelope, int fs);

// Stage 1: centred-power 50 % crossing. Phase-dependent bias up to ~5
// samples; only a starting point for fit_gap_start.
double refine_gap_start(std::span<const double> x, int fs, double coarse_s, double f0,
                        double search_ms = 10.0);

// Stage 2: phase-independent least-squares fit of a band-limited muted
// carrier (spec 6.4). Returns t_init_s unchanged if the fit is not usable.
double fit_gap_start(std::span<const double> x, int fs, double t_init_s, double f0,
                     int half_window = 32, double fit_ms = 20.0,
                     double search_samples = 8.0);

enum class Leg { None, Left, Right };
const char* leg_name(Leg leg);

// VALID8 channel role, read from the signal alone: the measured carrier
// frequency picks the pair and the leg (gap count) picks the side. The
// Snell & Wilcox VALID8 assignment is 980 Hz = L/R, 432 Hz = C/LFE,
// 990 Hz = Ls/Rs, 436 Hz = Lo/Ro (our references: 979.520, 432.567,
// 989.510, 436.563 Hz). A 1.001 rate scale stays inside the tolerance.
// Returns "L", "R", "C", "LFE", "Ls", "Rs", "Lo", "Ro", or nullptr when
// the frequency is not one of these pairs or the leg is unknown.
const char* valid8_role(double f0_hz, Leg leg);

// GLITS / VALID8 group letter from the measured carrier, as a commercial analyzer reads
// it (A-H, the eight group frequencies in order: 979.5, 432.6, 989.5,
// 436.6, 1005.2, 444.3, 1014.0, 448.6 Hz at 59.94). A 1.001 rate scale
// (the 50 Hz family) stays inside the tolerance. 0 when f0 is none of them.
char glits_group(double f0_hz);

struct ChannelEpochs {
    std::vector<double> epochs_s;
    Leg leg = Leg::None;
    std::optional<double> f0_hz;
    // Tone is present but its gaps do not have the VALID shape (spec 7.1
    // family gate): e.g. BLITS line-up or programme. No epochs are given.
    bool family_mismatch = false;
};

// Cycle-epoch times for one channel. Right-leg epochs are referred back by
// the measured intra-cycle spacing; left-leg epochs are moved later by the
// profile's left_gate_lead_samples (spec 3.3).
ChannelEpochs audio_epochs(std::span<const double> x, int fs, int left_gate_lead_samples = 0);

// Carrier phase at a cycle epoch (spec 6.5), for the coherence and
// polarity readouts. VALID carriers have a whole number of cycles per
// sequence and rise through zero at the epoch on every channel, so each
// channel's carrier is a clock far finer than its gate edge.
//
// Fits A*sin(w(n - n_e) + phi) + dc by least squares over the clean tone
// within +/-half_window_s of the edge-derived epoch (gaps and 5 ms either
// side of them are excluded). phi near 0: carrier and edge agree. phi
// near +/-180 deg: the leg is inverted (the edge fit is polarity-blind).
// The result is the time of the carrier's rising zero (falling, for an
// inverted leg) nearest the epoch: the edge picks the carrier cycle, the
// phase locates the zero within it.
//
// Never a lip-sync measurement: plant EQ and filters move phase delay
// independently of group delay (spec 6.5).
struct CarrierEpoch {
    double t_s = 0;           // seconds from x[0]
    bool inverted = false;
    double residual_deg = 0;  // phi after the polarity flip, (-90, 90]
    double amplitude = 0;
    double fit_rms = 0;       // residual rms, same units as x
    std::size_t samples = 0;  // samples used by the fit
};
std::optional<CarrierEpoch> carrier_epoch(std::span<const double> x, int fs, double f0, double epoch_s,
                                          double half_window_s = 1.5);

// The two halves of audio_epochs, for callers that process audio
// incrementally (the live loop fits only newly arrived gaps).
//
// Fitted gap-start times (seconds from x[0]) of every complete gap in x.
// Gaps longer than max_gap_s are not counted (the live reader passes ~1 s:
// a VALID gap is 375 ms, and a longer break is the tone stopping, as for a
// voice ident block).
std::vector<double> gap_starts(std::span<const double> x, int fs, double f0,
                               double max_gap_s = std::numeric_limits<double>::infinity());
// The same, and each gap's floor (lowest envelope, 1.0 = tone level) in
// `floors`: a VALID break goes below 0.1, a mono-summed pair's only to ~0.5.
std::vector<double> gap_starts(std::span<const double> x, int fs, double f0, std::vector<double>& floors,
                               double max_gap_s = std::numeric_limits<double>::infinity());
// The same, with each gap's length too (between the envelope's half-level
// crossings: 375 ms on a VALID gap, whatever the noise, within ~1 ms).
struct FittedGap { double start_s, length_s, floor; };
std::vector<FittedGap> fitted_gaps(std::span<const double> x, int fs, double f0);

// Leg classification and epochs from a run of consecutive gap starts.
// The family gate checks the VALID shape on the medians: left legs repeat
// every 3.9-4.1 s; right legs alternate a 0.70-0.80 s intra spacing with
// a remainder that sums to a 3.9-4.1 s cycle. Anything else is
// family_mismatch, never a number.
// Fewer than three starts always classifies as a left leg (as the
// reference does), so callers must supply enough history.
ChannelEpochs epochs_from_starts(std::span<const double> starts, int fs, int left_gate_lead_samples);

}  // namespace valid::audio

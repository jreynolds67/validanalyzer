#include "valid/blits.hpp"

#include "valid/audio.hpp"
#include "valid/dsp.hpp"

#include <algorithm>
#include <cmath>
#include <map>
#include <numbers>

namespace valid::blits {

namespace {

// Frequencies, indexed by Tone. Tech 3304: idents on the notes A and E.
// 1.5 kHz ends a BLITS2 (commercial generator's group 2) sequence in place of 2 kHz.
constexpr double kHz[] = {82.5, 660.0, 880.0, 1000.0, 1320.0, 2000.0, 1500.0};
constexpr int kTones = 7;

constexpr double kWindowS = 0.040;      // 25 Hz resolution: 880 vs 1000 Hz well apart
constexpr double kHopS = 0.010;
constexpr double kFloorPeak = 0.0056;   // -45 dBFS peak: quieter is silence
constexpr double kPurity = 0.6;         // share of the window's power in one tone (rejects speech)
constexpr double kMinRun = 0.05;        // shorter runs are edge flicker
constexpr double kBurstMin = 0.3, kBurstMax = 1.0;   // section-1 burst (600 ms nominal)
constexpr double kLeadMin = 2.0, kLeadMax = 12.5;    // burst start -> 2 kHz start
constexpr double kRefRunMin = 0.15;     // section-2 pieces are 300 ms
constexpr double kAnchorMin = 1.2;      // 2 kHz must last this long (3 s Tech 3304, 1.7 s ring)
constexpr double kSameSetS = 0.15;      // section-3 starts this close = one BLITS set
constexpr double kDefaultSlotS = 0.8;   // Tech 3304 burst spacing, used only as a last resort
constexpr double kHistoryS = 30.0;
// Samples kept per channel for the fits: a whole 600 ms burst plus the
// classifier's lag behind its end.
constexpr double kHistS = 1.2;
constexpr double kLevelTrimS = 0.1;     // burst level fit skips this much of each (coarse) end
constexpr double kEdgeSearchMs = 100.0; // edge search about the classifier's coarse end
constexpr double kEdgeAgreeS = 0.06;
constexpr double kEndWaitS = 0.08;      // audio needed after a section-3 end before it is timed    // fitted end must be this close to the coarse end
// Section-3 starts (nominal): 10.1 s in the 12 s ring variant, 10.2 s Tech 3304; a
// downmix's slots are placed against them when spacing alone is ambiguous.
constexpr double kSec3Nominal[] = {10.1 * 1.001, 10.1, 10.2};

// Sequence slot families, Tech 3304 order L R C LFE Ls Rs.
constexpr Tone kSlotTone[6] = {Tone::Front, Tone::Front, Tone::Centre, Tone::Lfe, Tone::Surround, Tone::Surround};
const char* const kSlotRole[6] = {"L", "R", "C", "LFE", "Ls", "Rs"};

bool is_ident(Tone t) { return t == Tone::Lfe || t == Tone::Surround || t == Tone::Front || t == Tone::Centre; }
bool is_anchor(Tone t) { return t == Tone::Ref2k || t == Tone::Ref1k5; }

int slot_of(const std::string& role) {
    static const char* order[] = {"L", "R", "C", "LFE", "Ls", "Rs"};
    for (int i = 0; i < 6; ++i)
        if (role == order[i]) return i;
    return -1;
}

// Least-squares a*sin + b*cos + c at angular rate w (rad/sample), samples
// [i0, i1) of x, phase referenced to sample 0. Returns amplitude and phase.
bool sine_fit(std::span<const double> x, std::size_t i0, std::size_t i1, double w, double& amp, double& phase,
              double& rms) {
    const std::size_t n = i1 - i0;
    if (n < 8) return false;
    std::vector<double> bs(n), bc(n), b1(n, 1.0);
    for (std::size_t i = 0; i < n; ++i) {
        bs[i] = std::sin(w * double(i0 + i));
        bc[i] = std::cos(w * double(i0 + i));
    }
    double coef[3];
    if (!dsp::solve_least_squares3(bs, bc, b1, x.subspan(i0, n), coef)) return false;
    amp = std::hypot(coef[0], coef[1]);
    phase = std::atan2(coef[1], coef[0]);
    double ss = 0;
    for (std::size_t i = 0; i < n; ++i) {
        const double r = x[i0 + i] - (coef[0] * bs[i] + coef[1] * bc[i] + coef[2]);
        ss += r * r;
    }
    rms = std::sqrt(ss / double(n));
    return true;
}

}  // namespace

std::optional<double> tone_peak(std::span<const double> x, int fs, double f_hz) {
    if (x.size() < static_cast<std::size_t>(fs / f_hz * 8)) return std::nullopt;
    double w = 2 * std::numbers::pi * f_hz / fs;
    // Frequency: the phase of four sub-blocks drifts linearly by the error.
    constexpr int kBlocks = 4;
    const std::size_t len = x.size() / kBlocks;
    for (int iter = 0; iter < 3 && len >= static_cast<std::size_t>(fs / f_hz * 2); ++iter) {
        double ph[kBlocks], c[kBlocks];
        for (int b = 0; b < kBlocks; ++b) {
            double a, r;
            if (!sine_fit(x, b * len, (b + 1) * len, w, a, ph[b], r)) return std::nullopt;
            c[b] = (b + 0.5) * double(len);
            if (b) while (ph[b] - ph[b - 1] > std::numbers::pi) ph[b] -= 2 * std::numbers::pi;
            if (b) while (ph[b] - ph[b - 1] < -std::numbers::pi) ph[b] += 2 * std::numbers::pi;
        }
        double mc = 0, mp = 0;
        for (int b = 0; b < kBlocks; ++b) { mc += c[b]; mp += ph[b]; }
        mc /= kBlocks; mp /= kBlocks;
        double num = 0, den = 0;
        for (int b = 0; b < kBlocks; ++b) { num += (c[b] - mc) * (ph[b] - mp); den += (c[b] - mc) * (c[b] - mc); }
        // a*sin(w n) + b*cos(w n) = A sin(w n + phase): a frequency error
        // dw makes the fitted phase grow by dw per sample.
        const double dw = num / den;
        w += dw;
        if (std::abs(dw) < 1e-9 * w) break;
    }
    double amp, phase, rms;
    if (!sine_fit(x, 0, x.size(), w, amp, phase, rms)) return std::nullopt;
    if (!(amp > 0) || rms > 0.05 * amp) return std::nullopt;
    return amp;
}

Detector::Detector(int sample_rate)
    : fs_(sample_rate),
      window_(static_cast<int>(std::lround(kWindowS * sample_rate))),
      hop_(static_cast<int>(std::lround(kHopS * sample_rate))) {
    win_.resize(window_);
    for (int n = 0; n < window_; ++n)
        win_[n] = 0.5 - 0.5 * std::cos(2 * std::numbers::pi * (n + 0.5) / window_);
    cos_.assign(kTones, std::vector<double>(window_));
    sin_.assign(kTones, std::vector<double>(window_));
    for (int k = 0; k < kTones; ++k)
        for (int n = 0; n < window_; ++n) {
            const double ph = 2 * std::numbers::pi * kHz[k] * n / fs_;
            cos_[k][n] = win_[n] * std::cos(ph);
            sin_[k][n] = win_[n] * std::sin(ph);
        }
    reset();
}

void Detector::reset() {
    for (auto& c : ch_) {
        c = Chan{};
        c.ring.assign(window_, 0.0);
        c.hist.assign(static_cast<std::size_t>(kHistS * fs_), 0.0);
    }
    edges_.clear();
    // Keep the clock running: results() ages evidence against it.
}

void Detector::restart() {
    reset();
    frames_ = 0;
    channels_ = 0;
}

std::vector<Edge> Detector::take_edges() {
    std::vector<Edge> out;
    out.swap(edges_);
    return out;
}

std::vector<double> Detector::history(const Chan& c, double from_t, double& t_first) const {
    const std::size_t h = c.hist.size();
    const long long first = std::max<long long>(frames_ - static_cast<long long>(h), std::llround(from_t * fs_));
    const std::size_t n = first < frames_ ? static_cast<std::size_t>(frames_ - first) : 0;
    std::vector<double> x(n);
    // hist[hpos] is the oldest of the last h samples.
    for (std::size_t i = 0; i < n; ++i) x[i] = c.hist[(c.hpos + (h - n) + i) % h];
    t_first = double(frames_ - static_cast<long long>(n)) / fs_;
    return x;
}

void Detector::closed(int ci, Segment& s) {
    Chan& c = ch_[ci];
    const double len = s.t1 - s.t0;
    if (is_ident(s.tone) && len >= kBurstMin && len <= kBurstMax) {
        double t_first = 0;
        const auto x = history(c, s.t0 + kLevelTrimS, t_first);
        const double t_stop = s.t1 - kLevelTrimS;
        const auto n = static_cast<std::size_t>(std::max(0.0, (t_stop - t_first) * fs_));
        if (n > 0 && n <= x.size())
            if (const auto a = tone_peak(std::span<const double>(x).first(n), fs_, kHz[static_cast<int>(s.tone)]))
                s.peak = *a;
    }
    // A section-3 end is timed once some audio after it is in: the
    // classifier calls the end within a hop or two, and the envelope and
    // edge fits need the silence that follows.
    if (is_anchor(s.tone) && len >= kAnchorMin && c.last && std::abs(c.last->t3 - s.t0) < 0.05)
        c.pending.push_back(s);
}

void Detector::time_end(int ci, const Segment& s) {
    Chan& c = ch_[ci];
    {
        double t_first = 0;
        const auto x = history(c, s.t1 - 0.5, t_first);
        const double f = kHz[static_cast<int>(s.tone)];
        const double coarse = s.t1 - t_first;
        // The classifier's end is only good to a hop or two: find the
        // envelope's falling half-level crossing nearest it first (as the
        // VALID reader's gap search does), then the edge fit.
        const auto env = audio::narrowband_envelope(x, fs_, f);
        const auto ci0 = static_cast<long long>(coarse * fs_);
        const long long reach = static_cast<long long>(kEdgeSearchMs * 1e-3 * fs_);
        long long best = -1;
        for (long long i = std::max(1LL, ci0 - reach); i < std::min<long long>(static_cast<long long>(env.size()) - 1, ci0 + reach); ++i)
            if (env[i] >= audio::kGapThreshold && env[i + 1] < audio::kGapThreshold &&
                (best < 0 || std::llabs(i - ci0) < std::llabs(best - ci0)))
                best = i;
        const double cross = best < 0 ? coarse : double(best) / fs_;
        const double r = audio::refine_gap_start(x, fs_, cross, f);
        const double fit = audio::fit_gap_start(x, fs_, r, f);
        if (best >= 0 && std::abs(fit - coarse) < kEdgeAgreeS && fit != r)
            edges_.push_back({ci + 1, t_first + fit, t_first + fit - s.t0, s.tone == Tone::Ref1k5 ? 2 : 1});
    }
}

Tone Detector::classify(const Chan& c) const {
    // Samples oldest-first from the ring.
    double sw = 0, sw2 = 0, p = 0;
    double re[kTones] = {}, im[kTones] = {};
    for (int n = 0; n < window_; ++n) {
        const double x = c.ring[(c.pos + n) % window_];
        const double w = win_[n];
        sw += w; sw2 += w * w; p += (w * x) * (w * x);
        for (int k = 0; k < kTones; ++k) { re[k] += cos_[k][n] * x; im[k] += sin_[k][n] * x; }
    }
    p /= sw2;  // window-weighted mean square (= A^2/2 for a sine)
    if (p < kFloorPeak * kFloorPeak / 2) return Tone::None;
    int best = 0;
    double bp = 0;
    for (int k = 0; k < kTones; ++k) {
        const double tp = 2 * (re[k] * re[k] + im[k] * im[k]) / (sw * sw);  // A^2/2
        if (tp > bp) { bp = tp; best = k; }
    }
    return bp >= kPurity * p ? static_cast<Tone>(best) : Tone::Other;
}

void Detector::push(std::span<const double> x, int channels) {
    if (channels <= 0) return;
    const int n = std::min(channels, kMaxChannels);
    channels_ = std::max(channels_, n);
    const std::size_t frames = x.size() / static_cast<std::size_t>(channels);
    for (std::size_t f = 0; f < frames; ++f) {
        const double* s = x.data() + f * static_cast<std::size_t>(channels);
        ++frames_;
        for (int c = 0; c < n; ++c) {
            Chan& ch = ch_[c];
            ch.ring[ch.pos] = s[c];
            ch.pos = (ch.pos + 1) % window_;
            ch.hist[ch.hpos] = s[c];
            ch.hpos = (ch.hpos + 1) % ch.hist.size();
            if (ch.filled < static_cast<std::size_t>(window_)) ++ch.filled;
            if (++ch.since_hop >= hop_ && ch.filled == static_cast<std::size_t>(window_)) {
                ch.since_hop = 0;
                hop(c, double(frames_) / fs_ - 0.5 * kWindowS);  // window centre
            }
        }
    }
}

void Detector::hop(int ci, double t) {
    Chan& c = ch_[ci];
    while (!c.pending.empty() && t - c.pending.front().t1 >= kEndWaitS) {
        time_end(ci, c.pending.front());
        c.pending.erase(c.pending.begin());
    }
    const Tone tone = classify(c);
    if (tone != c.cur) {
        if (c.cur != Tone::None && t - c.cur_t0 >= kMinRun) {
            c.segs.push_back({c.cur, c.cur_t0, t});
            closed(ci, c.segs.back());
        }
        // A flicker inside a run of the same tone: rejoin it (and retract
        // the edge its close produced).
        if (!c.segs.empty() && c.segs.back().tone == tone && t - c.segs.back().t1 < kMinRun) {
            const double t0 = c.segs.back().t0;
            std::erase_if(c.pending, [&](const Segment& p) { return p.t0 == t0; });
            c.cur_t0 = c.segs.back().t0;
            c.segs.pop_back();
        } else {
            c.cur_t0 = t;
            c.t3_done = false;
        }
        c.cur = tone;
        while (!c.segs.empty() && t - c.segs.front().t1 > kHistoryS) c.segs.pop_front();
    }
    if (is_anchor(c.cur) && !c.t3_done && t - c.cur_t0 >= kAnchorMin) {
        c.t3_done = true;
        close_cycle(c, c.cur_t0, c.cur == Tone::Ref1k5 ? 2 : 1);
    }
}

void Detector::close_cycle(Chan& c, double t3, int variant) {
    if (c.prev_t3) {
        const double d = t3 - *c.prev_t3;
        if (d > 8.0 && d < 20.0) c.period = d;
    }
    c.prev_t3 = t3;
    Cycle cy;
    cy.t3 = t3;
    cy.variant = variant;
    // Ident bursts: burst-length runs of an ident tone that start a
    // plausible lead before the section-3 tone.
    std::vector<const Segment*> bursts;
    for (const auto& s : c.segs) {
        const double len = s.t1 - s.t0, lead = t3 - s.t0;
        if (is_ident(s.tone) && len >= kBurstMin && len <= kBurstMax && lead >= kLeadMin && lead <= kLeadMax)
            bursts.push_back(&s);
    }
    if (bursts.empty()) { c.last.reset(); return; }
    cy.bursts = static_cast<int>(bursts.size());
    std::vector<double> levels;
    for (const auto* b : bursts)
        if (b->peak > 0) levels.push_back(20.0 * std::log10(b->peak));
    if (!levels.empty()) cy.level_dbfs = dsp::median(levels);
    const Segment* burst = bursts.back();
    cy.burst = burst->tone;
    cy.lead = t3 - burst->t0;
    if (bursts.size() >= 2) {
        // A downmix. Place the first burst in each slot its tone allows;
        // the rest follow by their spacing (0.8 s per slot). Keep the
        // placements every burst's tone agrees with; if more than one is
        // left (e.g. L + Ls alone), the one whose leads best fit a known
        // section-3 start wins.
        double best_err = 1e300;
        bool tie = false;
        for (int s0 = 0; s0 < 6; ++s0) {
            if (kSlotTone[s0] != bursts[0]->tone) continue;
            bool ok = true;
            std::vector<int> slots;
            for (const auto* b : bursts) {
                const double u = (b->t0 - bursts[0]->t0) / kDefaultSlotS;
                const int k = s0 + static_cast<int>(std::lround(u));
                if (std::abs(u - std::round(u)) > 0.25 || k < 0 || k > 5 || kSlotTone[k] != b->tone ||
                    (!slots.empty() && k <= slots.back())) { ok = false; break; }
                slots.push_back(k);
            }
            if (!ok) continue;
            double err = 1e300;
            for (double t3n : kSec3Nominal) {
                double e = 0;
                for (std::size_t i = 0; i < bursts.size(); ++i) e += std::abs((t3 - bursts[i]->t0) - (t3n - 0.8 * slots[i]));
                err = std::min(err, e);
            }
            if (err < best_err - 0.2) { best_err = err; cy.slots = slots; tie = false; }
            else if (err < best_err + 0.2) tie = true;
        }
        if (tie) cy.slots.clear();
    }
    for (const auto& s : c.segs)
        if (s.tone == Tone::Ref1k && s.t0 >= burst->t1 && s.t1 <= t3 + 0.05 && s.t1 - s.t0 >= kRefRunMin) {
            ++cy.ref_runs;
            cy.ref_longest = std::max(cy.ref_longest, s.t1 - s.t0);
        }
    c.last = cy;
}

std::vector<ChannelResult> Detector::results() const {
    std::vector<ChannelResult> out(channels_);
    const double now = double(frames_) / fs_;
    std::vector<int> live;
    for (int i = 0; i < channels_; ++i) {
        const Chan& c = ch_[i];
        if (!c.last) continue;
        const double horizon = 2 * c.period.value_or(14.0) + 4.0;
        if (now - c.last->t3 > horizon) continue;
        live.push_back(i);
        auto& r = out[i];
        r.period_s = c.period;
        r.variant = c.last->variant;
        r.level_dbfs = c.last->level_dbfs;
        if (c.last->bursts >= 2) {
            r.family = "mix";
            for (int k : c.last->slots) r.roles.push_back(kSlotRole[k]);
            continue;
        }
        switch (c.last->burst) {
            case Tone::Centre: r.family = "centre"; r.role = "C"; break;
            case Tone::Lfe: r.family = "lfe"; r.role = "LFE"; break;
            case Tone::Front:
                r.family = "front";
                // Section 2: L is broken up, R is steady.
                if (c.last->ref_runs >= 3) r.role = "L";
                else if (c.last->ref_runs == 1 && c.last->ref_longest >= 2.5) r.role = "R";
                break;
            case Tone::Surround: r.family = "surround"; break;
            default: break;
        }
    }
    // Sets: channels whose section-3 starts coincide.
    std::vector<std::vector<int>> sets;
    for (int i : live) {
        bool placed = false;
        for (auto& s : sets)
            if (std::abs(ch_[s.front()].last->t3 - ch_[i].last->t3) < kSameSetS &&
                ch_[s.front()].last->variant == ch_[i].last->variant) { s.push_back(i); placed = true; break; }
        if (!placed) sets.push_back({i});
    }
    for (std::size_t k = 0; k < sets.size(); ++k) {
        const auto& s = sets[k];
        for (int i : s) out[i].set = int(k) + 1;
        auto lead = [&](int i) { return ch_[i].last->lead; };
        // Pairs that share a frequency: the earlier burst (larger lead) is the left one.
        auto order_pair = [&](const char* fam, const char* left, const char* right) {
            std::vector<int> m;
            for (int i : s) if (out[i].family == fam) m.push_back(i);
            if (m.size() != 2 || std::abs(lead(m[0]) - lead(m[1])) < 0.3) return;
            const int a = lead(m[0]) > lead(m[1]) ? m[0] : m[1], b = a == m[0] ? m[1] : m[0];
            if (!out[a].role && !out[b].role) { out[a].role = left; out[b].role = right; }
            else if (!out[a].role) out[a].role = *out[b].role == right ? left : std::string();
            else if (!out[b].role) out[b].role = *out[a].role == left ? right : std::string();
            for (int i : m) if (out[i].role && out[i].role->empty()) out[i].role.reset();
        };
        order_pair("front", "L", "R");
        order_pair("surround", "Ls", "Rs");
        // A lone unresolved channel: place it by slot against identified
        // members (burst spacing measured from them when possible).
        std::vector<std::pair<int, int>> known;  // channel, slot
        for (int i : s) if (out[i].role) known.push_back({i, slot_of(*out[i].role)});
        double spacing = kDefaultSlotS;
        std::vector<double> sp;
        for (std::size_t a = 0; a < known.size(); ++a)
            for (std::size_t b = a + 1; b < known.size(); ++b)
                if (known[a].second != known[b].second)
                    sp.push_back((lead(known[a].first) - lead(known[b].first)) / (known[b].second - known[a].second));
        if (!sp.empty()) {
            std::nth_element(sp.begin(), sp.begin() + sp.size() / 2, sp.end());
            if (sp[sp.size() / 2] > 0.2) spacing = sp[sp.size() / 2];
        }
        if (known.empty()) continue;
        const auto [ri, rslot] = known.front();
        for (int i : s) {
            if (out[i].role) continue;
            const double slot = rslot + (lead(ri) - lead(i)) / spacing;
            auto pick = [&](int sl, const char* role) {
                if (std::abs(slot - sl) < 0.35) out[i].role = role;
            };
            if (out[i].family == "front") { pick(0, "L"); pick(1, "R"); }
            if (out[i].family == "surround") { pick(4, "Ls"); pick(5, "Rs"); }
        }
    }
    return out;
}

}  // namespace valid::blits

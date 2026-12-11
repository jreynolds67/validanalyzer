#include "valid/blits.hpp"

#include <algorithm>
#include <cmath>
#include <map>
#include <numbers>

namespace valid::blits {

namespace {

// Frequencies, indexed by Tone. Tech 3304: idents on the notes A and E.
constexpr double kHz[] = {82.5, 660.0, 880.0, 1000.0, 1320.0, 2000.0};
constexpr int kTones = 6;

constexpr double kWindowS = 0.040;      // 25 Hz resolution: 880 vs 1000 Hz well apart
constexpr double kHopS = 0.010;
constexpr double kFloorPeak = 0.0056;   // -45 dBFS peak: quieter is silence
constexpr double kPurity = 0.6;         // share of the window's power in one tone (rejects speech)
constexpr double kMinRun = 0.05;        // shorter runs are edge flicker
constexpr double kBurstMin = 0.3, kBurstMax = 1.0;   // section-1 burst (600 ms nominal)
constexpr double kLeadMin = 2.0, kLeadMax = 12.5;    // burst start -> 2 kHz start
constexpr double kRefRunMin = 0.15;     // section-2 pieces are 300 ms
constexpr double kAnchorMin = 1.2;      // 2 kHz must last this long (3 s Tech 3304, 1.7 s Hitomi)
constexpr double kSameSetS = 0.15;      // section-3 starts this close = one BLITS set
constexpr double kDefaultSlotS = 0.8;   // Tech 3304 burst spacing, used only as a last resort
constexpr double kHistoryS = 30.0;

int slot_of(const std::string& role) {
    static const char* order[] = {"L", "R", "C", "LFE", "Ls", "Rs"};
    for (int i = 0; i < 6; ++i)
        if (role == order[i]) return i;
    return -1;
}

}  // namespace

const char* tone_name(Tone t) {
    switch (t) {
        case Tone::Lfe: return "lfe";
        case Tone::Surround: return "surround";
        case Tone::Front: return "front";
        case Tone::Ref1k: return "1k";
        case Tone::Centre: return "centre";
        case Tone::Ref2k: return "2k";
        case Tone::Other: return "other";
        default: return "none";
    }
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
    }
    // Keep the clock running: results() ages evidence against it.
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
    const Tone tone = classify(c);
    if (tone != c.cur) {
        if (c.cur != Tone::None && t - c.cur_t0 >= kMinRun) c.segs.push_back({c.cur, c.cur_t0, t});
        // A flicker inside a run of the same tone: rejoin it.
        if (!c.segs.empty() && c.segs.back().tone == tone && t - c.segs.back().t1 < kMinRun) {
            c.cur_t0 = c.segs.back().t0;
            c.segs.pop_back();
        } else {
            c.cur_t0 = t;
            c.t3_done = false;
        }
        c.cur = tone;
        while (!c.segs.empty() && t - c.segs.front().t1 > kHistoryS) c.segs.pop_front();
    }
    if (c.cur == Tone::Ref2k && !c.t3_done && t - c.cur_t0 >= kAnchorMin) {
        c.t3_done = true;
        close_cycle(c, c.cur_t0);
    }
}

void Detector::close_cycle(Chan& c, double t3) {
    if (c.prev_t3) {
        const double d = t3 - *c.prev_t3;
        if (d > 8.0 && d < 20.0) c.period = d;
    }
    c.prev_t3 = t3;
    Cycle cy;
    cy.t3 = t3;
    // The ident burst: the latest burst-length run of an ident tone that
    // starts a plausible lead before the 2 kHz section.
    const Segment* burst = nullptr;
    for (const auto& s : c.segs) {
        const bool ident = s.tone == Tone::Lfe || s.tone == Tone::Surround || s.tone == Tone::Front ||
                           s.tone == Tone::Centre;
        const double len = s.t1 - s.t0, lead = t3 - s.t0;
        if (ident && len >= kBurstMin && len <= kBurstMax && lead >= kLeadMin && lead <= kLeadMax) burst = &s;
    }
    if (!burst) { c.last.reset(); return; }
    cy.burst = burst->tone;
    cy.lead = t3 - burst->t0;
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
            if (std::abs(ch_[s.front()].last->t3 - ch_[i].last->t3) < kSameSetS) { s.push_back(i); placed = true; break; }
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

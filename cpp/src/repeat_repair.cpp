#include "valid/repeat_repair.hpp"

#include <algorithm>
#include <cmath>

namespace valid::repair {

bool RepeatRepair::same(std::size_t i, std::size_t c) const {
    return raw_[i * ch_ + c] == raw_[(i - kDistance) * ch_ + c];
}

bool RepeatRepair::differs_clearly(std::size_t from, std::size_t ahead) const {
    for (std::size_t c = 0; c < ch_; ++c) {
        const double* a = raw_.data() + (from + (c >= ahead)) * ch_ + c;
        for (std::size_t k = 0; k < kPacket; ++k)
            if (std::abs(a[k * ch_] - *(a + k * ch_ - kDistance * ch_)) > kClearDifference) return true;
    }
    return false;
}

// Sample i against the past. With n channels ahead, the first n must be equal
// at i - 1 and the rest at i; n = all of them is every channel at i - 1.
void RepeatRepair::scan(std::size_t i) {
    std::size_t lead = 0, tail = 0;
    while (lead < ch_ && same(i, lead)) ++lead;
    if (lead == ch_) tail = ch_;
    else while (same(i, ch_ - 1 - tail)) ++tail;
    if (running_ || lead_ + tail >= ch_) {
        running_ = false;
        // From all alike down: a repeat in silence on some channels fits
        // several numbers, and any of them covers it.
        for (std::size_t n = ch_; n > 0; --n) {
            if (n <= lead_ && ch_ - n <= tail) {
                ++run_[n];
                running_ = true;
                continue;
            }
            if (run_[n] == kPacket && i > kDistance + 3 * kPacket) candidates_.push_back({i - 1 - kPacket, n});
            run_[n] = 0;
        }
    }
    lead_ = lead;
}

// Cubic through the two samples on each side (Hermite, end slopes from them).
void RepeatRepair::redraw(const Repeat& r) {
    constexpr double span = double(kPacket + 1);
    for (std::size_t c = 0; c < ch_; ++c) {
        const std::size_t p = r.start + (c >= r.ahead);
        auto at = [&](std::size_t i) -> double& { return out_[i * ch_ + c]; };
        const double y0 = at(p - 1), y1 = at(p + kPacket);
        const double m0 = (y0 - at(p - 2)) * span, m1 = (at(p + kPacket + 1) - y1) * span;
        for (std::size_t k = 1; k <= kPacket; ++k) {
            const double u = double(k) / span, u2 = u * u, u3 = u2 * u;
            at(p + k - 1) = std::clamp((2 * u3 - 3 * u2 + 1) * y0 + (u3 - 2 * u2 + u) * m0 +
                                           (-2 * u3 + 3 * u2) * y1 + (u3 - u2) * m1,
                                       -1.0, 1.0);
        }
    }
}

void RepeatRepair::push(std::span<const double> in, int channels, double t_s, double sample_rate, const Sink& sink) {
    if (channels <= 0 || !(sample_rate > 0)) return;
    const auto ch = static_cast<std::size_t>(channels);
    if (ch_ && (ch != ch_ || sample_rate != fs_ || std::abs(t_s - next_t_) > 0.5 / sample_rate)) flush(sink);
    ch_ = ch;
    fs_ = sample_rate;
    const std::size_t n = in.size() / ch;
    raw_.insert(raw_.end(), in.begin(), in.begin() + static_cast<std::ptrdiff_t>(n * ch));
    out_.insert(out_.end(), in.begin(), in.begin() + static_cast<std::ptrdiff_t>(n * ch));
    frames_ += n;
    next_t_ = t_s + double(n) / fs_;

    // A run needs a full packet and its past in front of it.
    run_.resize(ch_ + 1);
    for (scanned_ = std::max(scanned_, std::min(frames_, kDistance + kPacket)); scanned_ < frames_; ++scanned_) scan(scanned_);
    std::size_t decided = 0;
    for (; decided < candidates_.size() && candidates_[decided].start + 2 * kPacket + 1 <= frames_; ++decided) {
        const Repeat& r = candidates_[decided];
        if (last_ && r.start < last_ + kPacket) continue;  // the same one, seen with another number ahead
        if (!differs_clearly(r.start - kPacket, r.ahead) || !differs_clearly(r.start + kPacket, r.ahead)) continue;
        redraw(r);
        last_ = r.start;
        ++repaired_;
    }
    candidates_.erase(candidates_.begin(), candidates_.begin() + static_cast<std::ptrdiff_t>(decided));

    if (frames_ > sent_ + kHold) {
        const std::size_t to = frames_ - kHold;
        sink(std::span<const double>(out_.data() + sent_ * ch_, (to - sent_) * ch_), channels,
             next_t_ - double(frames_ - sent_) / fs_);
        sent_ = to;
    }
    // Keep the past the next samples are compared with; trim in large steps.
    constexpr std::size_t keep = kDistance + 4 * kPacket;
    if (frames_ > 8 * keep) {
        const std::size_t cut = std::min(frames_ - keep, sent_ - 2 * kPacket);
        raw_.erase(raw_.begin(), raw_.begin() + static_cast<std::ptrdiff_t>(cut * ch_));
        out_.erase(out_.begin(), out_.begin() + static_cast<std::ptrdiff_t>(cut * ch_));
        frames_ -= cut;
        sent_ -= cut;
        scanned_ -= cut;
        for (auto& r : candidates_) r.start -= cut;
        last_ = last_ > cut ? last_ - cut : 0;
    }
}

void RepeatRepair::flush(const Sink& sink) {
    if (frames_ > sent_)
        sink(std::span<const double>(out_.data() + sent_ * ch_, (frames_ - sent_) * ch_), static_cast<int>(ch_),
             next_t_ - double(frames_ - sent_) / fs_);
    raw_.clear();
    out_.clear();
    candidates_.clear();
    run_.clear();
    running_ = false;
    ch_ = frames_ = sent_ = scanned_ = lead_ = last_ = 0;
}

}  // namespace valid::repair

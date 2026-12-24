#include "valid/repeat_repair.hpp"

#include <algorithm>
#include <cmath>

namespace valid::repair {

bool RepeatRepair::equals_past(std::size_t i) const {
    const double* a = raw_.data() + i * ch_;
    return std::equal(a, a + ch_, a - kDistance * ch_);
}

bool RepeatRepair::differs_clearly(std::size_t from) const {
    const double* a = raw_.data() + from * ch_;
    for (std::size_t k = 0; k < kPacket * ch_; ++k)
        if (std::abs(a[k] - *(a + k - kDistance * ch_)) > kClearDifference) return true;
    return false;
}

// Cubic through the two samples on each side (Hermite, end slopes from them).
void RepeatRepair::redraw(std::size_t p) {
    constexpr double span = double(kPacket + 1);
    for (std::size_t c = 0; c < ch_; ++c) {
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
    for (scanned_ = std::max(scanned_, std::min(frames_, kDistance + kPacket)); scanned_ < frames_; ++scanned_) {
        if (equals_past(scanned_)) {
            ++run_;
            continue;
        }
        if (run_ == kPacket && scanned_ >= kDistance + 3 * kPacket) candidates_.push_back(scanned_ - kPacket);
        run_ = 0;
    }
    std::size_t decided = 0;
    for (; decided < candidates_.size() && candidates_[decided] + 2 * kPacket <= frames_; ++decided) {
        const std::size_t p = candidates_[decided];
        if (!differs_clearly(p - kPacket) || !differs_clearly(p + kPacket)) continue;
        redraw(p);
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
        for (auto& p : candidates_) p -= cut;
    }
}

void RepeatRepair::flush(const Sink& sink) {
    if (frames_ > sent_)
        sink(std::span<const double>(out_.data() + sent_ * ch_, (frames_ - sent_) * ch_), static_cast<int>(ch_),
             next_t_ - double(frames_ - sent_) / fs_);
    raw_.clear();
    out_.clear();
    candidates_.clear();
    ch_ = frames_ = sent_ = scanned_ = run_ = 0;
}

}  // namespace valid::repair

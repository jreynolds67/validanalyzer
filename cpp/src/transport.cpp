#include "valid/transport.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <vector>

namespace valid::transport {

namespace {

// Floor division for a possibly negative numerator, positive denominator.
std::int64_t floor_div(std::int64_t a, std::int64_t b) {
    std::int64_t q = a / b;
    if ((a % b != 0) && (a < 0)) --q;
    return q;
}

// Every product below stays inside int64 for PTP times to the year 2100+:
// n is split as a * num + b so that n * den * 90000 / num is never formed.
constexpr std::int64_t kNsPerTickNum = 100000;  // 1 tick = 1e9/90000 ns = 100000/9 ns

}  // namespace

std::int64_t grid_ticks(std::int64_t n, int fps_num, int fps_den) {
    const std::int64_t a = floor_div(n, fps_num), b = n - a * fps_num;  // 0 <= b < num
    return a * fps_den * kRtpRate + (b * fps_den * kRtpRate) / fps_num;
}

std::uint32_t rtp_at(std::int64_t n, std::int64_t offset_ns, int fps_num, int fps_den) {
    const std::int64_t a = floor_div(n, fps_num), b = n - a * fps_num;
    // ticks = a*den*90000 + floor((b*den*90000 + offset_ns*9*num/1e5) / num)
    const std::int64_t num = std::int64_t(fps_num) * kNsPerTickNum;
    const std::int64_t frac = floor_div(b * fps_den * kRtpRate * kNsPerTickNum + offset_ns * 9 * fps_num, num);
    const std::int64_t ticks = a * fps_den * kRtpRate + frac;
    return std::uint32_t(std::uint64_t(ticks) & 0xffffffffULL);
}

std::int64_t unwrap(std::uint32_t rtp, double approx_tai_s) {
    const double approx = approx_tai_s * double(kRtpRate);
    const double k = std::nearbyint((approx - double(rtp)) / double(kRtpWrap));
    return std::int64_t(rtp) + std::int64_t(k) * kRtpWrap;
}

std::int64_t offset_ticks(std::int64_t ticks, int fps_num, int fps_den) {
    const std::int64_t per = std::int64_t(fps_den) * kRtpRate;  // ticks per frame, times num
    const std::int64_t q = floor_div(ticks, per), r = ticks - q * per;
    const std::int64_t n = q * fps_num + (r * fps_num) / per;  // grid frame at or before
    std::int64_t best = ticks - grid_ticks(n, fps_num, fps_den);
    for (std::int64_t m : {n - 1, n + 1}) {
        const std::int64_t o = ticks - grid_ticks(m, fps_num, fps_den);
        // Nearest, ties to the late side (+).
        if (std::llabs(o) < std::llabs(best) || (std::llabs(o) == std::llabs(best) && o > best)) best = o;
    }
    return best;
}

std::int64_t grid_frame_at(double tai_s, int fps_num, int fps_den) {
    return std::int64_t(std::floor(tai_s * fps_num / fps_den));
}

double host_tai_s() {
    using namespace std::chrono;
    return duration<double>(system_clock::now().time_since_epoch()).count() + kTaiMinusUtc;
}

std::optional<Raster> raster_for(int width, int height, int fps_num, int fps_den) {
    const int nominal = int(std::lround(double(fps_num) / fps_den * (fps_num % 1000 == 0 && fps_den == 1001 ? 1.001 : 1.0)));
    Raster r;
    double clock = 0;  // nominal sample clock, Hz (fractional rates divide by 1.001 alike)
    if (width == 1920 && height == 1080) {
        r.total_lines = 1125;
        clock = nominal >= 50 ? 148.5e6 : 74.25e6;
    } else if (width == 1280 && height == 720) {
        r.total_lines = 750;
        clock = 74.25e6;
    } else {
        return std::nullopt;
    }
    const double spl = clock / (double(r.total_lines) * nominal);
    if (std::fabs(spl - std::round(spl)) > 1e-6) return std::nullopt;
    r.samples_per_line = int(std::lround(spl));
    return r;
}

const char* state_name(State s) {
    switch (s) {
        case State::NoPtp: return "NO_PTP";
        case State::Waiting: return "WAITING";
        case State::Unlocked: return "UNLOCKED";
        case State::Measuring: return "MEASURING";
    }
    return "?";
}

Timer::Timer(int width, int height, int fps_num, int fps_den, std::size_t window)
    : num_(fps_num), den_(fps_den), raster_(raster_for(width, height, fps_num, fps_den)),
      window_(window ? window : 1) {}

void Timer::set_no_ptp(std::string why) { no_ptp_why_ = std::move(why); }

void Timer::set_ptp(std::optional<bool> locked, std::optional<long long> margin_ns) {
    if (locked == false && locked_ != false) offsets_.clear();  // readings across a loss are not one window
    locked_ = locked;
    margin_ns_ = margin_ns;
}

void Timer::on_frame(std::uint32_t rtp, double host_tai) {
    stamped_ = true;
    unstamped_run_ = 0;
    offsets_.push_back(offset_ticks(unwrap(rtp, host_tai), num_, den_));
    while (offsets_.size() > window_) offsets_.pop_front();
}

void Timer::on_unstamped_frame() {
    // A card that stamps frames stamps every one; a run of unstamped frames
    // means stamps have stopped (not an ST 2110 flow any more).
    if (++unstamped_run_ >= 30 && stamped_) {
        stamped_ = false;
        offsets_.clear();
        no_ptp_why_ = "the card stopped giving RTP timestamps";
    } else if (!stamped_ && no_ptp_why_.find("stopped") == std::string::npos) {
        no_ptp_why_ = "the card gives no RTP timestamps, so this cannot be measured";
    }
}

void Timer::reset() { offsets_.clear(); }

Reading Timer::reading() const {
    Reading r;
    r.ptp_locked = locked_;
    r.margin_ns = margin_ns_;
    r.frames = int(offsets_.size());
    if (!stamped_) {
        r.state = State::NoPtp;
        r.why = no_ptp_why_;
        return r;
    }
    if (locked_ == false) {
        r.state = State::Unlocked;
        r.why = "the card's PTP is not locked";
        return r;
    }
    const std::size_t need = std::min<std::size_t>(10, window_);
    if (offsets_.size() < need) {
        r.state = State::Waiting;
        r.why = "collecting frame timestamps";
        return r;
    }
    std::vector<std::int64_t> v(offsets_.begin(), offsets_.end());
    std::sort(v.begin(), v.end());
    const double tick_us = 1e6 / double(kRtpRate);
    const double med = v.size() % 2 ? double(v[v.size() / 2]) : 0.5 * double(v[v.size() / 2 - 1] + v[v.size() / 2]);
    r.state = State::Measuring;
    r.offset_us = med * tick_us;
    r.min_us = double(v.front()) * tick_us;
    r.max_us = double(v.back()) * tick_us;
    if (raster_) {
        const double frame_us = 1e6 * den_ / num_;
        const double line_us = frame_us / raster_->total_lines;
        const double px_us = line_us / raster_->samples_per_line;
        const double mag = std::fabs(r.offset_us);
        long long lines = (long long)std::floor(mag / line_us);
        long long px = std::llround((mag - double(lines) * line_us) / px_us);
        if (px >= raster_->samples_per_line) {
            ++lines;
            px -= raster_->samples_per_line;
        }
        const int sign = r.offset_us < 0 ? -1 : 1;
        r.lines = sign * lines;
        r.pixels = sign * px;
    }
    return r;
}

}  // namespace valid::transport

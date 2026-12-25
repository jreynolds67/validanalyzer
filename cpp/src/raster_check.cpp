#include "valid/raster_check.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace valid::raster {

namespace {
constexpr int kStep = 6;             // 8-bit luma: a row of the column changed
constexpr double kLineMost = 0.06;   // of the height: a flash line is no taller
constexpr double kRows = 4;          // how far the line may lie from half height
constexpr double kFlashS = 1.0;      // one flash; the cycle is 4 s
constexpr double kForgetS = 12.0;    // three cycles without a flash: nothing to judge by
}  // namespace

void Check::reset() { *this = Check{}; }

std::optional<double> Check::line_at(int column) const {
    const auto& then = past_[n_ % kLag];
    const std::size_t from = std::size_t(column) * std::size_t(height_);
    int first = -1, last = -1, count = 0;
    for (int y = 0; y < height_; ++y) {
        if (std::abs(int(now_[from + std::size_t(y)]) - int(then[from + std::size_t(y)])) < kStep) continue;
        if (first < 0) first = y;
        last = y;
        ++count;
    }
    if (count < 2 || last - first > kLineMost * height_) return std::nullopt;
    return 0.5 * (first + last);
}

void Check::saw(const std::string& format, double t_s) {
    const bool again = t_s - last_t_ <= kForgetS && format == last_;
    last_ = format;
    last_t_ = t_s;
    if (format.empty()) other_.clear();
    else if (again) other_ = format;   // twice: not one odd picture
}

void Check::push(const video::Frame& f, double t_s) {
    if (f.width != width_ || f.height != height_ || t_s < last_t_ - 1.0) {
        reset();
        width_ = f.width;
        height_ = f.height;
    }
    const bool hd = width_ == 1920 && height_ == 1080;
    if (!hd && !(width_ == 1280 && height_ == 720)) return;
    if (t_s - last_t_ > kForgetS) other_.clear();

    // The left edge, the right edge of a 1280 wide picture, the right edge.
    const int at[kColumns] = {2, 1276, width_ - 4};
    now_.resize(std::size_t(kColumns) * std::size_t(height_));
    for (int c = 0; c < kColumns; ++c)
        for (int y = 0; y < height_; ++y)
            now_[std::size_t(c) * std::size_t(height_) + std::size_t(y)] = f.data[std::ptrdiff_t(y) * f.stride + at[c]];
    if (n_ >= kLag && t_s - flash_t_ > kFlashS) {
        const auto left = line_at(0), inner = line_at(1), right = line_at(2);
        const auto on = [&](const std::optional<double>& row, double middle) { return row && std::abs(*row - middle) <= kRows; };
        const auto across = [&](double middle) { return on(left, middle) && on(inner, middle) && on(right, middle); };
        std::optional<std::string> format;
        if (across(0.5 * height_)) format = "";
        else if (across(270)) format = "1080i";
        else if (hd && on(left, 360) && on(inner, 360) && !right) format = "720p";
        else if (!hd && across(540)) format = "1080p";
        if (format) {
            flash_t_ = t_s;
            saw(*format, t_s);
        }
    }
    past_[n_ % kLag] = now_;
    ++n_;
}

}  // namespace valid::raster

// Is the picture the format it is captured in?
//
// An ST 2110 card writes each line of a stream where the stream description
// it was given puts it. When the source changes its format and nobody sends
// the card the new description, the card says nothing: 720p arrives in the
// top left corner of the 1080 frame, 1080i as one field in its top half, and
// the rest keeps old pictures (seen on the DeckLink IP HD Optical).
//
// The test signal shows it. Its flash draws a line across the whole picture
// at half height, every cycle. The row it lies on and where it ends say which
// raster was sent. A picture without that line is never judged.
#pragma once

#include "valid/video.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace valid::raster {

class Check {
public:
    void push(const video::Frame& f, double t_s);
    void reset();
    // The format the picture seems to be in ("720p", "1080i", "1080p") when
    // that is not the frame's own; empty: it fits, or there is nothing to
    // judge by.
    const std::string& other() const { return other_; }

private:
    std::optional<double> line_at(int column) const;   // the row, in the present frame
    void saw(const std::string& format, double t_s);

    // Pictures compared are an even number apart: the two fields of
    // an interlaced source differ by themselves.
    static constexpr std::size_t kLag = 8;
    static constexpr int kColumns = 3;
    int width_ = 0, height_ = 0;
    std::vector<std::uint8_t> now_, past_[kLag];   // kColumns columns of height_
    std::size_t n_ = 0;
    std::string other_, last_;     // last_: what the last flash said ("": it fits)
    double last_t_ = -1e300;       // when that was
    double flash_t_ = -1e300;      // start of the flash being looked at
};

}  // namespace valid::raster

#include "valid/gen/qr_beacon.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <string>

#ifndef _WIN32
#include <unistd.h>
#endif

namespace valid::gen {

namespace {

// What generator 2 (a hardware generator, firmware 1.11.1, software 1.13.2) sends; see
// QR Notes part 3. Serial is ours (from the ID), not a real unit's.
qr::Device generator_device(std::uint16_t serial) {
    qr::Device d;
    d.model = qr::kGeneratorModel;
    d.os = {1, 11, 1};
    d.software = {1, 13, 2};
    d.serial = serial;
    d.week = 9;
    d.year = 20;
    return d;
}

std::int64_t floor_div(std::int64_t a, std::int64_t b) { return a / b - ((a % b != 0) && ((a < 0) != (b < 0))); }

}  // namespace

QrBox qr_box(int width, int height) {
    QrBox b;
    const double s = height / 1080.0;
    const int target = static_cast<int>(std::lround(224 * s));
    // As on the first-party picture (Jack, Dec 16): a solid black border
    // about 7 px wide at 1080p, then one module of white, then the code.
    b.quiet = 1;
    const int modules = 33 + 2 * b.quiet;   // version 4
    b.outline = std::max(2, static_cast<int>(std::lround(7 * s)));
    b.module = std::max(2, static_cast<int>(std::lround(double(target - 2 * b.outline) / modules)));
    b.size = b.module * modules + 2 * b.outline;
    b.x0 = static_cast<int>(std::lround(10 * width / 1920.0)) & ~1;   // even, for 4:2:2 chroma
    b.y0 = static_cast<int>(std::lround(268 * s)) & ~1;
    return b;
}

std::array<std::uint8_t, 6> qr_host_device_id() {
    std::string host;
#ifdef _WIN32
    if (const char* c = std::getenv("COMPUTERNAME")) host = c;
#else
    char buf[256] = {};
    if (gethostname(buf, sizeof buf - 1) == 0) host = buf;
#endif
    std::uint64_t h = 1469598103934665603ull;   // FNV-1a
    for (const unsigned char c : "valid-qr-beacon:" + host) {
        h ^= c;
        h *= 1099511628211ull;
    }
    std::array<std::uint8_t, 6> id{};
    for (int i = 0; i < 6; ++i) id[static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(h >> (8 * i));
    id[0] = 0x02;   // locally administered, unicast: never a real vendor address
    return id;
}

std::array<std::uint8_t, 2> qr_clock_status(const utc::Quality& q) {
    if (q.kind == utc::Quality::Kind::None) return {0x00, 0x80};
    std::uint8_t e = 0x00;   // no estimate
    if (q.error_s && *q.error_s > 0) {
        const double l = std::round(std::log2(*q.error_s));
        e = static_cast<std::uint8_t>(static_cast<std::int8_t>(std::clamp(l, -127.0, -1.0)));
    }
    return {e, static_cast<std::uint8_t>(q.kind == utc::Quality::Kind::Ptp ? 0x01 : 0x03)};
}

QrBeacon::QrBeacon(const VideoFormat& fmt, std::int64_t first_epoch_frame, std::array<std::uint8_t, 6> device_id)
    : fmt_(fmt), e0_(first_epoch_frame), half_(std::llround(0.5 * fmt.fps())), id_(device_id),
      box_(qr_box(fmt.width, fmt.height)) {}

std::int64_t QrBeacon::frame_ns(std::int64_t k) const {
    return static_cast<std::int64_t>(std::llround(static_cast<long double>(k) * 1e9L * fmt_.fps_den / fmt_.fps_num));
}

std::int64_t QrBeacon::event_utc(std::int64_t n, std::int64_t utc_frame0_ns) const {
    return utc_frame0_ns + frame_ns(e0_ + n * fmt_.frames_per_cycle);
}

void QrBeacon::place(std::int64_t k, std::int64_t& n, int& slot) const {
    const std::int64_t P = fmt_.frames_per_cycle;
    const std::int64_t r = k - (e0_ - half_);
    n = floor_div(r, P);
    slot = static_cast<int>(std::min<std::int64_t>(3, (r - n * P) / (P / 4)));
}

qr::Message QrBeacon::message(std::int64_t k, std::int64_t utc_frame0_ns, std::array<std::uint8_t, 2> status) const {
    std::int64_t n;
    int slot;
    place(k, n, slot);
    return message_for(n, slot, event_utc(n, utc_frame0_ns), status);
}

qr::Message QrBeacon::message_for(std::int64_t n, int slot, std::int64_t t_ns, std::array<std::uint8_t, 2> status) const {
    qr::Message m;
    m.magic = "MB";
    m.device_id = id_;
    const qr::Time t{static_cast<std::uint64_t>(t_ns), status};
    const qr::Field f05{qr::field::kScreen, {0x09, 0x10, 0x06, 0x23, 0x14}};
    switch (slot) {
        case 0:
            m.fields = {f05, qr::time_field(qr::field::kNextTime, t)};
            break;
        case 1:
            m.fields = {f05, qr::time_field(qr::field::kTime, t),
                        {qr::field::kCounter, {static_cast<std::uint8_t>(((n % 256) + 256) % 256)}}};
            break;
        default:
            m.fields = {qr::device_field(generator_device(static_cast<std::uint16_t>(id_[4] | (id_[5] << 8)))),
                        {qr::field::kCal, {0, 0, 0, 0, 0, 0xff, 0}},
                        {qr::field::kModel, {0xe1, 0, 0, 0, 0}},
                        {qr::field::kNetwork, {0x01}}};
    }
    return m;
}

const qr::Symbol& QrBeacon::symbol(std::int64_t k, std::int64_t utc_frame0_ns, std::array<std::uint8_t, 2> status) {
    Key key;
    place(k, key.n, key.slot);
    const std::int64_t t = event_utc(key.n, utc_frame0_ns);
    if (held_ && key.n == key_.n && std::llabs(t - key_.t) <= kRelatchNs) {
        key.t = key_.t;            // this event's T and status, as first taken
        key.status = key_.status;
    } else {
        key.t = t;
        key.status = status;
    }
    if (!held_ || !(key == key_) || sym_.size == 0) {
        const auto seed = static_cast<std::uint8_t>((key.n * 131 + key.slot * 71 + 0x5a) & 0xff);
        sym_ = qr::encode(qr::build(message_for(key.n, key.slot, key.t, key.status), seed, 0), 4);
        key_ = key;
        held_ = true;
    }
    return sym_;
}

void QrBeacon::draw(Frame& f, const qr::Symbol& s) const {
    const auto& b = box_;
    if (b.x0 + b.size > f.width || b.y0 + b.size > f.height) return;
    for (int y = 0; y < b.size; ++y)
        for (int x = 0; x < b.size; ++x) {
            const int ix = x - b.outline, iy = y - b.outline;
            bool dark = true;   // the outline
            if (ix >= 0 && iy >= 0 && ix < b.size - 2 * b.outline && iy < b.size - 2 * b.outline) {
                const int mx = ix / b.module - b.quiet, my = iy / b.module - b.quiet;
                dark = mx >= 0 && my >= 0 && mx < s.size && my < s.size && s.at(mx, my);
            }
            f.Y(b.x0 + x, b.y0 + y) = dark ? 64 : 940;
        }
    for (int y = 0; y < b.size; ++y)
        for (int cx = b.x0 / 2; cx < (b.x0 + b.size + 1) / 2; ++cx) {
            f.Cb(cx, b.y0 + y) = 512;
            f.Cr(cx, b.y0 + y) = 512;
        }
}

void QrBeacon::draw_luma8(std::uint8_t* luma, int stride, const qr::Symbol& s) const {
    const auto& b = box_;
    if (b.x0 + b.size > fmt_.width || b.y0 + b.size > fmt_.height) return;
    for (int y = 0; y < b.size; ++y) {
        std::uint8_t* row = luma + static_cast<std::size_t>(b.y0 + y) * stride + b.x0;
        for (int x = 0; x < b.size; ++x) {
            const int ix = x - b.outline, iy = y - b.outline;
            bool dark = true;
            if (ix >= 0 && iy >= 0 && ix < b.size - 2 * b.outline && iy < b.size - 2 * b.outline) {
                const int mx = ix / b.module - b.quiet, my = iy / b.module - b.quiet;
                dark = mx >= 0 && my >= 0 && mx < s.size && my < s.size && s.at(mx, my);
            }
            row[x] = dark ? 0 : 255;
        }
    }
}

void QrBeacon::draw_chroma420_neutral(std::uint8_t* cb, std::uint8_t* cr, int cstride) const {
    const auto& b = box_;
    for (int y = b.y0 / 2; y < (b.y0 + b.size + 1) / 2; ++y) {
        std::fill_n(cb + static_cast<std::size_t>(y) * cstride + b.x0 / 2, (b.size + 1) / 2, std::uint8_t(128));
        std::fill_n(cr + static_cast<std::size_t>(y) * cstride + b.x0 / 2, (b.size + 1) / 2, std::uint8_t(128));
    }
}

}  // namespace valid::gen

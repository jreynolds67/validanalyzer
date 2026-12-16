#include "valid/qr.hpp"

#include "qrcodegen/qrcodegen.hpp"
#include "quirc/quirc.h"

#include <algorithm>
#include <cstdio>
#include <stdexcept>

namespace valid::qr {

namespace {

constexpr std::uint16_t kInit = 0x092E;
constexpr std::uint16_t kMask = 0xAB23;
constexpr std::size_t kPlainFields = 9;   // header 3 + device ID 6

inline std::uint16_t step(std::uint16_t state, std::uint8_t plain) {
    state = static_cast<std::uint16_t>((state >> 1) ^ ((state & 1) ? kMask : 0));
    return static_cast<std::uint16_t>(state ^ plain);
}

}  // namespace

Bytes descramble(std::span<const std::uint8_t> raw) {
    Bytes plain;
    if (raw.size() < 3) return plain;
    plain.reserve(raw.size() - 3);
    std::uint16_t state = kInit ^ raw[2];
    for (std::size_t i = 3; i < raw.size(); ++i) {
        const auto v = static_cast<std::uint8_t>(raw[i] ^ (state & 0xFF));
        plain.push_back(v);
        state = step(state, v);
    }
    return plain;
}

Bytes scramble(std::span<const std::uint8_t> plain, std::uint8_t seed, std::string_view magic) {
    Bytes raw(magic.begin(), magic.end());
    raw.push_back(seed);
    std::uint16_t state = kInit ^ seed;
    for (const auto v : plain) {
        raw.push_back(static_cast<std::uint8_t>(v ^ (state & 0xFF)));
        state = step(state, v);
    }
    return raw;
}

const Field* Message::find(std::uint8_t type) const {
    for (const auto& f : fields)
        if (f.type == type) return &f;
    return nullptr;
}

bool Message::is_tilt_warning() const {
    return std::all_of(device_id.begin(), device_id.end(), [](auto b) { return b == 0xff; });
}

std::optional<Message> parse(std::span<const std::uint8_t> raw) {
    if (raw.size() < 3 + kPlainFields) return std::nullopt;
    Message m;
    if (raw[0] == 'G' && raw[1] == 'L') m.magic = "GL";
    else if (raw[0] == 'M' && raw[1] == 'B') m.magic = "MB";
    else return std::nullopt;
    const Bytes plain = descramble(raw);
    std::copy_n(plain.begin(), 3, m.header.begin());
    std::copy_n(plain.begin() + 3, 6, m.device_id.begin());
    std::size_t i = kPlainFields;
    while (i + 1 < plain.size() && plain[i]) {
        const std::size_t len = plain[i + 1];
        if (len < 2 || i + len > plain.size()) return std::nullopt;
        m.fields.push_back({plain[i], Bytes(plain.begin() + i + 2, plain.begin() + i + len)});
        i += len;
    }
    for (; i < plain.size(); ++i)
        if (plain[i]) return std::nullopt;
    return m;
}

Bytes build(const Message& m, std::uint8_t seed, std::size_t pad_to) {
    if (m.magic.size() != 2) throw std::invalid_argument("qr::build: magic must be 2 bytes");
    Bytes plain(m.header.begin(), m.header.end());
    plain.insert(plain.end(), m.device_id.begin(), m.device_id.end());
    for (const auto& f : m.fields) {
        if (f.type == 0 || f.data.size() > 253) throw std::invalid_argument("qr::build: bad field");
        plain.push_back(f.type);
        plain.push_back(static_cast<std::uint8_t>(f.data.size() + 2));
        plain.insert(plain.end(), f.data.begin(), f.data.end());
    }
    if (pad_to == 0) {
        plain.push_back(0);
    } else {
        if (pad_to < plain.size() + 3) throw std::invalid_argument("qr::build: fields exceed pad_to");
        plain.resize(pad_to - 3, 0);
    }
    return scramble(plain, seed, m.magic);
}

std::optional<Time> time_of(const Field& f) {
    if ((f.type != field::kTime && f.type != field::kNextTime) || f.data.size() < 10) return std::nullopt;
    Time t;
    for (int b = 7; b >= 0; --b) t.ns = (t.ns << 8) | f.data[static_cast<std::size_t>(b)];
    t.status = {f.data[8], f.data[9]};
    return t;
}

Field time_field(std::uint8_t type, const Time& t) {
    Field f{type, Bytes(10)};
    for (int b = 0; b < 8; ++b) f.data[static_cast<std::size_t>(b)] = static_cast<std::uint8_t>(t.ns >> (8 * b));
    f.data[8] = t.status[0];
    f.data[9] = t.status[1];
    return f;
}

std::optional<Device> device_of(const Field& f) {
    if (f.type != field::kDevice || f.data.size() < 21) return std::nullopt;
    Device d;
    for (std::size_t i = 0; i < 12 && f.data[i]; ++i) d.model.push_back(static_cast<char>(f.data[i]));
    d.os = {f.data[12], f.data[13], f.data[14]};
    d.software = {static_cast<std::uint8_t>(f.data[15] >> 4), static_cast<std::uint8_t>(f.data[15] & 0x0f), f.data[16]};
    d.serial = static_cast<std::uint16_t>(f.data[17] | (f.data[18] << 8));
    d.week = f.data[19];
    d.year = f.data[20];
    return d;
}

Field device_field(const Device& d) {
    Field f{field::kDevice, Bytes(21, 0)};
    for (std::size_t i = 0; i < 12 && i < d.model.size(); ++i) f.data[i] = static_cast<std::uint8_t>(d.model[i]);
    f.data[12] = d.os[0];
    f.data[13] = d.os[1];
    f.data[14] = d.os[2];
    f.data[15] = static_cast<std::uint8_t>((d.software[0] << 4) | (d.software[1] & 0x0f));
    f.data[16] = d.software[2];
    f.data[17] = static_cast<std::uint8_t>(d.serial & 0xff);
    f.data[18] = static_cast<std::uint8_t>(d.serial >> 8);
    f.data[19] = d.week;
    f.data[20] = d.year;
    return f;
}

std::string Device::os_string() const {
    return std::to_string(os[0]) + "." + std::to_string(os[1]) + "." + std::to_string(os[2]);
}

std::string Device::software_string() const {
    return std::to_string(software[0]) + "." + std::to_string(software[1]) + "." + std::to_string(software[2]);
}

std::optional<std::uint32_t> field04_number(const Field& f) {
    if (f.type != field::kCal || f.data.size() < 5) return std::nullopt;
    return static_cast<std::uint32_t>(f.data[1] | (f.data[2] << 8) | (f.data[3] << 16)) |
           (static_cast<std::uint32_t>(f.data[4]) << 24);
}

std::string hex(std::span<const std::uint8_t> b, const char* sep) {
    std::string s;
    char buf[4];
    for (std::size_t i = 0; i < b.size(); ++i) {
        if (i && sep) s += sep;
        std::snprintf(buf, sizeof buf, "%02x", b[i]);
        s += buf;
    }
    return s;
}

Symbol encode(std::span<const std::uint8_t> payload, int min_version) {
    using qrcodegen::QrCode;
    using qrcodegen::QrSegment;
    const std::vector<std::uint8_t> data(payload.begin(), payload.end());
    const auto code = QrCode::encodeSegments({QrSegment::makeBytes(data)}, QrCode::Ecc::MEDIUM, min_version, 40, -1, false);
    Symbol s;
    s.size = code.getSize();
    s.version = code.getVersion();
    s.dark.resize(static_cast<std::size_t>(s.size) * s.size);
    for (int y = 0; y < s.size; ++y)
        for (int x = 0; x < s.size; ++x) s.dark[static_cast<std::size_t>(y) * s.size + x] = code.getModule(x, y);
    return s;
}

double Found::cx() const { return (corners[0][0] + corners[1][0] + corners[2][0] + corners[3][0]) / 4.0; }
double Found::cy() const { return (corners[0][1] + corners[1][1] + corners[2][1] + corners[3][1]) / 4.0; }

Finder::Finder() : q_(quirc_new()) {
    if (!q_) throw std::bad_alloc();
}

Finder::~Finder() { quirc_destroy(q_); }

std::vector<Found> Finder::find(const std::uint8_t* luma, int w, int h, int stride) {
    std::vector<Found> out;
    if (!luma || w <= 0 || h <= 0) return out;
    if (w != w_ || h != h_) {
        if (quirc_resize(q_, w, h) < 0) throw std::bad_alloc();
        w_ = w;
        h_ = h;
    }
    std::uint8_t* buf = quirc_begin(q_, nullptr, nullptr);
    for (int y = 0; y < h; ++y)
        std::copy_n(luma + static_cast<std::size_t>(y) * stride, w, buf + static_cast<std::size_t>(y) * w);
    quirc_end(q_);
    const int n = quirc_count(q_);
    for (int i = 0; i < n; ++i) {
        quirc_code code;
        quirc_data data;
        quirc_extract(q_, i, &code);
        if (quirc_decode(&code, &data) != QUIRC_SUCCESS) {
            quirc_flip(&code);   // a mirrored picture
            if (quirc_decode(&code, &data) != QUIRC_SUCCESS) continue;
        }
        Found f;
        f.payload.assign(data.payload, data.payload + data.payload_len);
        f.version = data.version;
        for (int c = 0; c < 4; ++c) f.corners[static_cast<std::size_t>(c)] = {code.corners[c].x, code.corners[c].y};
        out.push_back(std::move(f));
    }
    return out;
}

}  // namespace valid::qr

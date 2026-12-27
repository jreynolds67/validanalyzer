// Phone app and generator QR codes (QR Notes.md, parts 2 and 3).
//
// The phone lip-sync app ("GL") and the hardware generator
// ("MB") show a QR code in byte mode, error correction M. Its payload is
//
//   raw 0-1   magic, "GL" or "MB"
//   raw 2     a random seed
//   raw 3..   scrambled plain bytes:
//               plain 0-2  header, 01 00 0c on every source seen
//               plain 3-8  device ID (random per install on iOS, the unit's
//                          network address on generators, all ff in the
//                          tilt warning)
//               plain 9..  fields: type, length (counting both), data;
//                          then zero padding (the phone app pads to 62 raw bytes,
//                          generators end with one 00)
//
// The scrambler is a 16-bit Galois shift register (mask 0xAB23) seeded with
// 0x092E ^ seed, whose output's low byte is XORed into each byte, with each
// plain byte fed back into the state. There is no checksum: the field
// lengths and zero padding account for every byte, and parse() checks them
// strictly, which practically no misread code survives.
//
// This file is the format only. Finding codes in a picture is find(), and
// drawing one is encode(); neither knows what the payload means.
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

struct quirc;  // cpp/third_party/quirc

namespace valid::qr {

using Bytes = std::vector<std::uint8_t>;

// ---- scrambler -----------------------------------------------------------

// raw: the whole payload. Returns the plain bytes, from raw byte 3 on.
Bytes descramble(std::span<const std::uint8_t> raw);
// The inverse: plain bytes to a whole payload, magic + seed + scrambled.
Bytes scramble(std::span<const std::uint8_t> plain, std::uint8_t seed, std::string_view magic);

// ---- message -------------------------------------------------------------

namespace field {
inline constexpr std::uint8_t kTime = 0x02;      // u64 LE ns since 1970 UTC + 2 status bytes
inline constexpr std::uint8_t kDevice = 0x03;    // model, OS, software, serial, release week
inline constexpr std::uint8_t kCal = 0x04;       // unknown; per model
inline constexpr std::uint8_t kScreen = 0x05;    // Phone app: describes the screen (likely)
inline constexpr std::uint8_t kApp = 0x06;       // Phone app only: 23, 1100, 23, 1200
inline constexpr std::uint8_t kNextTime = 0x07;  // generators: the next 02's time, ~1 s early
inline constexpr std::uint8_t kAddress = 0x08;   // generator 1: 01 + IPv6 interface ID
inline constexpr std::uint8_t kModel = 0x09;     // unknown; per model
inline constexpr std::uint8_t kNetwork = 0x0a;   // 01 wired, 02 Wi-Fi, 80 offline
inline constexpr std::uint8_t kCounter = 0x0b;   // generators: +1 each cycle
inline constexpr std::uint8_t kGen0c = 0x0c;     // generator 2: 16 23, unknown
}  // namespace field

struct Field {
    std::uint8_t type = 0;
    Bytes data;
    bool operator==(const Field&) const = default;
};

struct Message {
    std::string magic = "GL";                       // "GL" or "MB"
    std::array<std::uint8_t, 3> header{0x01, 0x00, 0x0c};
    std::array<std::uint8_t, 6> device_id{};
    std::vector<Field> fields;                      // in payload order

    const Field* find(std::uint8_t type) const;
    bool is_phone() const { return magic == "GL"; }
    // The phone app shows this, with only field 04, when the device tilts too far.
    bool is_tilt_warning() const;
    bool operator==(const Message&) const = default;
};

// Parses a whole payload. nullopt unless the magic is GL or MB, every field
// length fits, and everything after the last field is zero.
std::optional<Message> parse(std::span<const std::uint8_t> raw);

// Builds a payload. pad_to: total raw length to zero-pad to (62 for the phone app);
// 0 = end with a single 00 after the last field, as generators do.
Bytes build(const Message& m, std::uint8_t seed, std::size_t pad_to = 0);

// ---- decoded fields ------------------------------------------------------

// Field 02 or 07.
struct Time {
    std::uint64_t ns = 0;            // since 1970 UTC; 0 = no time yet
    std::array<std::uint8_t, 2> status{};
    // Phone app: xx 03 = synced to a time server, 7f 80 = no working server
    // (the device's own clock, not usable for latency). Generators send
    // 00 01 and 00 80 with correct times; their meaning is unknown.
    bool phone_synced() const { return ns != 0 && status[1] == 0x03; }
};
std::optional<Time> time_of(const Field& f);
Field time_field(std::uint8_t type, const Time& t);

// The model text hardware generators send in field 03, byte for byte (test_qr
// checks it against a captured code). Our beacon sends the same, since a
// receiver may go by it: do not change it.
inline constexpr char kGeneratorModel[] = {0x4d, 0x61, 0x74, 0x63, 0x68, 0x42, 0x6f, 0x78, 0};

// Field 03 (21 bytes).
struct Device {
    std::string model;                        // "iPhone17,1", or the generator's
    std::array<std::uint8_t, 3> os{};         // 27.2.1 -> {27, 2, 1}
    std::array<std::uint8_t, 3> software{};   // 0x12, 0x10 -> {1, 2, 16}
    std::uint16_t serial = 0xffff;            // generators; the phone app sends ffff
    std::uint8_t week = 0, year = 0;          // model release (year - 2000)

    std::string os_string() const;            // "27.2.1"
    std::string software_string() const;      // "1.2.16"
};
std::optional<Device> device_of(const Field& f);
Field device_field(const Device& d);

// Field 04's u32 (the phone app: 02, u32 LE, 07 00), e.g. 30827 on an iPhone 16 Pro.
std::optional<std::uint32_t> field04_number(const Field& f);

std::string hex(std::span<const std::uint8_t> b, const char* sep = "");

// ---- pictures --------------------------------------------------------------

// A QR symbol: size x size modules, true = dark.
struct Symbol {
    int size = 0;
    int version = 0;
    std::vector<bool> dark;
    bool at(int x, int y) const { return dark[static_cast<std::size_t>(y) * size + x]; }
};

// Byte mode, error correction M exactly (no boost), as the phone app uses; the
// smallest version that fits from min_version (a 62-byte phone payload is
// version 4).
// min_version: at least this version (a fixed-size box on screen).
Symbol encode(std::span<const std::uint8_t> payload, int min_version = 1);

// A code found in a picture.
struct Found {
    Bytes payload;                    // byte-mode data
    std::array<std::array<int, 2>, 4> corners{};   // x, y in the picture
    int version = 0;
    double cx() const;                // centre of the corners
    double cy() const;
};

// Finds and decodes every QR code in an 8-bit luma picture (stride in
// bytes). Codes that fail error correction are left out. Not thread-safe
// per Finder; one per reader.
class Finder {
public:
    Finder();
    ~Finder();
    Finder(const Finder&) = delete;
    Finder& operator=(const Finder&) = delete;
    std::vector<Found> find(const std::uint8_t* luma, int w, int h, int stride);

private:
    ::quirc* q_ = nullptr;
    int w_ = 0, h_ = 0;
};

}  // namespace valid::qr

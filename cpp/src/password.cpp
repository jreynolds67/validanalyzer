#include "valid/password.hpp"

#include "valid/json.hpp"

#include <exception>
#include <random>
#include <vector>

namespace valid::password {

namespace {

constexpr const char* kScheme = "pbkdf2-sha256";
// The web server hashes on its own thread between clients, so this stays at
// a few milliseconds. Wrong attempts are not limited, on purpose.
constexpr int kIterations = 20000;
constexpr int kMaxIterations = 1000000;

constexpr std::uint32_t kK[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

std::uint32_t rotr(std::uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

std::string bytes_of(const std::array<std::uint8_t, 32>& d) { return {d.begin(), d.end()}; }

std::string hex(const std::uint8_t* p, std::size_t n) {
    static const char* const digits = "0123456789abcdef";
    std::string s;
    for (std::size_t i = 0; i < n; ++i) {
        s += digits[p[i] >> 4];
        s += digits[p[i] & 15];
    }
    return s;
}

std::array<std::uint8_t, 32> hmac(const std::string& key, const std::string& msg) {
    std::string k = key.size() > 64 ? bytes_of(sha256(key)) : key;
    k.resize(64, '\0');
    std::string inner = k, outer = k;
    for (auto& c : inner) c = static_cast<char>(c ^ 0x36);
    for (auto& c : outer) c = static_cast<char>(c ^ 0x5c);
    return sha256(outer + bytes_of(sha256(inner + msg)));
}

}  // namespace

std::array<std::uint8_t, 32> sha256(const std::string& data) {
    std::uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    std::vector<std::uint8_t> m(data.begin(), data.end());
    const std::uint64_t bits = static_cast<std::uint64_t>(data.size()) * 8;
    m.push_back(0x80);
    while (m.size() % 64 != 56) m.push_back(0);
    for (int i = 7; i >= 0; --i) m.push_back(static_cast<std::uint8_t>(bits >> (8 * i)));
    for (std::size_t off = 0; off < m.size(); off += 64) {
        std::uint32_t w[64];
        for (std::size_t i = 0; i < 16; ++i) {
            const std::uint8_t* p = m.data() + off + 4 * i;
            w[i] = std::uint32_t{p[0]} << 24 | std::uint32_t{p[1]} << 16 | std::uint32_t{p[2]} << 8 | p[3];
        }
        for (int i = 16; i < 64; ++i) {
            const std::uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const std::uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        std::uint32_t v[8];
        for (int i = 0; i < 8; ++i) v[i] = h[i];
        for (int i = 0; i < 64; ++i) {
            const std::uint32_t s1 = rotr(v[4], 6) ^ rotr(v[4], 11) ^ rotr(v[4], 25);
            const std::uint32_t t1 = v[7] + s1 + ((v[4] & v[5]) ^ (~v[4] & v[6])) + kK[i] + w[i];
            const std::uint32_t s0 = rotr(v[0], 2) ^ rotr(v[0], 13) ^ rotr(v[0], 22);
            const std::uint32_t t2 = s0 + ((v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]));
            for (int k = 7; k > 0; --k) v[k] = v[k - 1];
            v[4] += t1;
            v[0] = t1 + t2;
        }
        for (int i = 0; i < 8; ++i) h[i] += v[i];
    }
    std::array<std::uint8_t, 32> out{};
    for (std::size_t i = 0; i < 32; ++i) out[i] = static_cast<std::uint8_t>(h[i / 4] >> (24 - 8 * (i % 4)));
    return out;
}

std::string pbkdf2_hex(const std::string& password, const std::string& salt, int iterations) {
    // One 32-byte block is all that is needed, so the block index is 1.
    auto u = hmac(password, salt + std::string("\0\0\0\1", 4));
    auto t = u;
    for (int i = 1; i < iterations; ++i) {
        u = hmac(password, bytes_of(u));
        for (std::size_t k = 0; k < t.size(); ++k) t[k] = static_cast<std::uint8_t>(t[k] ^ u[k]);
    }
    return hex(t.data(), t.size());
}

std::string random_hex(int bytes) {
    std::random_device rd;
    std::string s;
    for (int i = 0; i < bytes; ++i) {
        const auto b = static_cast<std::uint8_t>(rd() & 0xff);
        s += hex(&b, 1);
    }
    return s;
}

bool same(const std::string& a, const std::string& b) {
    unsigned d = a.size() == b.size() ? 0u : 1u;
    for (std::size_t i = 0; i < b.size(); ++i)
        d |= static_cast<unsigned>(static_cast<unsigned char>(i < a.size() ? a[i] : 0) ^ static_cast<unsigned char>(b[i]));
    return d == 0;
}

std::string make_record(const std::string& password) {
    const std::string salt = random_hex(16);
    return json::Object()
        .add("scheme", kScheme)
        .add("iterations", kIterations)
        .add("salt", salt)
        .add("hash", pbkdf2_hex(password, salt, kIterations))
        .str();
}

std::string record_from(const json::Value& v) {
    if (!v.is_object() || v.string("scheme").value_or("") != kScheme) return {};
    const double n = v.number("iterations").value_or(0);
    const std::string salt = v.string("salt").value_or(""), hash = v.string("hash").value_or("");
    if (!(n >= 1 && n <= kMaxIterations) || salt.empty() || hash.size() != 64) return {};
    return json::Object().add("scheme", kScheme).add("iterations", static_cast<int>(n)).add("salt", salt).add("hash", hash).str();
}

bool verify(const std::string& record, const std::string& password) {
    try {
        const auto v = json::parse(record);
        if (record_from(v).empty()) return false;
        return same(pbkdf2_hex(password, *v.string("salt"), static_cast<int>(*v.number("iterations"))), *v.string("hash"));
    } catch (const std::exception&) {
        return false;
    }
}

std::string normalize_answer(const std::string& answer) {
    std::string out;
    bool gap = false;
    for (std::size_t i = 0; i < answer.size(); ++i) {
        const auto c = static_cast<unsigned char>(answer[i]);
        if (c == ' ' || (c >= '\t' && c <= '\r')) { gap = !out.empty(); continue; }
        if (gap) { out += ' '; gap = false; }
        // UTF-8 letters U+00C0..U+00DE (accented capitals) have their small
        // form 0x20 further on, all but the multiplication sign.
        const bool accented = i > 0 && static_cast<unsigned char>(answer[i - 1]) == 0xC3 && c >= 0x80 && c <= 0x9E && c != 0x97;
        out += static_cast<char>((c >= 'A' && c <= 'Z') || accented ? c + 0x20 : c);
    }
    return out;
}

}  // namespace valid::password

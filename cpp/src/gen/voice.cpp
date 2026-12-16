#include "valid/gen/voice.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <map>
#include <numbers>
#include <stdexcept>

namespace valid::gen {

namespace assets {
// Generated from cpp/assets/voice/words.bin (cmake/embed_bin.cmake).
extern const unsigned char kVoiceWords[];
extern const std::size_t kVoiceWordsSize;
}  // namespace assets

namespace {

constexpr double kWordGapS = 0.06;  // between words of one ident

struct Library {
    int rate = 0;
    std::map<std::string, std::vector<float>> clips;  // at `rate`, -1 dBFS peak overall
    std::vector<std::string> keys;
};

uint32_t rd32(const unsigned char* p) {
    return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}

std::vector<float> ima_decode(const unsigned char* p, std::size_t bytes, std::size_t n) {
    static const int steps[89] = {
        7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60,
        66, 73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371,
        408, 449, 494, 544, 598, 658, 724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707,
        1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132,
        7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623,
        27086, 29794, 32767};
    static const int adj[8] = {-1, -1, -1, -1, 2, 4, 6, 8};
    std::vector<float> out(n);
    int pred = 0, idx = 0;
    for (std::size_t i = 0; i < n && i / 2 < bytes; ++i) {
        const int code = (i & 1) ? p[i / 2] >> 4 : p[i / 2] & 15;
        const int step = steps[idx];
        int diff = step >> 3;
        if (code & 4) diff += step;
        if (code & 2) diff += step >> 1;
        if (code & 1) diff += step >> 2;
        pred = (code & 8) ? pred - diff : pred + diff;
        pred = std::clamp(pred, -32768, 32767);
        idx = std::clamp(idx + adj[code & 7], 0, 88);
        out[i] = float(pred) / 32768.0f;
    }
    return out;
}

const Library& library() {
    static const Library lib = [] {
        Library l;
        const unsigned char* p = assets::kVoiceWords;
        const unsigned char* end = p + assets::kVoiceWordsSize;
        if (assets::kVoiceWordsSize < 12 || std::memcmp(p, "VWD1", 4) != 0)
            throw std::runtime_error("voice clips are missing or damaged");
        l.rate = int(rd32(p + 4));
        const uint32_t count = rd32(p + 8);
        p += 12;
        for (uint32_t i = 0; i < count; ++i) {
            if (p >= end) throw std::runtime_error("voice clips are truncated");
            const std::size_t klen = *p++;
            if (p + klen + 8 > end) throw std::runtime_error("voice clips are truncated");
            std::string key(reinterpret_cast<const char*>(p), klen);
            p += klen;
            const uint32_t n = rd32(p), bytes = rd32(p + 4);
            p += 8;
            if (p + bytes > end) throw std::runtime_error("voice clips are truncated");
            l.clips[key] = ima_decode(p, bytes, n);
            l.keys.push_back(key);
            p += bytes;
        }
        std::sort(l.keys.begin(), l.keys.end());
        return l;
    }();
    return lib;
}

// Kaiser-windowed sinc resampler, run once per ident.
std::vector<float> resample(const std::vector<float>& x, int from, int to) {
    if (from == to || x.empty()) return x;
    const double ratio = double(to) / from;
    const double cutoff = std::min(1.0, ratio) * 0.94;  // of the lower Nyquist
    constexpr int half = 24;
    const auto i0 = [](double v) {
        double s = 1, t = 1;
        for (int k = 1; k < 40; ++k) { t *= (v / (2 * k)) * (v / (2 * k)); s += t; }
        return s;
    };
    const double beta = 8.0, i0b = i0(beta);
    const std::size_t n = std::size_t(std::ceil(double(x.size()) * ratio));
    std::vector<float> y(n);
    for (std::size_t j = 0; j < n; ++j) {
        const double t = double(j) / ratio;  // position in x
        const long c = long(std::floor(t));
        double acc = 0;
        for (long k = c - half + 1; k <= c + half; ++k) {
            if (k < 0 || k >= long(x.size())) continue;
            const double d = t - double(k);
            const double r = d / half;
            if (std::abs(r) >= 1) continue;
            const double a = std::numbers::pi * cutoff * d;
            const double sinc = std::abs(a) < 1e-12 ? 1.0 : std::sin(a) / a;
            acc += x[std::size_t(k)] * cutoff * sinc * i0(beta * std::sqrt(1 - r * r)) / i0b;
        }
        y[j] = float(acc);
    }
    return y;
}

const char* const kOnes[] = {"zero", "one", "two", "three", "four", "five", "six", "seven", "eight", "nine",
                             "ten", "eleven", "twelve", "thirteen", "fourteen", "fifteen", "sixteen",
                             "seventeen", "eighteen", "nineteen"};
const char* const kTens[] = {"", "", "twenty", "thirty", "forty", "fifty", "sixty", "seventy", "eighty", "ninety"};

void number_words(const std::string& digits, std::vector<std::string>& out) {
    std::string d = digits;
    while (d.size() > 1 && d[0] == '0') {  // "07" -> "zero seven"
        out.push_back("zero");
        d.erase(0, 1);
    }
    if (d.size() > 3) {  // long numbers digit by digit
        for (char c : d) out.push_back(kOnes[c - '0']);
        return;
    }
    const int v = std::stoi(d);
    if (v >= 100) {
        out.push_back(kOnes[v / 100]);
        out.push_back("hundred");
        if (v % 100 == 0) return;
        out.push_back("and");
    }
    const int r = v % 100;
    if (v >= 100 && r == 0) return;
    if (r < 20) out.push_back(kOnes[r]);
    else {
        out.push_back(kTens[r / 10]);
        if (r % 10) out.push_back(kOnes[r % 10]);
    }
}

// Spellings that mean a vocabulary entry.
const std::map<std::string, std::vector<std::string>>& aliases() {
    static const std::map<std::string, std::vector<std::string>> a{
        {"center", {"centre"}}, {"centr", {"centre"}}, {"dialog", {"dialogue"}},
        {"program", {"programme"}}, {"lfe", {"l", "f", "e"}}, {"ls", {"left surround"}},
        {"rs", {"right surround"}}, {"cfx", {"c", "f", "x"}}, {"mne", {"m and e"}},
        {"&", {"and"}}, {"analyser", {"analyzer"}}};
    return a;
}

}  // namespace

const std::vector<std::string>& voice_vocabulary() { return library().keys; }

std::vector<std::string> voice_tokens(const std::string& text) {
    const auto& lib = library();
    // 1. Raw tokens: letter runs, digit runs (a '.' between digits joins
    //    them as a decimal), and '&'.
    std::vector<std::string> raw;
    std::string cur;
    auto flush = [&] { if (!cur.empty()) raw.push_back(cur); cur.clear(); };
    for (std::size_t i = 0; i < text.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        const bool dig = std::isdigit(c), alpha = std::isalpha(c);
        if (c == '.' && !cur.empty() && std::isdigit(static_cast<unsigned char>(cur.back())) &&
            i + 1 < text.size() && std::isdigit(static_cast<unsigned char>(text[i + 1]))) {
            cur += '.';
            continue;
        }
        if (!dig && !alpha) {
            flush();
            if (c == '&') raw.push_back("&");
            continue;
        }
        if (!cur.empty() && (bool(std::isdigit(static_cast<unsigned char>(cur.back()))) != bool(dig)) &&
            cur.back() != '.')
            flush();  // "ch1" -> "ch", "1"
        cur += char(std::tolower(c));
    }
    flush();

    // 2. Words: numbers spoken, aliases expanded.
    std::vector<std::string> words;
    for (const auto& t : raw) {
        if (std::isdigit(static_cast<unsigned char>(t[0]))) {
            const auto dot = t.find('.');
            number_words(t.substr(0, dot), words);
            if (dot != std::string::npos) {
                words.push_back("point");
                for (char c : t.substr(dot + 1)) words.push_back(kOnes[c - '0']);
            }
        } else if (auto a = aliases().find(t); a != aliases().end()) {
            words.insert(words.end(), a->second.begin(), a->second.end());
        } else {
            words.push_back(t);
        }
    }

    // 3. Longest phrase first (up to three words), else the word, else
    //    spelled out.
    std::vector<std::string> out;
    for (std::size_t i = 0; i < words.size();) {
        bool done = false;
        for (std::size_t n = std::min<std::size_t>(3, words.size() - i); n >= 1 && !done; --n) {
            std::string k = words[i];
            for (std::size_t j = 1; j < n; ++j) k += " " + words[i + j];
            if (lib.clips.count(k)) {
                out.push_back(k);
                i += n;
                done = true;
            }
        }
        if (done) continue;
        for (char c : words[i])
            if (lib.clips.count(std::string(1, c))) out.push_back(std::string(1, c));
        ++i;
    }
    return out;
}

std::vector<float> speak(const std::string& text, int sample_rate, double rms) {
    const auto& lib = library();
    const auto toks = voice_tokens(text);
    if (toks.empty()) return {};
    std::vector<float> joined;
    const std::size_t gap = std::size_t(std::lround(kWordGapS * lib.rate));
    for (std::size_t i = 0; i < toks.size(); ++i) {
        if (i) joined.insert(joined.end(), gap, 0.0f);
        const auto& c = lib.clips.at(toks[i]);
        joined.insert(joined.end(), c.begin(), c.end());
    }
    std::vector<float> y = resample(joined, lib.rate, sample_rate);
    float peak = 0;
    for (float v : y) peak = std::max(peak, std::abs(v));
    double e = 0;
    std::size_t n = 0;
    for (float v : y)
        if (std::abs(v) > 0.02f * peak) { e += double(v) * v; ++n; }
    if (n == 0 || e <= 0) return y;
    const double g = rms / std::sqrt(e / double(n));
    for (auto& v : y) v = float(std::clamp(double(v) * g, -1.0, 1.0));
    return y;
}

bool is_lfe_ident(const std::string& text) {
    std::string flat;
    for (const auto& t : voice_tokens(text)) flat += (flat.empty() ? "" : " ") + t;
    return flat.find("l f e") != std::string::npos;
}

std::vector<float> with_sub(const std::vector<float>& speech, int sample_rate, double rms) {
    if (speech.empty()) return speech;
    // Envelope: rectified speech, 15 ms attack / 60 ms release, so the tone
    // swells and dies with each word and adds no clicks above the sub band.
    const double att = 1 - std::exp(-1.0 / (0.015 * sample_rate));
    const double rel = 1 - std::exp(-1.0 / (0.060 * sample_rate));
    std::vector<double> env(speech.size());
    double e = 0, peak = 0;
    for (std::size_t i = 0; i < speech.size(); ++i) {
        const double x = std::abs(speech[i]);
        e += (x > e ? att : rel) * (x - e);
        env[i] = e;
        peak = std::max(peak, e);
    }
    if (peak <= 0) return speech;
    std::vector<double> sub(speech.size());
    const double w = 2 * std::numbers::pi * kVoiceSubHz / sample_rate;
    double sum = 0;
    std::size_t n = 0;
    for (std::size_t i = 0; i < speech.size(); ++i) {
        const double g = std::clamp((env[i] / peak - 0.05) / 0.95, 0.0, 1.0);  // quiet between words
        sub[i] = g * std::sin(w * double(i));
        if (g > 0.1) { sum += sub[i] * sub[i]; ++n; }
    }
    if (n == 0 || sum <= 0) return speech;
    const double k = rms / std::sqrt(sum / double(n));
    std::vector<float> out(speech.size());
    for (std::size_t i = 0; i < speech.size(); ++i)
        out[i] = float(std::clamp(double(speech[i]) + k * sub[i], -1.0, 1.0));
    return out;
}

void validate(const VoiceConfig& v) {
    if (v.tone_units < kMinToneUnits || v.tone_units > kMaxToneUnits)
        throw std::invalid_argument("tone length must be 24, 36, ... 120 s (" + std::to_string(kMinToneUnits) + " to " +
                                    std::to_string(kMaxToneUnits) + " BLITS lengths)");
    for (int g = 0; g < kIntroGroups; ++g)
        if (v.intro[g].size() > kMaxIdentBytes)
            throw std::invalid_argument("intro " + std::to_string(g + 1) + " is longer than " +
                                        std::to_string(kMaxIdentBytes) + " characters");
    for (int ch = 0; ch < kVoiceChannels; ++ch) {
        if (v.group[ch] < 0 || v.group[ch] > kIntroGroups)
            throw std::invalid_argument("channel " + std::to_string(ch + 1) + ": group must be 0 to 4");
        if (v.ident[ch].size() > kMaxIdentBytes)
            throw std::invalid_argument("channel " + std::to_string(ch + 1) + ": ident is longer than " +
                                        std::to_string(kMaxIdentBytes) + " characters");
    }
}

VoicePlan plan_voice(const VoiceConfig& v, int64_t cycle, int sample_rate, double rms,
                     const std::array<bool, kVoiceChannels>& enabled) {
    validate(v);
    VoicePlan p;
    p.unit = 3 * cycle;
    p.tone_len = int64_t(v.tone_units) * p.unit;
    const auto at = [&](double s) { return int64_t(std::llround(s * sample_rate)); };

    std::map<std::string, std::vector<float>> said;  // each distinct text rendered once
    const auto say = [&](const std::string& t, bool sub = false) -> const std::vector<float>& {
        const std::string key = (sub ? "\x01" : "") + t;
        auto it = said.find(key);
        if (it == said.end()) {
            std::vector<float> s = speak(t, sample_rate, rms);
            if (sub) s = with_sub(s, sample_rate, rms);
            it = said.emplace(key, std::move(s)).first;
        }
        return it->second;
    };

    // Phase 1: the group intros, all at once. Each group then goes straight
    // on to its own channels (Phase 2) once its intro is over -- it does not
    // wait for a longer intro in another group.
    std::array<int64_t, kIntroGroups + 1> intro_end{};  // per group; [0] = no group
    if (v.common_intro)
        for (int ch = 0; ch < kVoiceChannels; ++ch) {
            if (!enabled[ch] || v.group[ch] == 0) continue;
            const auto& s = say(v.intro[v.group[ch] - 1]);
            if (s.empty()) continue;
            p.clips[ch].push_back({at(kVoiceLeadS), s});
            auto& e = intro_end[std::size_t(v.group[ch])];
            e = std::max<int64_t>(e, at(kVoiceLeadS) + int64_t(s.size()));
        }
    int64_t any_intro = 0;
    for (auto e : intro_end) any_intro = std::max(any_intro, e);
    // Phase 2: the stems, in channel order within each group. Channels in
    // no group follow the longest intro, so they never talk over one.
    std::array<int64_t, kIntroGroups + 1> cursor;
    for (int g = 0; g <= kIntroGroups; ++g) {
        const int64_t e = g ? intro_end[std::size_t(g)] : any_intro;
        cursor[std::size_t(g)] = e ? e + at(kVoiceIntroGapS) : at(kVoiceLeadS);
    }
    int64_t end = any_intro;
    for (int ch = 0; ch < kVoiceChannels; ++ch) {
        if (!enabled[ch]) continue;
        const auto& s = say(v.ident[ch], v.lfe_sub && is_lfe_ident(v.ident[ch]));
        if (s.empty()) continue;
        int64_t& c = cursor[std::size_t(v.group[ch])];
        p.clips[ch].push_back({c, s});
        if (v.stagger) c += int64_t(s.size()) + at(kVoiceStemGapS);
        end = std::max<int64_t>(end, p.clips[ch].back().start + int64_t(s.size()));
    }
    const int64_t need = end + at(kVoiceTailS);
    p.block_len = std::max<int64_t>(1, (need + p.unit - 1) / p.unit) * p.unit;
    return p;
}

}  // namespace valid::gen

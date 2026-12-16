// Voice idents (valid/gen/voice.hpp): wording, layout and how they sit in
// the audio loop. Set VALID_VOICE_WAV=path to also write one loop of
// channels 1-16 as a 16-channel WAV for listening.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#include "valid/gen/audio.hpp"
#include "valid/gen/format.hpp"
#include "valid/gen/voice.hpp"

using namespace valid::gen;

static int failures = 0;
#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
            ++failures;                                                      \
        }                                                                    \
    } while (0)

static std::string join(const std::vector<std::string>& v) {
    std::string s;
    for (const auto& x : v) s += (s.empty() ? "" : "|") + x;
    return s;
}

static void test_tokens() {
    CHECK(voice_vocabulary().size() > 100);
    CHECK(join(voice_tokens("left surround")) == "left surround");
    CHECK(join(voice_tokens("Left Surround")) == "left surround");
    CHECK(join(voice_tokens("5.1 C.F.X.")) == "five point one|c|f|x");
    CHECK(join(voice_tokens("5.1 main")) == "five point one|main");
    CHECK(join(voice_tokens("L.F.E.")) == "l f e");
    CHECK(join(voice_tokens("LFE")) == "l f e");
    CHECK(join(voice_tokens("center")) == "centre");
    CHECK(join(voice_tokens("ch12")) == "c|h|twelve");
    CHECK(join(voice_tokens("channel 21")) == "channel|twenty|one");
    CHECK(join(voice_tokens("M&E")) == "m and e");
    CHECK(join(voice_tokens("xyzzy")) == "x|y|z|z|y");  // unknown: spelled
    CHECK(voice_tokens("  ").empty());
    std::printf("tokens: \"Stereo main\" -> %s\n", join(voice_tokens("Stereo main")).c_str());
}

static double rms(const std::vector<float>& x) {
    double e = 0;
    for (float v : x) e += double(v) * v;
    return x.empty() ? 0 : std::sqrt(e / double(x.size()));
}

static void test_speak() {
    const auto a = speak("left", 48000, 0.07);
    CHECK(a.size() > 48000 / 4 && a.size() < 48000 * 2);
    CHECK(rms(a) > 0.02 && rms(a) < 0.07);  // voiced RMS 0.07, plus the pauses
    float peak = 0;
    for (float v : a) peak = std::max(peak, std::abs(v));
    CHECK(peak < 0.5f);
    CHECK(speak("", 48000, 0.07).empty());
    // Longer phrases are longer.
    CHECK(speak("left surround", 48000, 0.07).size() > a.size());
}

static void test_plan() {
    const auto fmt = find_format("1080p59.94");
    const int64_t spc = fmt.samples_per_cycle(48000);
    VoiceConfig v;
    v.enabled = true;
    std::array<bool, 16> en;
    en.fill(true);
    const VoicePlan p = plan_voice(v, spc, 48000, 0.07, en);
    CHECK(p.unit == 3 * spc);
    CHECK(p.tone_len == 4 * p.unit);
    CHECK(p.block_len % p.unit == 0 && p.block_len >= p.unit);
    std::printf("plan: block %.3f s, loop %.3f s\n", p.block_len / 48000.0, p.loop() / 48000.0);
    // Every channel: an intro at the lead, then its own ident.
    for (int ch = 0; ch < 16; ++ch) {
        CHECK(p.clips[ch].size() == 2);
        if (p.clips[ch].size() != 2) continue;
        CHECK(p.clips[ch][0].start == int64_t(kVoiceLeadS * 48000));
    }
    // All intros start together; each group's stems follow its own intro
    // (a short intro does not wait for a longer one in another group).
    std::array<int64_t, 5> intro_end{};
    for (int ch = 0; ch < 16; ++ch) {
        auto& e = intro_end[std::size_t(v.group[ch])];
        e = std::max<int64_t>(e, p.clips[ch][0].start + int64_t(p.clips[ch][0].samples.size()));
    }
    const int64_t gap = std::llround(kVoiceIntroGapS * 48000);
    for (int ch : {0, 2, 4, 10}) CHECK(p.clips[ch][1].start == intro_end[std::size_t(v.group[ch])] + gap);
    // "5.1 main" is shorter than "5.1 C F X": group 3 starts first.
    CHECK(p.clips[4][1].start < p.clips[10][1].start);
    // Stagger: within a group, channel order, no overlap.
    for (int ch = 1; ch < 16; ++ch)
        if (v.group[ch] == v.group[ch - 1]) {
            const auto& a = p.clips[ch - 1][1];
            CHECK(p.clips[ch][1].start >= a.start + int64_t(a.samples.size()));
        }
    // Everything fits in the block.
    for (int ch = 0; ch < 16; ++ch)
        for (const auto& c : p.clips[ch]) CHECK(c.start + int64_t(c.samples.size()) <= p.block_len);

    // LFE idents carry the sub tone; others are speech only.
    CHECK(is_lfe_ident("L F E") && is_lfe_ident("lfe") && is_lfe_ident("LFE 2") && !is_lfe_ident("left"));
    {
        const auto plain = speak("L F E", 48000, 0.07);
        CHECK(p.clips[7][1].samples.size() == plain.size());
        CHECK(p.clips[7][1].samples != plain);
        CHECK(p.clips[6][1].samples == speak("centre", 48000, 0.07));
        // Energy at 55 Hz (sub band) vs plain speech: Goertzel over the clip.
        auto band = [](const std::vector<float>& x, double f) {
            const double w = 2 * 3.141592653589793 * f / 48000, c = 2 * std::cos(w);
            double s1 = 0, s2 = 0;
            for (float v : x) { const double s0 = v + c * s1 - s2; s2 = s1; s1 = s0; }
            return std::sqrt(s1 * s1 + s2 * s2 - c * s1 * s2) / double(x.size());
        };
        const double sub = band(p.clips[7][1].samples, kVoiceSubHz), dry = band(plain, kVoiceSubHz);
        std::printf("lfe: 55 Hz %.5f with sub, %.5f speech only\n", sub, dry);
        CHECK(sub > 10 * dry);
        float pk = 0;
        for (float v : p.clips[7][1].samples) pk = std::max(pk, std::abs(v));
        CHECK(pk < 0.9f);
        VoiceConfig ns = v;
        ns.lfe_sub = false;
        CHECK(plan_voice(ns, spc, 48000, 0.07, en).clips[7][1].samples == plain);
    }

    // No stagger: all stems together. No intro: stems at the lead.
    VoiceConfig w = v;
    w.stagger = false;
    w.common_intro = false;
    const VoicePlan q = plan_voice(w, spc, 48000, 0.07, en);
    for (int ch = 0; ch < 16; ++ch) {
        CHECK(q.clips[ch].size() == 1);
        if (!q.clips[ch].empty()) CHECK(q.clips[ch][0].start == int64_t(kVoiceLeadS * 48000));
    }
    // A muted channel says nothing; an empty ident says nothing.
    en[3] = false;
    w.ident[5] = "";
    const VoicePlan r = plan_voice(w, spc, 48000, 0.07, en);
    CHECK(r.clips[3].empty() && r.clips[5].empty());

    // Bad config is rejected.
    VoiceConfig bad = v;
    bad.tone_units = 1;  // 12 s: too short to lock from cold
    bool threw = false;
    try { validate(bad); } catch (const std::invalid_argument&) { threw = true; }
    CHECK(threw);
    bad = v;
    bad.group[2] = 5;
    threw = false;
    try { validate(bad); } catch (const std::invalid_argument&) { threw = true; }
    CHECK(threw);
}

static void write_wav(const char* path, const std::vector<int32_t>& s, int ch, int fs) {
    std::ofstream f(path, std::ios::binary);
    auto u32 = [&](uint32_t v) { f.write(reinterpret_cast<const char*>(&v), 4); };
    auto u16 = [&](uint16_t v) { f.write(reinterpret_cast<const char*>(&v), 2); };
    const uint32_t bytes = uint32_t(s.size() * 3);
    f.write("RIFF", 4); u32(36 + bytes); f.write("WAVEfmt ", 8); u32(16); u16(1); u16(uint16_t(ch));
    u32(uint32_t(fs)); u32(uint32_t(fs * ch * 3)); u16(uint16_t(ch * 3)); u16(24); f.write("data", 4); u32(bytes);
    for (int32_t v : s) { const int32_t x = v >> 8; f.write(reinterpret_cast<const char*>(&x), 3); }
}

static void test_sequence() {
    const auto fmt = find_format("720p59.94");
    AudioConfig plain;
    AudioConfig on = plain;
    on.voice.enabled = true;
    on.voice.tone_units = 2;
    AudioSequence a(fmt, plain), b(fmt, on);
    const int64_t spc = a.samples_per_cycle();
    CHECK(a.voice_loop() == 0);
    CHECK(b.voice_loop() > 0 && b.voice_loop() % (3 * spc) == 0);
    const int64_t L = b.voice_loop(), T = b.voice_plan().tone_len;
    CHECK(T == 6 * spc);

    std::vector<int32_t> x(size_t(L) * 16), y(size_t(L) * 16);
    a.render_s32(0, L, 0, x.data());
    b.render_s32(0, L, 0, y.data());
    // The tone part is the plain signal, sample for sample.
    CHECK(std::memcmp(x.data(), y.data(), size_t(T) * 16 * 4) == 0);
    // The ident block holds speech and no tone: its RMS on every channel
    // is speech-like (well under the continuous tone's) and non-zero.
    for (int ch = 0; ch < 16; ++ch) {
        double e = 0, tone = 0;
        for (int64_t n = T; n < L; ++n) e += std::pow(double(y[size_t(n) * 16 + ch]), 2);
        for (int64_t n = 0; n < T; ++n) tone += std::pow(double(y[size_t(n) * 16 + ch]), 2);
        e = std::sqrt(e / double(L - T));
        tone = std::sqrt(tone / double(T));
        CHECK(e > 0.02 * tone && e < 0.7 * tone);
    }
    // The next loop repeats exactly.
    std::vector<int32_t> z(size_t(1000) * 16);
    b.render_s32(L + T + 24000, 1000, 0, z.data());
    CHECK(std::memcmp(z.data(), y.data() + size_t(T + 24000) * 16, z.size() * 4) == 0);

    // An offset moves the ident block with the channel's audio.
    AudioConfig d = on;
    d.channel_offset_ms[2] = 10.0;  // 480 samples late
    AudioSequence c(fmt, d);
    std::vector<int32_t> w(size_t(L) * 16);
    c.render_s32(0, L, 0, w.data());
    for (int64_t n = T + 480; n < L; ++n)
        if (w[size_t(n) * 16 + 2] != y[size_t(n - 480) * 16 + 2]) { CHECK(!"ident block not shifted"); break; }

    if (const char* path = std::getenv("VALID_VOICE_WAV")) {
        AudioConfig l = plain;
        l.voice.enabled = true;
        l.voice.tone_units = 2;
        AudioSequence s(fmt, l);
        std::vector<int32_t> o(size_t(s.voice_loop()) * 16);
        s.render_s32(0, s.voice_loop(), 0, o.data());
        write_wav(path, o, 16, 48000);
        std::printf("wrote %s (%.2f s)\n", path, s.voice_loop() / 48000.0);
    }
}

int main() {
    test_tokens();
    test_speak();
    test_plan();
    test_sequence();
    if (failures) {
        std::printf("%d failure(s)\n", failures);
        return 1;
    }
    std::printf("voice: all passed\n");
    return 0;
}

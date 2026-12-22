#include "valid/idents.hpp"

#include "valid/gen/generator.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <system_error>
#include <type_traits>

namespace valid::idents {

namespace fs = std::filesystem;

namespace {

// Well-formed UTF-8 with no C0/C1 control characters or DEL.
bool clean_utf8(const std::string& s) {
    const auto* p = reinterpret_cast<const unsigned char*>(s.data());
    const std::size_t n = s.size();
    for (std::size_t i = 0; i < n;) {
        const unsigned c = p[i];
        if (c < 0x20 || c == 0x7F) return false;
        if (c < 0x80) { ++i; continue; }
        int len;
        unsigned cp;
        if ((c & 0xE0) == 0xC0) { len = 2; cp = c & 0x1F; }
        else if ((c & 0xF0) == 0xE0) { len = 3; cp = c & 0x0F; }
        else if ((c & 0xF8) == 0xF0) { len = 4; cp = c & 0x07; }
        else return false;
        if (i + len > n) return false;
        for (int k = 1; k < len; ++k) {
            if ((p[i + k] & 0xC0) != 0x80) return false;
            cp = (cp << 6) | (p[i + k] & 0x3F);
        }
        static const unsigned kMin[] = {0, 0, 0x80, 0x800, 0x10000};
        if (cp < kMin[len] || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return false;  // overlong, surrogate
        if (cp >= 0x80 && cp <= 0x9F) return false;                                         // C1 controls
        if (cp == 0x2028 || cp == 0x2029) return false;                                     // line breaks
        i += static_cast<std::size_t>(len);
    }
    return true;
}

bool hex_color(const std::string& s) {
    return s.size() == 7 && s[0] == '#' &&
           std::all_of(s.begin() + 1, s.end(), [](char ch) { return std::isxdigit(static_cast<unsigned char>(ch)) != 0; });
}

std::string upper(std::string s) {
    for (auto& ch : s) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    return s;
}

double field(const json::Value& o, const char* key, double lo, double hi, const std::string& where) {
    const json::Value* v = o.find(key);
    if (!v || !v->is_number()) throw Invalid(where + ": \"" + key + "\" must be a number");
    const double d = v->as_number();
    if (!std::isfinite(d) || d < lo || d > hi) {
        char b[128];
        std::snprintf(b, sizeof b, ": \"%s\" must be between %g and %g", key, lo, hi);
        throw Invalid(where + b);
    }
    return d;
}

}  // namespace

bool safe_font_name(const std::string& name) {
    if (name.empty() || name.size() > 200 || name[0] == '.') return false;
    if (name.find_first_of("/\\:") != std::string::npos) return false;
    if (!clean_utf8(name)) return false;
    const auto dot = name.rfind('.');
    if (dot == std::string::npos) return false;
    std::string ext = name.substr(dot);
    for (auto& ch : ext) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return ext == ".ttf" || ext == ".otf" || ext == ".ttc";
}

std::vector<std::string> font_list(const std::string& dir) {
    std::vector<std::string> out;
    if (dir.empty()) return out;
    std::error_code ec;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(ec)) continue;
        const std::string name = it->path().filename().string();
        if (safe_font_name(name)) out.push_back(name);
    }
    std::sort(out.begin(), out.end());
    return out;
}

Text parse(const json::Value& v, const std::vector<std::string>& fonts) {
    if (!v.is_object()) throw Invalid("the generator text must be a JSON object");
    Text t;
    if (const json::Value* f = v.find("font"); f && !f->is_null()) {
        if (!f->is_string()) throw Invalid("\"font\" must be a string");
        t.font = f->as_string();
        if (!t.font.empty() && std::find(fonts.begin(), fonts.end(), t.font) == fonts.end())
            throw Invalid("font \"" + t.font + "\" is not in the fonts folder");
    }
    const json::Value* ls = v.find("lines");
    if (!ls || !ls->is_array()) throw Invalid("\"lines\" must be an array");
    if (ls->as_array().size() > static_cast<std::size_t>(kMaxLines))
        throw Invalid("at most " + std::to_string(kMaxLines) + " lines");
    int i = 0;
    for (const auto& o : ls->as_array()) {
        const std::string where = "line " + std::to_string(++i);
        if (!o.is_object()) throw Invalid(where + ": must be an object");
        Line ln;
        const json::Value* tx = o.find("text");
        if (!tx || !tx->is_string()) throw Invalid(where + ": \"text\" must be a string");
        ln.text = tx->as_string();
        if (ln.text.empty()) throw Invalid(where + ": text is empty (remove the line instead)");
        if (ln.text.size() > kMaxTextBytes)
            throw Invalid(where + ": text is longer than " + std::to_string(kMaxTextBytes) + " bytes");
        if (!clean_utf8(ln.text)) throw Invalid(where + ": text must be one line of printable characters");
        ln.x = field(o, "x", 0.0, kMaxPos, where);
        ln.y = field(o, "y", 0.0, kMaxPos, where);
        ln.size = field(o, "size", kMinSize, kMaxSize, where);
        const json::Value* c = o.find("color");
        if (!c || !c->is_string() || !hex_color(c->as_string())) throw Invalid(where + ": \"color\" must be #RRGGBB");
        ln.color = upper(c->as_string());
        t.lines.push_back(std::move(ln));
    }
    return t;
}

std::string to_json(const Text& t) {
    std::string lines = "[";
    for (const auto& l : t.lines) {
        if (lines.size() > 1) lines += ',';
        lines += json::Object().add("text", l.text).add("x", l.x, 4).add("y", l.y, 4).add("size", l.size, 4)
                     .add("color", l.color).str();
    }
    lines += "]";
    return json::Object().add("font", t.font).add_raw("lines", lines).str();
}

bool Offsets::active() const {
    if (global_ms != 0) return true;
    for (double c : channel_ms)
        if (c != 0) return true;
    for (bool b : invert)
        if (b) return true;
    for (double p : phase_samples)
        if (p != 0) return true;
    return false;
}

Offsets parse_offsets(const json::Value& v) {
    if (!v.is_object()) throw Invalid("the offsets must be a JSON object");
    Offsets o;
    o.global_ms = field(v, "global_ms", -kMaxOffsetMs, kMaxOffsetMs, "offsets");
    const json::Value* ch = v.find("channel_ms");
    if (!ch || !ch->is_array() || ch->as_array().size() != static_cast<std::size_t>(kChannels))
        throw Invalid("offsets: \"channel_ms\" must be an array of " + std::to_string(kChannels) + " numbers");
    for (int i = 0; i < kChannels; ++i) {
        const auto& x = ch->as_array()[static_cast<std::size_t>(i)];
        const double d = x.is_number() ? x.as_number() : NAN;
        if (!std::isfinite(d) || d < -kMaxOffsetMs || d > kMaxOffsetMs)
            throw Invalid("offsets: channel " + std::to_string(i + 1) + " must be a number between -6000 and 6000 ms");
        o.channel_ms[static_cast<std::size_t>(i)] = d;
        // The generator's own limit is on the total a channel is delayed by.
        if (std::fabs(d + o.global_ms) > kMaxOffsetMs)
            throw Invalid("offsets: channel " + std::to_string(i + 1) + " totals " + std::to_string(d + o.global_ms) +
                          " ms with the global offset; the limit is ±6000 ms");
    }
    // Optional: polarity inversion per channel.
    if (const json::Value* inv = v.find("invert")) {
        if (!inv->is_array() || inv->as_array().size() != static_cast<std::size_t>(kChannels))
            throw Invalid("offsets: \"invert\" must be an array of " + std::to_string(kChannels) + " booleans");
        for (int i = 0; i < kChannels; ++i) {
            const auto& x = inv->as_array()[static_cast<std::size_t>(i)];
            if (x.type() != json::Value::Type::Bool) throw Invalid("offsets: invert[" + std::to_string(i) + "] must be true or false");
            o.invert[static_cast<std::size_t>(i)] = x.as_bool();
        }
    }
    // Optional: carrier phase shift per channel, samples.
    if (const json::Value* ph = v.find("phase_samples")) {
        if (!ph->is_array() || ph->as_array().size() != static_cast<std::size_t>(kChannels))
            throw Invalid("offsets: \"phase_samples\" must be an array of " + std::to_string(kChannels) + " numbers");
        for (int i = 0; i < kChannels; ++i) {
            const auto& x = ph->as_array()[static_cast<std::size_t>(i)];
            const double d = x.is_number() ? x.as_number() : NAN;
            if (!std::isfinite(d) || std::fabs(d) > kMaxPhaseSamples)
                throw Invalid("offsets: phase shift on channel " + std::to_string(i + 1) + " must be a number between -20 and 20 samples");
            o.phase_samples[static_cast<std::size_t>(i)] = d;
        }
    }
    return o;
}

std::string to_json(const Offsets& o) {
    std::string ch = "[";
    for (double c : o.channel_ms) {
        if (ch.size() > 1) ch += ',';
        char b[32];
        // Microsecond resolution and below: coherence tests key offsets of
        // 0.01 samples (0.2 us).
        std::snprintf(b, sizeof b, "%.7f", c);
        ch += b;
    }
    ch += "]";
    std::string inv = "[";
    for (bool b : o.invert) inv += std::string(inv.size() > 1 ? "," : "") + (b ? "true" : "false");
    inv += "]";
    std::string ph = "[";
    for (double p : o.phase_samples) {
        if (ph.size() > 1) ph += ',';
        char b[32];
        std::snprintf(b, sizeof b, "%.4f", p);
        ph += b;
    }
    ph += "]";
    return json::Object().add("global_ms", o.global_ms, 7).add_raw("channel_ms", ch).add_raw("invert", inv)
        .add_raw("phase_samples", ph)
        .add("active", o.active()).str();
}

Tones default_tones() {
    Tones t;
    t.fill("valid");
    return t;
}

const std::vector<std::string>& tone_names() {
    static const std::vector<std::string> n{"valid", "L", "R", "C", "LFE", "Ls", "Rs",
                                            "L2", "R2", "C2", "LFE2", "Ls2", "Rs2", "Lo", "Ro", "Mono", "validmono"};
    return n;
}

Tones parse_tones(const json::Value& v) {
    const json::Value* a = v.is_object() ? v.find("tones") : nullptr;
    if (!a || !a->is_array() || a->as_array().size() != static_cast<std::size_t>(kChannels))
        throw Invalid("\"tones\" must be an array of " + std::to_string(kChannels) + " tone names");
    Tones t;
    const auto& names = tone_names();
    for (int i = 0; i < kChannels; ++i) {
        const auto& x = a->as_array()[static_cast<std::size_t>(i)];
        if (!x.is_string() || std::find(names.begin(), names.end(), x.as_string()) == names.end())
            throw Invalid("tones: channel " + std::to_string(i + 1) + " must be one of valid, L, R, C, LFE, Ls, Rs, L2, R2, C2, LFE2, Ls2, Rs2");
        t[static_cast<std::size_t>(i)] = x.as_string();
    }
    return t;
}

std::string to_json(const Tones& t) {
    std::string a = "[";
    for (const auto& x : t) {
        if (a.size() > 1) a += ',';
        a += json::quote(x);
    }
    return a + "]";
}

std::map<int, std::string> parse_labels(const json::Value& v) {
    const json::Value* a = v.is_object() ? v.find("labels") : nullptr;
    if (!a || !a->is_array() || a->as_array().size() > static_cast<std::size_t>(kChannels))
        throw Invalid("\"labels\" must be an array of at most " + std::to_string(kChannels) + " names");
    std::map<int, std::string> out;
    int ch = 0;
    for (const auto& x : a->as_array()) {
        ++ch;
        const std::string where = "channel " + std::to_string(ch) + ": ";
        if (!x.is_string()) throw Invalid(where + "the name must be text");
        const std::string& s = x.as_string();
        for (const char c : s)
            if (static_cast<unsigned char>(c) < 0x20 || c == 0x7f) throw Invalid(where + "the name must be one line of plain text");
        const auto b = s.find_first_not_of(' ');
        if (b == std::string::npos) continue;
        const std::string t = s.substr(b, s.find_last_not_of(' ') - b + 1);
        if (t.size() > kMaxLabelBytes) throw Invalid(where + "the name is too long");
        out[ch] = t;
    }
    return out;
}

std::string labels_json(const std::map<int, std::string>& labels) {
    std::string a = "[";
    for (int ch = 1; ch <= kChannels; ++ch) {
        if (ch > 1) a += ',';
        const auto it = labels.find(ch);
        a += json::quote(it == labels.end() ? "" : it->second);
    }
    return "{\"labels\":" + a + "]}";
}

gen::VoiceConfig parse_voice(const json::Value& v) {
    if (!v.is_object()) throw Invalid("voice: must be a JSON object");
    gen::VoiceConfig c;
    auto flag = [&](const char* key, bool& out) {
        if (const json::Value* x = v.find(key)) {
            if (x->type() != json::Value::Type::Bool) throw Invalid(std::string("voice: \"") + key + "\" must be true or false");
            out = x->as_bool();
        }
    };
    flag("enabled", c.enabled);
    flag("common_intro", c.common_intro);
    flag("stagger", c.stagger);
    flag("lfe_sub", c.lfe_sub);
    if (const json::Value* t = v.find("tone_length_s")) {
        const double s = t->is_number() ? t->as_number() : NAN;
        if (!(s >= 12.0 * gen::kMinToneUnits && s <= 12.0 * gen::kMaxToneUnits) || std::fmod(s, 12.0) != 0)
            throw Invalid("voice: \"tone_length_s\" must be 24, 36, ... 120");
        c.tone_units = static_cast<int>(s / 12.0);
    }
    auto texts = [&](const char* key, auto& out) {
        const json::Value* a = v.find(key);
        if (!a) return;
        if (!a->is_array() || a->as_array().size() != out.size())
            throw Invalid(std::string("voice: \"") + key + "\" must be an array of " + std::to_string(out.size()) + " texts");
        for (std::size_t i = 0; i < out.size(); ++i) {
            const auto& x = a->as_array()[i];
            if (!x.is_string()) throw Invalid(std::string("voice: ") + key + "[" + std::to_string(i) + "] must be text");
            if (x.as_string().size() > gen::kMaxIdentBytes)
                throw Invalid(std::string("voice: ") + key + "[" + std::to_string(i) + "] is longer than " +
                              std::to_string(gen::kMaxIdentBytes) + " characters");
            out[i] = x.as_string();
        }
    };
    texts("intro", c.intro);
    texts("ident", c.ident);
    if (const json::Value* a = v.find("group")) {
        if (!a->is_array() || a->as_array().size() != static_cast<std::size_t>(kChannels))
            throw Invalid("voice: \"group\" must be an array of " + std::to_string(kChannels) + " numbers 0-4");
        for (int i = 0; i < kChannels; ++i) {
            const auto& x = a->as_array()[static_cast<std::size_t>(i)];
            const double g = x.is_number() ? x.as_number() : NAN;
            if (!(g >= 0 && g <= gen::kIntroGroups) || g != std::floor(g))
                throw Invalid("voice: group for channel " + std::to_string(i + 1) + " must be 0 to 4");
            c.group[static_cast<std::size_t>(i)] = static_cast<int>(g);
        }
    }
    return c;
}

std::string to_json(const gen::VoiceConfig& v) {
    auto list = [](const auto& xs) {
        std::string a = "[";
        for (const auto& x : xs) {
            if (a.size() > 1) a += ',';
            if constexpr (std::is_same_v<std::decay_t<decltype(x)>, int>) a += std::to_string(x);
            else a += json::quote(x);
        }
        return a + "]";
    };
    return json::Object().add("enabled", v.enabled).add("common_intro", v.common_intro).add("stagger", v.stagger)
        .add("lfe_sub", v.lfe_sub).add("tone_length_s", 12 * v.tone_units).add_raw("intro", list(v.intro)).add_raw("group", list(v.group))
        .add_raw("ident", list(v.ident)).str();
}

Text defaults() {
    // The generator's own default ident (gen::default_ident_lines), less
    // the format line, which it builds from the output settings.
    Text t;
    const auto lines = gen::default_ident_lines(gen::GeneratorConfig{}, false);
    auto hex = [](double v) { return static_cast<int>(std::lround(std::clamp(v, 0.0, 1.0) * 255.0)); };
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (i == 1) continue;  // "<format>  <level> dBFS  <background>"
        const auto& l = lines[i];
        char col[8];
        std::snprintf(col, sizeof col, "#%02X%02X%02X", hex(l.r), hex(l.g), hex(l.b));
        t.lines.push_back({l.text, l.x, l.y, l.size, col});
    }
    return t;
}

Text load(const std::string& path, const std::vector<std::string>& fonts) {
    std::error_code ec;
    if (path.empty() || !fs::exists(path, ec)) return defaults();
    json::Value v;
    try {
        v = json::parse_file(path);
    } catch (const std::exception& e) {
        throw Invalid(path + ": " + e.what());
    }
    // A saved font that has since been removed is dropped, not fatal: the
    // page then asks the operator to pick one.
    std::vector<std::string> allowed = fonts;
    if (const auto f = v.string("font"); f && safe_font_name(*f)) allowed.push_back(*f);
    try {
        Text t = parse(v, allowed);
        if (!t.font.empty() && std::find(fonts.begin(), fonts.end(), t.font) == fonts.end()) t.font.clear();
        return t;
    } catch (const Invalid& e) {
        throw Invalid(path + ": " + e.what());
    }
}

void save(const std::string& path, const Text& t) {
    const fs::path p(path);
    std::error_code ec;
    if (p.has_parent_path()) fs::create_directories(p.parent_path(), ec);
    const fs::path tmp = p.string() + ".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) throw std::runtime_error("cannot write " + tmp.string());
        f << to_json(t) << '\n';
        if (!f) throw std::runtime_error("cannot write " + tmp.string());
    }
    fs::rename(tmp, p, ec);
    if (ec) throw std::runtime_error("cannot replace " + path + ": " + ec.message());
}

}  // namespace valid::idents

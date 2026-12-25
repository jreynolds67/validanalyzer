// ST 2110 diagnostics: SDP parsing and the diagnostics line (st2110.hpp).
#include "valid/st2110.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <sstream>

namespace valid::st2110 {

namespace {

std::string_view trim(std::string_view s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
    return s;
}

std::vector<std::string_view> split(std::string_view s, char sep) {
    std::vector<std::string_view> out;
    std::size_t a = 0;
    for (;;) {
        const std::size_t b = s.find(sep, a);
        out.push_back(s.substr(a, b == std::string_view::npos ? std::string_view::npos : b - a));
        if (b == std::string_view::npos) break;
        a = b + 1;
    }
    return out;
}

std::vector<std::string_view> words(std::string_view s) {
    std::vector<std::string_view> out;
    std::size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
        const std::size_t a = i;
        while (i < s.size() && !std::isspace(static_cast<unsigned char>(s[i]))) ++i;
        if (i > a) out.push_back(s.substr(a, i - a));
    }
    return out;
}

bool iequals(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i)
        if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) return false;
    return true;
}

int to_int(std::string_view s, int fallback = 0) {
    s = trim(s);
    if (s.empty()) return fallback;
    int v = 0;
    for (char c : s) {
        if (!std::isdigit(static_cast<unsigned char>(c))) return fallback;
        v = v * 10 + (c - '0');
        if (v > 100000000) return fallback;
    }
    return v;
}

std::optional<double> to_double(std::string_view s) {
    const std::string t(trim(s));
    if (t.empty()) return std::nullopt;
    char* end = nullptr;
    const double v = std::strtod(t.c_str(), &end);
    if (end == t.c_str() || *end != '\0' || !std::isfinite(v)) return std::nullopt;
    return v;
}

std::string fmt(double v, int decimals) {
    char b[32];
    std::snprintf(b, sizeof b, "%.*f", decimals, v);
    std::string s(b);
    if (s.find('.') != std::string::npos) {
        while (!s.empty() && s.back() == '0') s.pop_back();
        if (!s.empty() && s.back() == '.') s.pop_back();
    }
    return s;
}

// ST 2110-30 section 6.2.2 channel grouping symbols.
ChannelGroup group_of(std::string_view sym) {
    ChannelGroup g;
    g.symbol = std::string(sym);
    struct Known { const char* s; int n; const char* name; };
    static const Known known[] = {
        {"M", 1, "mono"},          {"DM", 2, "dual mono"},     {"ST", 2, "stereo"},
        {"LtRt", 2, "matrix stereo"}, {"51", 6, "5.1"},       {"71", 8, "7.1"},
        {"222", 24, "22.2"},       {"SGRP", 4, "SDI group"},
    };
    for (const auto& k : known)
        if (sym == k.s) {
            g.channels = k.n;
            g.name = k.name;
            return g;
        }
    // Unnn: nn undefined channels (01..64).
    if (sym.size() == 3 && sym[0] == 'U' && std::isdigit(static_cast<unsigned char>(sym[1])) &&
        std::isdigit(static_cast<unsigned char>(sym[2]))) {
        const int n = (sym[1] - '0') * 10 + (sym[2] - '0');
        if (n >= 1 && n <= 64) {
            g.channels = n;
            g.name = "undefined";
        }
    }
    return g;
}

FlowType type_of_media(std::string_view m) {
    if (m == "video") return FlowType::Video;
    if (m == "audio") return FlowType::Audio;
    return FlowType::Unknown;
}

// a=fmtp:<pt> k=v; k=v  ->  map
std::map<std::string, std::string> fmtp_params(std::string_view v) {
    std::map<std::string, std::string> out;
    const std::size_t sp = v.find(' ');
    if (sp == std::string_view::npos) return out;
    for (auto kv : split(v.substr(sp + 1), ';')) {
        kv = trim(kv);
        if (kv.empty()) continue;
        const std::size_t eq = kv.find('=');
        if (eq == std::string_view::npos) out[std::string(kv)] = "";
        else out[std::string(trim(kv.substr(0, eq)))] = std::string(trim(kv.substr(eq + 1)));
    }
    return out;
}

std::string quote(std::string_view s) {
    std::string o = "\"";
    for (char c : s) {
        switch (c) {
            case '"': o += "\\\""; break;
            case '\\': o += "\\\\"; break;
            case '\n': o += "\\n"; break;
            case '\r': o += "\\r"; break;
            case '\t': o += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    char b[8];
                    std::snprintf(b, sizeof b, "\\u%04x", c);
                    o += b;
                } else {
                    o += c;
                }
        }
    }
    return o + "\"";
}

std::string opt_ll(const std::optional<long long>& v) { return v ? std::to_string(*v) : "null"; }

std::string describe_audio(const FlowInfo& f) {
    std::string s = std::to_string(f.channels) + " ch";
    if (!f.encoding.empty()) {
        s += " " + f.encoding;
        if (f.clock_rate) s += "/" + fmt(f.clock_rate / 1000.0, 1) + "k";
    }
    if (f.ptime_ms) s += " " + fmt(*f.ptime_ms, 3) + " ms";
    if (!f.groups.empty()) s += " (" + compact_order(f.groups) + ")";
    if (f.redundant) s += " 2022-7";
    return s;
}

}  // namespace

const char* flow_type_name(FlowType t) {
    switch (t) {
        case FlowType::Video: return "video";
        case FlowType::Audio: return "audio";
        case FlowType::Ancillary: return "ancillary";
        default: return "unknown";
    }
}

const char* input_kind_name(InputKind k) {
    switch (k) {
        case InputKind::Sdi: return "sdi";
        case InputKind::Ip: return "ip";
        default: return "none";
    }
}

std::vector<ChannelGroup> parse_channel_order(std::string_view value) {
    std::vector<ChannelGroup> out;
    value = trim(value);
    // "SMPTE2110.(51,ST)"; tolerate a missing convention prefix only if the
    // bracketed list is all known symbols.
    const std::size_t open = value.find('('), close = value.rfind(')');
    if (open == std::string_view::npos || close == std::string_view::npos || close < open) return out;
    const std::string_view conv = trim(value.substr(0, open));
    if (!conv.empty() && !iequals(conv, "SMPTE2110.") && !iequals(conv, "SMPTE2110")) return out;
    for (auto s : split(value.substr(open + 1, close - open - 1), ',')) {
        s = trim(s);
        if (!s.empty()) out.push_back(group_of(s));
    }
    return out;
}

std::string compact_order(const std::vector<ChannelGroup>& groups) {
    std::string out;
    for (std::size_t i = 0; i < groups.size();) {
        std::size_t j = i;
        while (j < groups.size() && groups[j].symbol == groups[i].symbol) ++j;
        if (!out.empty()) out += ',';
        out += groups[i].symbol;
        if (j - i > 1) out += "\xC3\x97" + std::to_string(j - i);  // ×n
        i = j;
    }
    return out;
}

std::string channel_map(const std::vector<ChannelGroup>& groups, int first_channel) {
    std::string out;
    int ch = first_channel;
    for (std::size_t i = 0; i < groups.size();) {
        std::size_t j = i;
        int n = 0;
        while (j < groups.size() && groups[j].symbol == groups[i].symbol) n += groups[j++].channels;
        if (!out.empty()) out += ", ";
        if (n <= 0) {
            out += "? " + groups[i].symbol;
        } else {
            out += n == 1 ? std::to_string(ch) : std::to_string(ch) + "-" + std::to_string(ch + n - 1);
            out += " " + groups[i].symbol;
            if (j - i > 1) out += "\xC3\x97" + std::to_string(j - i);
            ch += n;
        }
        i = j;
    }
    return out;
}

bool same_stream(std::string_view a, std::string_view b) {
    const auto key = [](std::string_view sdp) {
        std::string k;
        for (std::size_t at = 0; at < sdp.size();) {
            const std::size_t end = std::min(sdp.find_first_of("\r\n", at), sdp.size());
            const auto l = sdp.substr(at, end - at);
            if (l.starts_with("m=") || l.starts_with("c=") || l.starts_with("a=source-filter")) k.append(l).append("\n");
            at = end + 1;
        }
        return k;
    };
    const auto k = key(a);
    return k.find("m=") != std::string::npos && k.find("c=") != std::string::npos && k == key(b);
}

std::vector<FlowInfo> parse_sdp(std::string_view sdp) {
    std::vector<FlowInfo> flows;
    std::string session_name, session_info, session_conn, session_refclk, session_mediaclk;
    std::vector<std::vector<std::string>> dup_groups;
    std::vector<std::string> mids;
    FlowInfo* cur = nullptr;
    std::string rtp_pt;  // payload type of the current m= line

    auto set_refclk = [](FlowInfo& f, std::string_view v) {
        f.refclk = std::string(v);
        // ptp=IEEE1588-2008:<gm>:<domain>  or  ptp=IEEE1588-2008:traceable
        if (v.substr(0, 4) == "ptp=") {
            const auto parts = split(v.substr(4), ':');
            if (parts.size() >= 2 && parts[1] != "traceable") f.ptp_grandmaster = std::string(parts[1]);
            if (parts.size() >= 3) {
                const int d = to_int(parts[2], -1);
                if (d >= 0) f.ptp_domain = d;
            }
        }
    };

    for (auto raw : split(sdp, '\n')) {
        const std::string_view line = trim(raw);
        if (line.size() < 2 || line[1] != '=') continue;
        const char k = line[0];
        const std::string_view v = line.substr(2);
        if (k == 'm') {
            flows.emplace_back();
            cur = &flows.back();
            mids.emplace_back();
            const auto w = words(v);
            if (w.empty()) {
                cur->warnings.push_back("empty m= line");
                continue;
            }
            cur->media = std::string(w[0]);
            cur->type = type_of_media(w[0]);
            if (w.size() > 1) cur->port = to_int(split(w[1], '/')[0]);
            rtp_pt = w.size() > 3 ? std::string(w[3]) : std::string();
            continue;
        }
        if (!cur) {  // session level
            if (k == 's') session_name = std::string(trim(v));
            else if (k == 'i') session_info = std::string(trim(v));
            else if (k == 'c') session_conn = std::string(trim(v));
            else if (k == 'a') {
                if (v.substr(0, 10) == "ts-refclk:") session_refclk = std::string(trim(v.substr(10)));
                else if (v.substr(0, 9) == "mediaclk:") session_mediaclk = std::string(trim(v.substr(9)));
                else if (v.substr(0, 10) == "group:DUP ") {
                    std::vector<std::string> g;
                    for (auto m : words(v.substr(10))) g.emplace_back(m);
                    dup_groups.push_back(std::move(g));
                }
            }
            continue;
        }
        FlowInfo& f = *cur;
        if (k == 'i') {
            f.label = std::string(trim(v));
        } else if (k == 'c') {
            const auto w = words(v);  // IN IP4 239.1.1.1/64
            if (w.size() >= 3) f.address = std::string(split(w[2], '/')[0]);
        } else if (k == 'a') {
            if (v.substr(0, 7) == "rtpmap:") {
                // rtpmap:<pt> <enc>/<rate>[/<channels>]
                const auto w = words(v.substr(7));
                if (w.size() >= 2 && (rtp_pt.empty() || w[0] == rtp_pt)) {
                    const auto p = split(w[1], '/');
                    f.encoding = std::string(p[0]);
                    if (p.size() > 1) f.clock_rate = to_int(p[1]);
                    if (p.size() > 2) f.channels = to_int(p[2]);
                    else if (f.type == FlowType::Audio) f.channels = 1;  // RFC 4566: omitted = 1
                    if (iequals(f.encoding, "smpte291")) f.type = FlowType::Ancillary;
                }
            } else if (v.substr(0, 5) == "fmtp:") {
                const auto params = fmtp_params(v.substr(5));
                for (const auto& [key, val] : params) {
                    if (key == "channel-order") f.channel_order = val;
                    else if (key == "width") f.width = to_int(val);
                    else if (key == "height") f.height = to_int(val);
                    else if (key == "exactframerate") f.framerate = val;
                }
            } else if (v.substr(0, 6) == "ptime:") {
                f.ptime_ms = to_double(v.substr(6));
                if (!f.ptime_ms) f.warnings.push_back("unreadable a=ptime");
            } else if (v.substr(0, 10) == "ts-refclk:") {
                set_refclk(f, trim(v.substr(10)));
            } else if (v.substr(0, 9) == "mediaclk:") {
                f.mediaclk = std::string(trim(v.substr(9)));
            } else if (v.substr(0, 14) == "source-filter:") {
                const auto w = words(v.substr(14));  // incl IN IP4 <dest> <src>
                if (w.size() >= 5) f.source = std::string(w[4]);
            } else if (v.substr(0, 4) == "mid:") {
                mids.back() = std::string(trim(v.substr(4)));
            }
        }
    }

    // Session-level defaults and checks.
    for (auto& f : flows) {
        if (f.label.empty()) f.label = !session_info.empty() ? session_info : session_name;
        if (f.address.empty() && !session_conn.empty()) {
            const auto w = words(session_conn);
            if (w.size() >= 3) f.address = std::string(split(w[2], '/')[0]);
        }
        if (f.refclk.empty() && !session_refclk.empty()) set_refclk(f, session_refclk);
        if (f.mediaclk.empty()) f.mediaclk = session_mediaclk;
        if (f.type == FlowType::Audio) {
            if (!f.channel_order.empty()) {
                f.groups = parse_channel_order(f.channel_order);
                if (f.groups.empty()) {
                    f.warnings.push_back("channel-order is not SMPTE2110: " + f.channel_order);
                } else {
                    int n = 0;
                    bool unknown = false;
                    for (const auto& g : f.groups) {
                        n += g.channels;
                        unknown = unknown || g.channels == 0;
                    }
                    if (unknown) f.warnings.push_back("unknown channel-order symbol in " + f.channel_order);
                    else if (f.channels && n != f.channels)
                        f.warnings.push_back("channel-order covers " + std::to_string(n) + " ch but the flow carries " +
                                             std::to_string(f.channels));
                }
            }
            if (f.encoding.empty()) f.warnings.push_back("no a=rtpmap");
            if (f.refclk.empty()) f.warnings.push_back("no a=ts-refclk (PTP reference)");
        }
    }

    // ST 2022-7: fold each DUP pair into its first member.
    for (const auto& g : dup_groups) {
        std::vector<std::size_t> idx;
        for (const auto& m : g)
            for (std::size_t i = 0; i < mids.size(); ++i)
                if (!mids[i].empty() && mids[i] == m) idx.push_back(i);
        if (idx.size() < 2) continue;
        flows[idx[0]].redundant = true;
        for (std::size_t j = idx.size(); j-- > 1;) {
            flows[idx[j]].type = FlowType::Unknown;
            flows[idx[j]].media = "dup";
        }
    }
    flows.erase(std::remove_if(flows.begin(), flows.end(), [](const FlowInfo& f) { return f.media == "dup"; }),
                flows.end());
    return flows;
}

Status no_input(std::string why) {
    Status s;
    s.input = InputKind::None;
    s.why = std::move(why);
    s.text = "No 2110 input" + (s.why.empty() ? std::string() : " (" + s.why + ")");
    s.detail = s.text + ". The diagnostics line shows the PTP lock and the audio flow layout when the input is a "
                        "DeckLink IP (ST 2110) card.";
    return s;
}

Status summarize(const CardReport& r, int captured_channels) {
    Status s;
    if (!r.ip) {
        s.input = InputKind::Sdi;
        s.text = "SDI input (no 2110 flows or PTP)";
        s.detail = s.text;
        return s;
    }
    s.input = InputKind::Ip;
    s.ptp = r.ptp;

    std::ostringstream detail;
    int ch = 1;
    for (const auto& rf : r.flows) {
        if (!rf.input) continue;
        if (rf.type != FlowType::Audio && rf.type != FlowType::Video) continue;
        if (rf.sdp.empty()) {
            if (rf.type == FlowType::Audio) {
                AudioFlowSummary a;
                a.id = rf.id;
                a.info.type = FlowType::Audio;
                a.info.warnings.push_back("no SDP yet (flow not connected)");
                a.first_channel = ch;
                s.audio.push_back(std::move(a));
            }
            continue;
        }
        auto parsed = parse_sdp(rf.sdp);
        for (auto& f : parsed) {
            if (f.type == FlowType::Video && rf.type == FlowType::Video && !s.video) {
                s.video = std::move(f);
            } else if (f.type == FlowType::Audio && rf.type == FlowType::Audio) {
                AudioFlowSummary a;
                a.id = rf.id;
                a.first_channel = ch;
                if (f.channel_order.empty() && !r.audio_channel_order.empty()) {
                    // The card's own reading of the channel order.
                    f.channel_order = r.audio_channel_order;
                    f.groups = parse_channel_order(f.channel_order);
                }
                ch += std::max(f.channels, 0);
                a.info = std::move(f);
                s.audio.push_back(std::move(a));
            }
        }
    }
    for (const auto& a : s.audio) s.audio_channels += a.info.channels;

    // Text.
    std::string ptp;
    if (!r.ptp.available) {
        ptp = "PTP n/a";
    } else if (!r.ptp.locked) {
        ptp = "PTP UNLOCKED";
    } else {
        ptp = "PTP locked";
        if (r.ptp.margin_ns) ptp += " \xC2\xB1" + std::to_string(std::llabs(*r.ptp.margin_ns)) + " ns";
    }
    std::string audio;
    if (s.audio.empty()) {
        audio = "no audio flow";
    } else {
        audio = std::to_string(s.audio.size()) + (s.audio.size() == 1 ? " audio flow: " : " audio flows: ");
        for (std::size_t i = 0; i < s.audio.size(); ++i) {
            if (i) audio += " + ";
            const auto& f = s.audio[i].info;
            audio += f.channels ? describe_audio(f) : std::string("? ch");
        }
    }
    s.text = ptp + " \xC2\xB7 " + audio;

    // Warnings.
    for (const auto& a : s.audio)
        for (const auto& w : a.info.warnings) s.warnings.push_back("audio flow " + std::to_string(a.id) + ": " + w);
    if (captured_channels > 0 && s.audio_channels > 0 && s.audio_channels != captured_channels)
        s.warnings.push_back("audio flows carry " + std::to_string(s.audio_channels) + " ch; the reader captures " +
                             std::to_string(captured_channels));
    if (r.ptp.locked && !r.ptp.grandmaster.empty()) {
        auto upper = [](std::string v) {
            for (auto& c : v) c = char(std::toupper(static_cast<unsigned char>(c)));
            return v;
        };
        for (const auto& a : s.audio)
            if (!a.info.ptp_grandmaster.empty() && upper(a.info.ptp_grandmaster) != upper(r.ptp.grandmaster))
                s.warnings.push_back("audio flow " + std::to_string(a.id) + " is stamped from PTP grandmaster " +
                                     a.info.ptp_grandmaster + ", the card is locked to " + r.ptp.grandmaster);
    }
    if (!s.warnings.empty()) s.text += " \xC2\xB7 \xE2\x9A\xA0 " + s.warnings.front();  // ⚠

    // Detail (tooltip).
    detail << "PTP: ";
    if (!r.ptp.available) detail << "not available";
    else {
        detail << (r.ptp.locked ? "locked" : "NOT locked");
        if (!r.ptp.grandmaster.empty()) detail << ", grandmaster " << r.ptp.grandmaster;
        if (r.ptp.margin_ns) detail << ", DPLL margin of error " << *r.ptp.margin_ns << " ns";
        if (r.ptp.loss_of_lock) detail << ", " << *r.ptp.loss_of_lock << " loss-of-lock event(s) since power-up";
    }
    if (s.video) {
        const auto& v = *s.video;
        detail << "\nVideo flow: " << (v.width ? std::to_string(v.width) + "x" + std::to_string(v.height) : "?");
        if (!v.framerate.empty()) detail << " @ " << v.framerate;
        if (!v.address.empty()) detail << ", " << v.address << ":" << v.port;
    }
    for (const auto& a : s.audio) {
        const auto& f = a.info;
        detail << "\nAudio flow " << a.id;
        if (!f.label.empty()) detail << " \"" << f.label << "\"";
        detail << ": ";
        if (f.channels) {
            detail << "ch " << a.first_channel << "-" << (a.first_channel + f.channels - 1) << ", " << describe_audio(f);
            if (!f.groups.empty()) {
                // Placed on the card's channel numbers.
                const std::string m = channel_map(f.groups, a.first_channel);
                detail << "; " << m;
            }
        } else {
            detail << "no layout";
        }
        if (!f.address.empty()) detail << ", " << f.address << ":" << f.port;
        if (!f.source.empty()) detail << " from " << f.source;
    }
    for (const auto& w : s.warnings) detail << "\n\xE2\x9A\xA0 " << w;
    s.detail = detail.str();
    return s;
}

std::string to_json(const Status& s) {
    std::string o = "{\"input\":" + quote(input_kind_name(s.input));
    o += ",\"why\":" + (s.why.empty() ? std::string("null") : quote(s.why));
    o += ",\"text\":" + quote(s.text) + ",\"detail\":" + quote(s.detail);
    o += ",\"ptp\":{\"available\":" + std::string(s.ptp.available ? "true" : "false") +
         ",\"locked\":" + (s.ptp.locked ? "true" : "false") + ",\"margin_ns\":" + opt_ll(s.ptp.margin_ns) +
         ",\"loss_of_lock\":" + opt_ll(s.ptp.loss_of_lock) +
         ",\"grandmaster\":" + (s.ptp.grandmaster.empty() ? std::string("null") : quote(s.ptp.grandmaster)) + "}";
    o += ",\"audio_channels\":" + std::to_string(s.audio_channels) + ",\"audio_flows\":[";
    for (std::size_t i = 0; i < s.audio.size(); ++i) {
        const auto& a = s.audio[i];
        const auto& f = a.info;
        if (i) o += ',';
        o += "{\"id\":" + std::to_string(a.id) + ",\"first_channel\":" + std::to_string(a.first_channel) +
             ",\"channels\":" + std::to_string(f.channels) + ",\"encoding\":" + quote(f.encoding) +
             ",\"clock_rate\":" + std::to_string(f.clock_rate) +
             ",\"ptime_ms\":" + (f.ptime_ms ? fmt(*f.ptime_ms, 6) : std::string("null")) +
             ",\"channel_order\":" + quote(f.channel_order) + ",\"layout\":" + quote(compact_order(f.groups)) +
             ",\"address\":" + quote(f.address) + ",\"port\":" + std::to_string(f.port) +
             ",\"label\":" + quote(f.label) + ",\"redundant\":" + (f.redundant ? "true" : "false") + "}";
    }
    o += "],\"video_flow\":";
    if (s.video)
        o += "{\"width\":" + std::to_string(s.video->width) + ",\"height\":" + std::to_string(s.video->height) +
             ",\"framerate\":" + quote(s.video->framerate) + ",\"address\":" + quote(s.video->address) +
             ",\"port\":" + std::to_string(s.video->port) + "}";
    else
        o += "null";
    o += ",\"warnings\":[";
    for (std::size_t i = 0; i < s.warnings.size(); ++i) o += (i ? "," : "") + quote(s.warnings[i]);
    return o + "]}";
}

std::string example_video_sdp(int width, int height, int fps_num, int fps_den, const std::string& address, int port,
                              const std::string& gm) {
    std::ostringstream s;
    s << "v=0\r\no=- 1 0 IN IP4 192.168.10.20\r\ns=DeckLink IP video\r\nt=0 0\r\n"
      << "m=video " << port << " RTP/AVP 96\r\nc=IN IP4 " << address << "/64\r\n"
      << "a=source-filter: incl IN IP4 " << address << " 192.168.10.20\r\n"
      << "a=rtpmap:96 raw/90000\r\n"
      << "a=fmtp:96 sampling=YCbCr-4:2:2; width=" << width << "; height=" << height << "; exactframerate=" << fps_num
      << (fps_den != 1 ? "/" + std::to_string(fps_den) : std::string())
      << "; depth=10; TCS=SDR; colorimetry=BT709; PM=2110GPM; SSN=ST2110-20:2017; TP=2110TPN;\r\n"
      << "a=ts-refclk:ptp=IEEE1588-2008:" << gm << ":127\r\na=mediaclk:direct=0\r\n";
    return s.str();
}

std::string example_audio_sdp(int channels, const std::string& channel_order, const std::string& address, int port,
                              const std::string& gm, double ptime_ms) {
    std::ostringstream s;
    s << "v=0\r\no=- 2 0 IN IP4 192.168.10.20\r\ns=DeckLink IP audio\r\nt=0 0\r\n"
      << "m=audio " << port << " RTP/AVP 97\r\nc=IN IP4 " << address << "/64\r\n"
      << "a=source-filter: incl IN IP4 " << address << " 192.168.10.20\r\n"
      << "a=rtpmap:97 L24/48000/" << channels << "\r\n";
    if (!channel_order.empty()) s << "a=fmtp:97 channel-order=" << channel_order << "\r\n";
    s << "a=ptime:" << fmt(ptime_ms, 3) << "\r\n"
      << "a=ts-refclk:ptp=IEEE1588-2008:" << gm << ":127\r\na=mediaclk:direct=0\r\n";
    return s.str();
}

}  // namespace valid::st2110

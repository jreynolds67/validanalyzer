// ST 2110 diagnostics line (build plan item 10): SDP parsing, the audio
// flow layout, PTP state, the status JSON, and the mock card pretending to
// be a DeckLink IP card.
#include "valid/decklink/capture.hpp"
#include "valid/decklink/mock.hpp"
#include "valid/json.hpp"
#include "valid/st2110.hpp"

#include <cstdio>
#include <string>

using namespace valid;

namespace {
int failures = 0;
void expect(bool ok, const std::string& what) {
    std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) ++failures;
}
bool has(const std::string& s, const std::string& part) { return s.find(part) != std::string::npos; }

const std::string kGm = "08-00-11-FF-FE-21-E4-74";

void test_channel_order() {
    std::printf("channel order\n");
    const auto g = st2110::parse_channel_order("SMPTE2110.(51,ST,ST,ST,ST,ST)");
    int n = 0;
    for (const auto& x : g) n += x.channels;
    expect(g.size() == 6 && g[0].channels == 6 && g[0].name == "5.1" && n == 16, "51 + 5 x ST = 16 channels");
    expect(st2110::compact_order(g) == "51,ST\xC3\x97" "5", "compact: 51,ST x5");
    expect(st2110::channel_map(g) == "1-6 51, 7-16 ST\xC3\x97" "5", "channel map from 1");
    expect(st2110::channel_map(g, 17) == "17-22 51, 23-32 ST\xC3\x97" "5", "channel map from 17");
    const auto u = st2110::parse_channel_order("SMPTE2110.(M,DM,U04,SGRP,71,222,LtRt)");
    expect(u.size() == 7 && u[0].channels == 1 && u[1].channels == 2 && u[2].channels == 4 && u[3].channels == 4 &&
               u[4].channels == 8 && u[5].channels == 24 && u[6].channels == 2,
           "every ST 2110-30 symbol sized");
    expect(st2110::parse_channel_order("SMPTE2110.(XX)")[0].channels == 0, "unknown symbol has no size");
    expect(st2110::parse_channel_order("AES67.(ST)").empty(), "another convention is not read");
    expect(st2110::parse_channel_order("").empty(), "empty");
}

void test_parse() {
    std::printf("SDP parsing\n");
    const auto a = st2110::parse_sdp(st2110::example_audio_sdp(16, "SMPTE2110.(ST,ST,ST,ST,ST,ST,ST,ST)", "239.10.1.2",
                                                               5004, kGm, 0.125));
    expect(a.size() == 1, "one audio section");
    if (a.size() == 1) {
        const auto& f = a[0];
        expect(f.type == st2110::FlowType::Audio && f.encoding == "L24" && f.clock_rate == 48000 && f.channels == 16,
               "L24/48000/16");
        expect(f.ptime_ms && *f.ptime_ms == 0.125, "ptime 0.125 ms");
        expect(f.address == "239.10.1.2" && f.port == 5004 && f.source == "192.168.10.20", "address, port, source");
        expect(f.ptp_grandmaster == kGm && f.ptp_domain && *f.ptp_domain == 127, "PTP grandmaster and domain from ts-refclk");
        expect(f.groups.size() == 8 && f.warnings.empty(), "8 stereo groups, no warnings");
    }

    // A third-party style SDP: LF line ends, session-level refclk and
    // connection, AM824 (ST 2110-31), no channel-order.
    const std::string other =
        "v=0\no=- 1443716955 1443716955 IN IP4 10.0.0.7\ns=Stagebox 1 MADI 1-8\nt=0 0\n"
        "a=ts-refclk:ptp=IEEE1588-2008:ac-de-48-ff-fe-00-00-01:0\nc=IN IP4 239.69.0.1/32\n"
        "m=audio 5004 RTP/AVP 98\ni=Desk outs\na=rtpmap:98 AM824/48000/2\na=ptime:1\na=mediaclk:direct=0\n";
    const auto b = st2110::parse_sdp(other);
    expect(b.size() == 1 && b[0].encoding == "AM824" && b[0].channels == 2 && b[0].address == "239.69.0.1" &&
               b[0].label == "Desk outs" && b[0].ptp_grandmaster == "ac-de-48-ff-fe-00-00-01" && b[0].ptp_domain == 0 &&
               b[0].groups.empty(),
           "AM824, session-level c= and ts-refclk, i= label");

    // Mismatched and malformed.
    const auto c = st2110::parse_sdp(
        "v=0\r\ns=x\r\nm=audio 5004 RTP/AVP 97\r\na=rtpmap:97 L24/48000/8\r\na=fmtp:97 channel-order=SMPTE2110.(ST,ST)\r\n");
    expect(c.size() == 1 && c[0].warnings.size() == 2 && has(c[0].warnings[0], "covers 4 ch but the flow carries 8") &&
               has(c[0].warnings[1], "ts-refclk"),
           "channel-order vs channel count, and a missing PTP reference, are warned");
    expect(st2110::parse_sdp("garbage\nmore garbage").empty(), "garbage gives no sections");
    expect(st2110::parse_sdp("m=audio\n")[0].channels == 0, "a bare m= line does not crash");

    // ST 2022-7: two legs folded into one flow.
    const std::string dup =
        "v=0\ns=red\nt=0 0\na=group:DUP primary secondary\n"
        "m=audio 5004 RTP/AVP 97\nc=IN IP4 239.1.1.1/64\na=rtpmap:97 L24/48000/8\na=ptime:1\n"
        "a=ts-refclk:ptp=IEEE1588-2008:" + kGm + ":127\na=mid:primary\n"
        "m=audio 5004 RTP/AVP 97\nc=IN IP4 239.2.1.1/64\na=rtpmap:97 L24/48000/8\na=ptime:1\n"
        "a=ts-refclk:ptp=IEEE1588-2008:" + kGm + ":127\na=mid:secondary\n";
    const auto d = st2110::parse_sdp(dup);
    expect(d.size() == 1 && d[0].redundant && d[0].address == "239.1.1.1", "2022-7 pair folded into its primary");

    const auto v = st2110::parse_sdp(st2110::example_video_sdp(1920, 1080, 60000, 1001, "239.10.1.1", 5004, kGm));
    expect(v.size() == 1 && v[0].type == st2110::FlowType::Video && v[0].width == 1920 && v[0].height == 1080 &&
               v[0].framerate == "60000/1001" && v[0].clock_rate == 90000,
           "video flow: 1920x1080 @ 60000/1001");
}

st2110::CardReport two_flows() {
    st2110::CardReport r;
    r.ip = true;
    r.ptp.available = true;
    r.ptp.locked = true;
    r.ptp.margin_ns = -25;
    r.ptp.loss_of_lock = 2;
    r.ptp.grandmaster = kGm;
    r.flows.push_back({0, true, st2110::FlowType::Video,
                       st2110::example_video_sdp(1920, 1080, 60000, 1001, "239.10.1.1", 5004, kGm)});
    r.flows.push_back({1, true, st2110::FlowType::Audio,
                       st2110::example_audio_sdp(8, "SMPTE2110.(ST,ST,ST,ST)", "239.10.1.2", 5004, kGm)});
    r.flows.push_back({2, true, st2110::FlowType::Audio,
                       st2110::example_audio_sdp(8, "SMPTE2110.(51,ST)", "239.10.1.3", 5004, kGm)});
    r.flows.push_back({3, false, st2110::FlowType::Audio,  // an output flow: not part of the input layout
                       st2110::example_audio_sdp(2, "", "239.10.2.2", 5004, kGm)});
    r.flows.push_back({4, true, st2110::FlowType::Ancillary, ""});
    return r;
}

void test_summary() {
    std::printf("diagnostics line\n");
    auto s = st2110::summarize(two_flows(), 16);
    std::printf("    text:   %s\n", s.text.c_str());
    expect(s.input == st2110::InputKind::Ip && s.audio.size() == 2 && s.audio_channels == 16, "two input audio flows, 16 ch");
    expect(s.audio[0].first_channel == 1 && s.audio[1].first_channel == 9, "second flow starts at channel 9");
    expect(s.text == "PTP locked \xC2\xB1" "25 ns \xC2\xB7 2 audio flows: 8 ch L24/48k 1 ms (ST\xC3\x97" "4) + 8 ch L24/48k 1 ms (51,ST)",
           "line: PTP lock and margin, then the flow layout");
    expect(has(s.detail, "grandmaster " + kGm) && has(s.detail, "ch 9-16") && has(s.detail, "9-14 51, 15-16 ST") &&
               has(s.detail, "2 loss-of-lock") && has(s.detail, "1920x1080 @ 60000/1001"),
           "detail: GM, channel numbers per flow, loss count, video");
    expect(s.warnings.empty(), "no warnings");

    auto r = two_flows();
    r.ptp.locked = false;
    r.ptp.grandmaster.clear();
    r.ptp.margin_ns.reset();
    s = st2110::summarize(r, 16);
    expect(s.text.rfind("PTP UNLOCKED \xC2\xB7 ", 0) == 0, "unlocked");

    r = two_flows();
    r.ptp.grandmaster = "00-00-00-FF-FE-00-00-01";
    s = st2110::summarize(r, 16);
    expect(s.warnings.size() == 2 && has(s.warnings[0], "stamped from PTP grandmaster") && has(s.text, "\xE2\x9A\xA0"),
           "audio stamped from another grandmaster is warned on the line");

    s = st2110::summarize(two_flows(), 12);
    expect(s.warnings.size() == 1 && has(s.warnings[0], "carry 16 ch; the reader captures 12"), "captured channel count mismatch");

    r = two_flows();
    r.flows[1].sdp = st2110::example_audio_sdp(8, "", "239.10.1.2", 5004, kGm);
    r.audio_channel_order = "SMPTE2110.(ST,ST,ST,ST)";
    s = st2110::summarize(r, 16);
    expect(s.audio[0].info.groups.size() == 4, "the card's channel order fills in a missing fmtp");

    r = two_flows();
    r.flows[2].sdp.clear();
    s = st2110::summarize(r, 0);
    expect(s.audio.size() == 2 && s.audio[1].info.channels == 0 && has(s.text, "? ch") && has(s.warnings[0], "no SDP yet"),
           "a flow with no SDP yet");

    st2110::CardReport sdi;
    s = st2110::summarize(sdi);
    expect(s.input == st2110::InputKind::Sdi && s.text == "SDI input (no 2110 flows or PTP)", "SDI card");
    s = st2110::no_input("loopback");
    expect(s.input == st2110::InputKind::None && s.text == "No 2110 input (loopback)", "no 2110 input (loopback)");

    const auto j = json::parse(st2110::to_json(st2110::summarize(two_flows(), 16)));
    const auto* p = j.find("ptp");
    const auto& fl = j.find("audio_flows")->as_array();
    expect(j.string("input") == "ip" && p && p->find("locked")->as_bool() && p->number("margin_ns") == -25 &&
               p->string("grandmaster") == kGm && fl.size() == 2 && fl[1].number("first_channel") == 9 &&
               fl[1].string("layout") == "51,ST" && j.find("video_flow")->number("width") == 1920,
           "status JSON parses and carries PTP, flows and video");
    const auto n = json::parse(st2110::to_json(st2110::no_input("loopback")));
    expect(n.string("input") == "none" && n.find("ptp")->find("margin_ns")->is_null() && n.find("video_flow")->is_null(),
           "no-input JSON");
}

void test_mock() {
    std::printf("mock card as an ST 2110 card\n");
    decklink::MockOptions mo;
    mo.realtime = true;
    auto card = std::make_shared<decklink::MockCard>(mo);
    expect(!card->ip_report().ip, "the mock is an SDI card by default");
    card->set_ip(decklink::MockIp{});
    std::atomic<bool> stop{false};
    decklink::CaptureOptions co;
    co.card = card;
    co.audio_channels = 16;
    co.stop = &stop;
    decklink::DeckLinkSource src(co);
    const auto r = src.ip_report();
    expect(r && r->ip && r->ptp.locked && r->ptp.margin_ns && r->flows.size() == 3, "the capture source forwards the card's report");
    if (r) {
        const auto s = st2110::summarize(*r, 16);
        std::printf("    text:   %s\n", s.text.c_str());
        expect(s.audio.size() == 1 && s.audio_channels == 16 && st2110::compact_order(s.audio[0].info.groups) == "ST\xC3\x97" "8" &&
                   s.video && s.video->width == 1920 && s.warnings.empty(),
               "one 16-channel ST x8 flow, 1080 video, no warnings");
    }
    decklink::MockIp off;
    off.ptp_locked = false;
    off.channel_order = "SMPTE2110.(51,ST,ST,ST,ST,ST)";
    card->set_ip(off);
    const auto s2 = st2110::summarize(*src.ip_report(), 16);
    expect(!s2.ptp.locked && !s2.ptp.margin_ns && has(s2.text, "PTP UNLOCKED") && has(s2.text, "(51,ST\xC3\x97" "5)"),
           "unlocked PTP and a configured channel order");
    stop = true;
}

}  // namespace

void test_same_stream() {
    const std::string a = st2110::example_video_sdp(1920, 1080, 60000, 1001, "239.10.1.1", 5004, kGm);
    std::string b = a;
    b.insert(b.find("\nm=") + 1, "s=another session\r\n");
    b += "a=ssrc:12345 cname:other\r\n";
    expect(st2110::same_stream(a, a), "an SDP is the same stream as itself");
    expect(st2110::same_stream(a, b), "a new session or SSRC is still the same stream");
    expect(!st2110::same_stream(a, st2110::example_video_sdp(1920, 1080, 60000, 1001, "239.10.1.2", 5004, kGm)),
           "another address is another stream");
    expect(!st2110::same_stream(a, st2110::example_video_sdp(1920, 1080, 60000, 1001, "239.10.1.1", 5006, kGm)),
           "another port is another stream");
    expect(!st2110::same_stream("", ""), "no SDP is no stream");
}

int main() {
    test_channel_order();
    test_parse();
    test_summary();
    test_mock();
    test_same_stream();
    std::printf(failures ? "%d FAILED\n" : "all passed\n", failures);
    return failures ? 1 : 0;
}

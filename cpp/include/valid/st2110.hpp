// ST 2110 diagnostics (build plan item 10): how the input's audio is laid
// out in flows, read from each flow's SDP, and the card's PTP state.
//
// Display only. Nothing here feeds a measurement: the reader still learns
// every offset from the signal (the blind rule). On SDI the nearest thing
// to an "embedding pattern" is the HANC layout; ST 2110 has no HANC, so the
// layout is the split of the audio into flows and each flow's ST 2110-30
// channel-order groups.
//
// The card reports raw facts (st2110::CardReport: PTP values and each flow's
// SDP text). summarize() turns them into a Status for the status JSON and
// the web UI's diagnostics line. Pure functions, no SDK types, so they are
// tested with SDP text alone.
#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace valid::st2110 {

// The card's PTP follower state (IDeckLinkStatus / IDeckLinkStatistics).
// The DeckLink IP HD Optical (Desktop Video 16.6) answers "not implemented"
// for the margin and the loss-of-lock count even while locked, so both stay
// empty there. The margin's unit is taken to be ns and has never been checked.
struct Ptp {
    bool available = false;              // the card has a PTP clock at all (an IP card)
    bool locked = false;                 // the card reports a grandmaster (SDK: no lock = no GM identity)
    std::optional<long long> margin_ns;  // PTP DPLL margin of error; + = our clock ahead of the GM
    std::optional<long long> loss_of_lock;  // the card's count of PTP loss-of-lock events
    std::string grandmaster;             // GM clock identity, e.g. "08-00-11-FF-FE-21-E4-74"
};

enum class FlowType { Video, Audio, Ancillary, Unknown };
const char* flow_type_name(FlowType t);

// One flow as the card lists it.
struct RawFlow {
    long long id = 0;
    bool input = true;        // receiver (capture) or sender (playout)
    FlowType type = FlowType::Unknown;
    std::string sdp;          // the flow's current SDP; empty if the card has none yet
};

// Everything a card reports, polled about once a second.
struct CardReport {
    bool ip = false;          // false: an SDI card (no flows, no PTP)
    Ptp ptp;
    std::vector<RawFlow> flows;
    // The card's own reading of the input audio channel-order
    // (bmdDeckLinkStatusEthernetAudioInputChannelOrder); a fallback when
    // the audio SDP has none.
    std::string audio_channel_order;
};

// ST 2110-30 channel-order group: "51" is six channels of 5.1, "ST" a pair,
// "U04" four undefined channels, and so on.
struct ChannelGroup {
    std::string symbol;
    int channels = 0;         // 0 if the symbol is not one ST 2110-30 defines
    std::string name;         // "5.1", "stereo", "mono", "undefined" ...
};

// One m= section of an SDP, the facts the diagnostics line uses.
struct FlowInfo {
    FlowType type = FlowType::Unknown;
    std::string media;        // "audio", "video" ...
    std::string label;        // s= or i= (the sender's name for it)
    std::string address;      // c= destination (multicast group), no TTL
    std::string source;       // a=source-filter sender address, if any
    int port = 0;
    std::string encoding;     // "L24", "L16", "AM824", "raw", "smpte291" ...
    int clock_rate = 0;       // 48000 for audio, 90000 for video
    int channels = 0;         // audio: from a=rtpmap
    std::optional<double> ptime_ms;      // audio packet time (a=ptime)
    std::string channel_order;            // the fmtp value as written
    std::vector<ChannelGroup> groups;     // parsed from channel_order
    std::string refclk;                   // a=ts-refclk value
    std::string ptp_grandmaster;          // from a=ts-refclk:ptp=IEEE1588-2008:<gm>:<domain>
    std::optional<int> ptp_domain;
    std::string mediaclk;                 // a=mediaclk value
    bool redundant = false;               // part of an ST 2022-7 a=group:DUP pair
    // Video only, from fmtp.
    int width = 0, height = 0;
    std::string framerate;    // "60000/1001"
    std::vector<std::string> warnings;    // sdp problems worth showing
};

// Parses an SDP into its media sections. An ST 2022-7 pair (a=group:DUP
// with two mids) is folded into one entry marked redundant. Never throws;
// a malformed line is skipped and noted in that section's warnings.
std::vector<FlowInfo> parse_sdp(std::string_view sdp);

// Two SDPs of one stream: the same sender, multicast address, port and kind
// of media, whatever else they say (its format, its RTP source number).
bool same_stream(std::string_view a, std::string_view b);

// Splits a channel-order value ("SMPTE2110.(51,ST,U02)") into groups.
// Returns an empty vector if the value has no SMPTE2110 convention.
std::vector<ChannelGroup> parse_channel_order(std::string_view value);
// "51,ST×5": the groups, runs of the same symbol counted.
std::string compact_order(const std::vector<ChannelGroup>& groups);
// "1-6 51, 7-16 ST×5": the groups placed on channel numbers, counting from
// `first_channel` (a second flow's channels follow the first's).
std::string channel_map(const std::vector<ChannelGroup>& groups, int first_channel = 1);

// What the diagnostics line shows.
enum class InputKind { None, Sdi, Ip };
const char* input_kind_name(InputKind k);

struct AudioFlowSummary {
    long long id = 0;
    FlowInfo info;
    int first_channel = 0;    // 1-based channel of the flow's first sample in the card's audio
};

struct Status {
    InputKind input = InputKind::None;
    std::string why;          // for None: "loopback", "file" ...
    Ptp ptp;
    std::vector<AudioFlowSummary> audio;    // input audio flows, in the card's order
    int audio_channels = 0;                 // sum over audio flows
    std::optional<FlowInfo> video;          // the input video flow, if any
    std::vector<std::string> warnings;      // layout problems (channel-order vs count, GM mismatch ...)
    std::string text;         // the one-line summary
    std::string detail;       // multi-line detail for a tooltip
};

// The display state for a non-card source (file, in-app loopback).
Status no_input(std::string why);
// The display state for a card's report. `captured_channels` is the channel
// count the reader asked the card for (0: unknown).
Status summarize(const CardReport& r, int captured_channels = 0);

// The status JSON object for /api/status and the log's status line.
std::string to_json(const Status& s);

// A plausible SDP for a flow, as a DeckLink IP card would publish it. The
// mock card uses these to pretend to be an ST 2110 card; tests use them as
// a fixture.
std::string example_video_sdp(int width, int height, int fps_num, int fps_den, const std::string& address,
                              int port, const std::string& gm);
std::string example_audio_sdp(int channels, const std::string& channel_order, const std::string& address, int port,
                              const std::string& gm, double ptime_ms = 1.0);

}  // namespace valid::st2110

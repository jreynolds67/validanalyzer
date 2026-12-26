// The Blackmagic DeckLink SDK binding (spec 5.2b): the only translation
// unit that includes SDK or COM headers. Implements decklink::Card for real
// hardware on Windows (MIDL-generated headers, COM), macOS (CFStringRef) and
// Linux (const char*). Built when VALID_DECKLINK is on.
//
// Written against SDK 16.6 (third_party/decklink) and in use on a DeckLink
// IP HD Optical with Desktop Video 16.6 on Windows since 2026-12-23. What
// that card does that the SDK manual does not say is in docs/FINDINGS.md 6.8
// to 6.16. The automatic tests have no card: they use MockCard, so a change
// here needs a run on the real one. An SDI card, macOS and Linux have not
// been tried with hardware.
#include "valid/decklink/card.hpp"
#include "valid/utc.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>
#include <timeapi.h>
#include "DeckLinkAPI_h.h"
using DLString = BSTR;
using DLBool = BOOL;
using DLInt = LONGLONG;
#elif defined(__APPLE__)
#include "DeckLinkAPI.h"
using DLString = CFStringRef;
using DLBool = bool;
using DLInt = int64_t;
#else
#include "DeckLinkAPI.h"
#include <cstdlib>
using DLString = const char*;
using DLBool = bool;
using DLInt = int64_t;
#endif

namespace valid::decklink {

namespace {

std::string take(DLString s) {
    if (!s) return {};
#if defined(_WIN32)
    const int n = WideCharToMultiByte(CP_UTF8, 0, s, -1, nullptr, 0, nullptr, nullptr);
    std::string out(n > 0 ? std::size_t(n - 1) : 0, '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, s, -1, out.data(), n, nullptr, nullptr);
    SysFreeString(s);
    return out;
#elif defined(__APPLE__)
    // SDPs run past any small fixed buffer: size it from the string.
    const CFIndex len = CFStringGetMaximumSizeForEncoding(CFStringGetLength(s), kCFStringEncodingUTF8) + 1;
    std::vector<char> buf(std::size_t(len > 0 ? len : 1), '\0');
    std::string out;
    if (CFStringGetCString(s, buf.data(), len, kCFStringEncodingUTF8)) out = buf.data();
    CFRelease(s);
    return out;
#else
    std::string out(s);
    std::free(const_cast<char*>(s));
    return out;
#endif
}

// A string for the SDK, freed with this.
struct SdkString {
    explicit SdkString(const std::string& t) {
#if defined(_WIN32)
        const int n = MultiByteToWideChar(CP_UTF8, 0, t.data(), int(t.size()), nullptr, 0);
        s = SysAllocStringLen(nullptr, UINT(n));
        if (s && n > 0) MultiByteToWideChar(CP_UTF8, 0, t.data(), int(t.size()), s, n);
#elif defined(__APPLE__)
        s = CFStringCreateWithCString(kCFAllocatorDefault, t.c_str(), kCFStringEncodingUTF8);
#else
        held = t;
        s = held.c_str();
#endif
    }
    ~SdkString() {
#if defined(_WIN32)
        SysFreeString(s);
#elif defined(__APPLE__)
        if (s) CFRelease(s);
#endif
    }
    SdkString(const SdkString&) = delete;
    SdkString& operator=(const SdkString&) = delete;
#if !defined(_WIN32) && !defined(__APPLE__)
    std::string held;
#endif
    DLString s = nullptr;
};

bool is_iunknown(REFIID iid) {
#if defined(_WIN32)
    return IsEqualIID(iid, IID_IUnknown) != 0;
#elif defined(__APPLE__)
    const CFUUIDBytes u = CFUUIDGetUUIDBytes(IUnknownUUID);
    return std::memcmp(&iid, &u, sizeof u) == 0;
#else
    const REFIID u = IID_IUnknown;
    return std::memcmp(&iid, &u, sizeof u) == 0;
#endif
}

std::string hr_text(HRESULT hr) {
    char b[32];
    std::snprintf(b, sizeof b, "0x%08lX", static_cast<unsigned long>(hr));
    return b;
}

void check(HRESULT hr, const std::string& what) {
    if (hr != S_OK) throw CardError(what + " failed (" + hr_text(hr) + ")");
}

// COM init on every thread that touches the SDK (Windows only, spec 5.2b):
// once per thread, released when the thread exits.
struct ComThread {
#if defined(_WIN32)
    ComThread() { ok = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)); }
    ~ComThread() { if (ok) CoUninitialize(); }
    bool ok = false;
#endif
};
void ensure_com() {
#if defined(_WIN32)
    thread_local ComThread t;
    (void)t;
#endif
}

// Minimal owning pointer for SDK interfaces.
template <class T>
struct Ref {
    T* p = nullptr;
    Ref() = default;
    explicit Ref(T* x) : p(x) {}
    Ref(const Ref&) = delete;
    Ref& operator=(const Ref&) = delete;
    Ref(Ref&& o) noexcept : p(o.p) { o.p = nullptr; }
    Ref& operator=(Ref&& o) noexcept { reset(); p = o.p; o.p = nullptr; return *this; }
    ~Ref() { reset(); }
    void reset() { if (p) p->Release(); p = nullptr; }
    T* operator->() const { return p; }
    T** out() { reset(); return &p; }
    explicit operator bool() const { return p != nullptr; }
};

template <class T>
Ref<T> query(IUnknown* from, REFIID iid) {
    Ref<T> r;
    if (from) from->QueryInterface(iid, reinterpret_cast<void**>(r.out()));
    return r;
}

Ref<IDeckLinkIterator> make_iterator() {
    Ref<IDeckLinkIterator> it;
#if defined(_WIN32)
    CoCreateInstance(CLSID_CDeckLinkIterator, nullptr, CLSCTX_ALL, IID_IDeckLinkIterator,
                     reinterpret_cast<void**>(it.out()));
#else
    it.p = CreateDeckLinkIteratorInstance();
#endif
    return it;
}

BMDDisplayMode bmd_mode(const Mode& m) {
    struct E { const char* name; BMDDisplayMode mode; };
    static const E table[] = {
        {"1080p59.94", bmdModeHD1080p5994}, {"1080p50", bmdModeHD1080p50},   {"1080p29.97", bmdModeHD1080p2997},
        {"1080p25", bmdModeHD1080p25},      {"1080p23.98", bmdModeHD1080p2398}, {"1080p24", bmdModeHD1080p24},
        {"720p59.94", bmdModeHD720p5994},   {"720p50", bmdModeHD720p50},
        {"1080i59.94", bmdModeHD1080i5994}, {"1080i50", bmdModeHD1080i50},
    };
    for (const auto& e : table)
        if (m.name == e.name) return e.mode;
    throw CardError("no DeckLink display mode for " + m.name);
}

DeviceInfo info_of(IDeckLink* dl, int index) {
    DeviceInfo d;
    d.id = std::to_string(index);
    DLString s = nullptr;
    if (dl->GetModelName(&s) == S_OK) d.model = take(s);
    s = nullptr;
    if (dl->GetDisplayName(&s) == S_OK) d.name = take(s);
    auto attrs = query<IDeckLinkProfileAttributes>(dl, IID_IDeckLinkProfileAttributes);
    if (attrs) {
        DLInt v = 0;
        if (attrs->GetInt(BMDDeckLinkVideoIOSupport, &v) == S_OK) {
            d.can_capture = (v & bmdDeviceSupportsCapture) != 0;
            d.can_playout = (v & bmdDeviceSupportsPlayback) != 0;
        }
        if (attrs->GetInt(BMDDeckLinkMaximumAudioChannels, &v) == S_OK) d.max_audio_channels = int(v);
        if (attrs->GetInt(BMDDeckLinkPersistentID, &v) == S_OK) d.persistent_id = std::to_string(v);
    }
    return d;
}

// ---------------------------------------------------------------- capture

// The SDK drops audio when its callback runs late: measured on the DeckLink
// IP HD Optical, a callback held up by a busy PC is followed about 1 ms later
// by a frame with no audio packet, and that audio never comes. So the SDK's
// callback thread runs ahead of the analysis threads. It only copies the
// frame and queues it, so it holds the processor briefly.
void prioritize_callback_thread() {
#if defined(_WIN32)
    static thread_local bool done = false;  // the SDK may change threads between starts
    if (done) return;
    done = true;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
#endif
}

struct Stream {
    Ref<IDeckLinkIPFlow> flow;
    std::string sdp;   // an output's own; for an input, of the stream routed to it
    bool sound = false;
};

// The picture and sound streams of a card's inputs or outputs. None for an
// SDI card.
void add_streams(IDeckLinkIPExtensions* ip, bool inputs, std::vector<Stream>& to) {
    Ref<IDeckLinkIPFlowIterator> it;
    if (!ip || ip->GetDeckLinkIPFlowIterator(it.out()) != S_OK || !it) return;
    for (Ref<IDeckLinkIPFlow> f; it->Next(f.out()) == S_OK && f;) {
        DLInt dir = 0, type = 0;
        auto attrs = query<IDeckLinkIPFlowAttributes>(f.p, IID_IDeckLinkIPFlowAttributes);
        if (!attrs || attrs->GetInt(bmdDeckLinkIPFlowDirection, &dir) != S_OK ||
            attrs->GetInt(bmdDeckLinkIPFlowType, &type) != S_OK ||
            dir != static_cast<DLInt>(inputs ? bmdDeckLinkIPFlowDirectionInput : bmdDeckLinkIPFlowDirectionOutput) ||
            (type != static_cast<DLInt>(bmdDeckLinkIPFlowTypeVideo) && type != static_cast<DLInt>(bmdDeckLinkIPFlowTypeAudio)))
            continue;
        Stream s;
        s.sound = type == static_cast<DLInt>(bmdDeckLinkIPFlowTypeAudio);
        DLString text = nullptr;
        if (inputs) {
            if (auto set = query<IDeckLinkIPFlowSetting>(f.p, IID_IDeckLinkIPFlowSetting))
                set->GetString(bmdDeckLinkIPFlowPeerSDP, &text);
        } else if (auto st = query<IDeckLinkIPFlowStatus>(f.p, IID_IDeckLinkIPFlowStatus)) {
            st->GetString(bmdDeckLinkIPFlowSDP, &text);
        }
        if (text) s.sdp = take(text);
        s.flow = std::move(f);
        to.push_back(std::move(s));
    }
}

// A few tries at once.
bool enable_flow(IDeckLinkIPFlow& f) {
    for (int i = 0; i < 3; ++i) {
        if (i) std::this_thread::sleep_for(std::chrono::milliseconds(20));
        if (f.Enable() == S_OK) return true;
    }
    return false;
}

class SdkInput final : public Input, public IDeckLinkInputCallback {
public:
    SdkInput(Ref<IDeckLinkInput> in, Ref<IDeckLinkStatistics> stats, Ref<IDeckLinkIPExtensions> ip)
        : in_(std::move(in)), stats_(std::move(stats)), ip_(std::move(ip)) {}
    ~SdkInput() override { stop(); }

    void remember(const Routes& r) override { before_ = r; }

    void start(const Mode& mode, int channels, CaptureHandler& handler) override {
        ensure_com();
        mode_ = mode;
        channels_ = channels;
        handler_ = &handler;
        connect_again();
        follow_own_output();
        const BMDDisplayMode dm = bmd_mode(mode);
        BMDDisplayMode actual = dm;  // an enum under MIDL: no int initializer
        DLBool supported = false;
        check(in_->DoesSupportVideoMode(bmdVideoConnectionUnspecified, dm, bmdFormat10BitYUV, bmdNoVideoInputConversion,
                                        bmdSupportedVideoModeDefault, &actual, &supported),
              "DoesSupportVideoMode");
        if (!supported) throw CardError("card cannot capture " + mode.name + " as 10-bit YUV");
        check(in_->SetCallback(this), "SetCallback");
        // The card reports a source in another format; whoever listens then
        // opens the input again in that one (InputGroup::follow).
        check(in_->EnableVideoInput(dm, bmdFormat10BitYUV, bmdVideoInputEnableFormatDetection), "EnableVideoInput");
        running_ = true;   // stop() undoes it, also when the rest is refused
        try {
            check(in_->EnableAudioInput(bmdAudioSampleRate48kHz, bmdAudioSampleType32bitInteger, uint32_t(channels)),
                  "EnableAudioInput (" + std::to_string(channels) + " ch)");
            if (stats_) {
                DLInt v = 0;
                ptp_ok_ = stats_->GetInt(bmdDeckLinkStatisticPTPLossOfLock, &v) == S_OK;
                ptp_losses_ = v;
            }
            check(in_->StartStreams(), "StartStreams");
        } catch (const CardError&) {
            stop();
            throw;
        }
    }

    void stop() override {
        if (!running_) return;
        ensure_com();
        running_ = false;
        in_->StopStreams();
        in_->DisableAudioInput();
        in_->DisableVideoInput();
        in_->SetCallback(nullptr);
    }

    // Sound only: the picture comes back in place by itself when the input is
    // reopened, and is gone for seconds when its stream is switched.
    bool can_restart_sound() const override { return bool(ip_); }
    bool restart_sound() override {
        Ref<IDeckLinkIPFlowIterator> it;
        if (!ip_) return false;
        ensure_com();
        check(ip_->GetDeckLinkIPFlowIterator(it.out()), "GetDeckLinkIPFlowIterator");
        bool any = false;
        std::erase_if(off_, [](const Off& o) { return o.sound; });   // tried again here
        for (Ref<IDeckLinkIPFlow> f; it && it->Next(f.out()) == S_OK && f;) {
            DLInt dir = 0, type = 0;
            auto attrs = query<IDeckLinkIPFlowAttributes>(f.p, IID_IDeckLinkIPFlowAttributes);
            if (!attrs || attrs->GetInt(bmdDeckLinkIPFlowDirection, &dir) != S_OK ||
                attrs->GetInt(bmdDeckLinkIPFlowType, &type) != S_OK || dir != DLInt(bmdDeckLinkIPFlowDirectionInput) ||
                type != DLInt(bmdDeckLinkIPFlowTypeAudio))
                continue;
            f->Disable();
            enable_or_wait(f, true);
            any = true;
        }
        off_count_ = off_.size();
        if (std::any_of(off_.begin(), off_.end(), [](const Off& o) { return o.sound; })) throw CardError("the card refused to switch the sound stream on again (IDeckLinkIPFlow::Enable)");
        return any;
    }

    bool streams_off() const override { return off_count_ > 0 || unconnected_; }
    bool switch_on() override {
        ensure_com();
        if (unconnected_) connect_again();
        std::erase_if(off_, [](Off& o) { return o.flow->Enable() == S_OK; });
        off_count_ = off_.size();
        return !streams_off();
    }

    // IUnknown: owned by this object, not reference counted by the SDK's calls.
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, LPVOID* ppv) override {
        if (!ppv) return E_POINTER;
        if (is_iunknown(iid)) { *ppv = static_cast<IUnknown*>(this); AddRef(); return S_OK; }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override { return --refs_; }

    HRESULT STDMETHODCALLTYPE VideoInputFormatChanged(BMDVideoInputFormatChangedEvents, IDeckLinkDisplayMode* dm,
                                                      BMDDetectedVideoInputFormatFlags flags) override {
        if (!dm || !handler_) return S_OK;
        const long w = dm->GetWidth(), h = dm->GetHeight();
        BMDTimeValue dur = 0;
        BMDTimeScale scale = 0;
        dm->GetFrameRate(&dur, &scale);
        const bool prog = dm->GetFieldDominance() == bmdProgressiveFrame;
        const Mode* known = match_mode(int(w), int(h), int(scale), int(dur), prog);
        DLString s = nullptr;
        std::string name = dm->GetName(&s) == S_OK ? take(s) : "unknown";
        if (flags & bmdDetectedVideoInputRGB444) name += " RGB";
        handler_->on_format_change(known, name);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE VideoInputFrameArrived(IDeckLinkVideoInputFrame* vf, IDeckLinkAudioInputPacket* ap) override {
        prioritize_callback_thread();
        if (!handler_ || !vf) return S_OK;
        CapturedFrame f;
        // First, before anything takes time: how long ago the card had the
        // whole frame. A card that does not say leaves host_ns at 0.
        BMDTimeValue hw = 0, in_frame = 0, per_frame = 0, stamp = 0, stamp_dur = 0;
        if (in_->GetHardwareReferenceClock(1000000, &hw, &in_frame, &per_frame) == S_OK) {
            const std::int64_t host = utc::system_ns();
            if (vf->GetHardwareReferenceTimestamp(1000000, &stamp, &stamp_dur) == S_OK) {
                f.host_ns = first_line_ns(host, (hw - stamp) * 1000, 1'000'000'000LL * mode_.fps_den / mode_.fps_num,
                                          ip_ ? kHeldFramesIp : 0);
                f.clock = {hw, hw - in_frame, stamp, host};
            }
        }
        f.width = int(vf->GetWidth());
        f.height = int(vf->GetHeight());
        f.row_bytes = vf->GetRowBytes();
        f.no_signal = (vf->GetFlags() & bmdFrameHasNoInputSource) != 0;
        f.timescale = mode_.fps_num;
        BMDTimeValue t = 0, d = 0;
        vf->GetStreamTime(&t, &d, f.timescale);
        f.time = t;
        f.duration = d;
        // ST 2110: the frame's 90 kHz RTP stamp, locked to PTP (transport
        // timing). The DeckLink IP HD Optical refuses it on every frame
        // (E_NOTIMPL, Desktop Video 16.6); kept for a driver that gives it.
        if (auto md = query<IDeckLinkVideoFrameMetadataExtensions>(vf, IID_IDeckLinkVideoFrameMetadataExtensions)) {
            DLInt rtp = 0;
            if (md->GetInt(bmdDeckLinkFrameMetadataInputRTPTimestamp, &rtp) == S_OK) {
                f.has_rtp = true;
                f.rtp90k = std::uint32_t(std::uint64_t(rtp) & 0xffffffffULL);
            }
        }
        f.sample_rate = 48000;
        f.audio_channels = channels_;
        void* abytes = nullptr;
        if (ap && ap->GetBytes(&abytes) == S_OK) {
            f.audio = static_cast<const std::int32_t*>(abytes);
            f.audio_frames = ap->GetSampleFrameCount();
            BMDTimeValue pt = 0;
            ap->GetPacketTime(&pt, 48000);
            f.audio_time = pt;
        }
        auto buf = query<IDeckLinkVideoBuffer>(vf, IID_IDeckLinkVideoBuffer);
        void* bytes = nullptr;
        const bool access = buf && buf->StartAccess(bmdBufferAccessRead) == S_OK;
        if (access) buf->GetBytes(&bytes);
        if (!bytes) {
            f.no_signal = true;
            static const std::uint8_t none[1] = {0};
            f.v210 = none;
            f.row_bytes = 0;
        } else {
            f.v210 = static_cast<const std::uint8_t*>(bytes);
        }
        handler_->on_frame(f);
        if (access) buf->EndAccess(bmdBufferAccessRead);

        // PTP lock (ST 2110): poll the loss-of-lock counter about once a second.
        // The DeckLink IP HD Optical does not implement it (st2110.hpp).
        if (ptp_ok_ && ++frames_since_poll_ >= 60) {
            frames_since_poll_ = 0;
            DLInt v = 0;
            if (stats_->GetInt(bmdDeckLinkStatisticPTPLossOfLock, &v) == S_OK && v > ptp_losses_) {
                ptp_losses_ = v;
                handler_->on_status("PTP lock lost (card loss-of-lock count " + std::to_string(v) + ")");
            }
        }
        return S_OK;
    }

private:
    // The streams of every channel of the card (outputs), or of this one (inputs).
    std::vector<Stream> streams(bool inputs) {
        std::vector<Stream> r;
        if (inputs) {
            add_streams(ip_.p, true, r);
        } else if (ip_) {
            auto it = make_iterator();
            for (Ref<IDeckLink> dl; it && it->Next(dl.out()) == S_OK;)
                add_streams(query<IDeckLinkIPExtensions>(dl.p, IID_IDeckLinkIPExtensions).p, false, r);
        }
        return r;
    }

    // Gives the input a stream's description and switches it on. False: the
    // card refused the description.
    bool connect(Stream& s, const std::string& sdp) {
        auto set = query<IDeckLinkIPFlowSetting>(s.flow.p, IID_IDeckLinkIPFlowSetting);
        if (!set) return false;
        s.flow->Disable();
        const SdkString text(sdp);
        const bool taken = set->SetString(bmdDeckLinkIPFlowPeerSDP, text.s) == S_OK;
        if (taken) {
            DLString back = nullptr;
            if (set->GetString(bmdDeckLinkIPFlowPeerSDP, &back) == S_OK && back) taken_[sdp] = take(back);
            s.sdp = sdp;
        }
        if (!s.sdp.empty()) enable_or_wait(s.flow, false);
        return taken;
    }

    // Measured on the DeckLink IP HD Optical: after a restart of Windows an
    // input is connected to nothing and off, and stays so (docs/FINDINGS.md 6.23).
    void connect_again() {
        const bool told = unconnected_;
        unconnected_ = false;
        if (!ip_ || before_ == Routes{}) return;
        std::vector<Stream> own;
        bool picture = false, sound = false;
        for (auto& s : streams(true)) {
            std::string sdp = s.sound ? before_.audio : before_.video;
            if (!s.sdp.empty() || sdp.empty()) continue;
            // Our own output's RTP source numbers are new ones by now.
            if (own.empty()) own = streams(false);
            for (const auto& out : own)
                if (st2110::same_stream(sdp, out.sdp)) sdp = out.sdp;
            if (connect(s, sdp)) (s.sound ? sound : picture) = true;
            else unconnected_ = true;
        }
        if (!handler_) return;
        if (picture || sound) handler_->on_status(connected_again(picture, sound));
        if (unconnected_ && !told) handler_->on_status(kNotConnectedAgain);
    }

    // An input that is fed by this card's own output: after a change of the
    // output's format its picture stream has a new RTP source number, and an
    // input still set to the old one stays without a signal (seen on the
    // DeckLink IP HD Optical). Gives it the stream's present description.
    void follow_own_output() {
        if (!ip_) return;
        auto in = streams(true);
        for (const auto& out : streams(false))
            for (auto& s : in) {
                // The card may give a description back in other words than it
                // was given: no reason to switch the stream every time.
                if (taken_[out.sdp] == s.sdp && !s.sdp.empty()) continue;
                if (!s.flow || s.sdp.empty() || s.sdp == out.sdp || !st2110::same_stream(s.sdp, out.sdp)) continue;
                if (!connect(s, out.sdp) && handler_)
                    handler_->on_status("the card refused the output's new stream description for this input");
            }
    }

    // One that is still off after a few tries waits for switch_on().
    void enable_or_wait(Ref<IDeckLinkIPFlow>& f, bool sound) {
        if (enable_flow(*f.p)) return;
        off_.push_back({std::move(f), sound});
        off_count_ = off_.size();
    }

    Ref<IDeckLinkInput> in_;
    Ref<IDeckLinkStatistics> stats_;
    struct Off {
        Ref<IDeckLinkIPFlow> flow;
        bool sound;
    };
    std::map<std::string, std::string> taken_;   // follow_own_output(): an output's description, and how this input gave it back
    std::vector<Off> off_;   // streams that should be on
    std::atomic<std::size_t> off_count_{0};
    Routes before_;                           // remember()
    std::atomic<bool> unconnected_{false};    // connect_again() was refused
    Ref<IDeckLinkIPExtensions> ip_;   // null: an SDI card
    Mode mode_;
    int channels_ = 0;
    CaptureHandler* handler_ = nullptr;
    bool running_ = false;
    std::atomic<ULONG> refs_{1};
    bool ptp_ok_ = false;
    DLInt ptp_losses_ = 0;
    int frames_since_poll_ = 0;
};

// ---------------------------------------------------------------- playout

class SdkOutput final : public Output, public IDeckLinkVideoOutputCallback, private TimedSender::Port {
public:
    SdkOutput(Ref<IDeckLinkOutput> out, Ref<IDeckLinkIPExtensions> ip) : out_(std::move(out)), streams_(std::move(ip)), ip_(bool(streams_)) {}
    ~SdkOutput() override {
        stop();
        ensure_com();
        sender_.reset();   // before the outputs close
        if (enabled_) {
            out_->SetScheduledFrameCompletionCallback(nullptr);
            out_->DisableAudioOutput();
            out_->DisableVideoOutput();
        }
    }

    void set_send_mode(SendMode m) override { send_mode_ = m; }
    int min_preroll() const override { return sender_ ? TimedSender::kMinPreroll : 1; }
    SendStats send_stats() override { return sender_ ? sender_->stats() : SendStats{}; }

    void enable(const Mode& mode, int channels) override {
        ensure_com();
        mode_ = mode;
        channels_ = channels;
        const BMDDisplayMode dm = bmd_mode(mode);
        BMDDisplayMode actual = dm;  // an enum under MIDL: no int initializer
        DLBool supported = false;
        check(out_->DoesSupportVideoMode(bmdVideoConnectionUnspecified, dm, bmdFormat10BitYUV, bmdNoVideoOutputConversion,
                                         bmdSupportedVideoModeDefault, &actual, &supported),
              "DoesSupportVideoMode");
        if (!supported) throw CardError("card cannot play " + mode.name + " as 10-bit YUV");
        if (ip_) run_other_format(dm);
        const auto timing = send_timing(mode.name);
        if (send_mode_ == SendMode::Timed && !timing)
            throw CardError("timed sending is not set up for " + mode.name);
        if (timing && (send_mode_ == SendMode::Timed || (send_mode_ == SendMode::Auto && ip_))) {
            open_timed();
            enabled_ = true;
            sender_ = std::make_unique<TimedSender>(
                static_cast<TimedSender::Port&>(*this), mode.fps_num, mode.fps_den, channels, *timing,
                [this](std::int64_t k, void* f, TimedSender::Result r) { sent(k, f, r); });
            return;
        }
        check(out_->SetScheduledFrameCompletionCallback(this), "SetScheduledFrameCompletionCallback");
        check(out_->EnableVideoOutput(dm, bmdVideoOutputFlagDefault), "EnableVideoOutput");
        check(out_->EnableAudioOutput(bmdAudioSampleRate48kHz, bmdAudioSampleType32bitInteger, uint32_t(channels),
                                      bmdAudioOutputStreamTimestamped),
              "EnableAudioOutput (" + std::to_string(channels) + " ch)");
        check(out_->BeginAudioPreroll(), "BeginAudioPreroll");
        enabled_ = true;
    }

    bool switch_on() override {
        ensure_com();
        std::vector<Stream> all;
        add_streams(streams_.p, false, all);
        bool on = true;
        for (auto& s : all) on = enable_flow(*s.flow.p) && on;
        return on;
    }

    void schedule_frame(const std::uint8_t* v210, long row_bytes, std::int64_t k) override {
        ensure_com();
        Ref<IDeckLinkMutableVideoFrame> f;
        if (sender_) {   // use sent frames again, oldest first
            std::lock_guard<std::mutex> lk(m_);
            if (spare_.size() > kSpareFrames) {
                f = std::move(spare_.front());
                spare_.erase(spare_.begin());
            }
        }
        if (!f)
            check(out_->CreateVideoFrame(int32_t(mode_.width), int32_t(mode_.height), int32_t(row_bytes),
                                         bmdFormat10BitYUV, bmdFrameFlagDefault, f.out()),
                  "CreateVideoFrame");
        auto buf = query<IDeckLinkVideoBuffer>(f.p, IID_IDeckLinkVideoBuffer);
        if (!buf) throw CardError("frame has no IDeckLinkVideoBuffer");
        check(buf->StartAccess(bmdBufferAccessWrite), "StartAccess");
        void* bytes = nullptr;
        buf->GetBytes(&bytes);
        if (bytes) std::memcpy(bytes, v210, std::size_t(row_bytes) * mode_.height);
        buf->EndAccess(bmdBufferAccessWrite);
        if (sender_) {
            sender_->push_frame(f.p, k);
            f.p = nullptr;   // sent() gets it back
            return;
        }
        {
            std::lock_guard<std::mutex> lk(m_);
            index_.push_back({f.p, k});
        }
        const HRESULT hr = out_->ScheduleVideoFrame(f.p, BMDTimeValue(k) * mode_.fps_den, mode_.fps_den, mode_.fps_num);
        if (hr != S_OK) {
            std::lock_guard<std::mutex> lk(m_);
            if (!index_.empty() && index_.back().frame == f.p) index_.pop_back();
            throw CardError("ScheduleVideoFrame(" + std::to_string(k) + ") failed (" + hr_text(hr) + ")");
        }
    }

    void schedule_audio(const std::int32_t* samples, long frames, std::int64_t first) override {
        ensure_com();
        if (sender_) {
            sender_->push_audio(samples, frames, first);
            return;
        }
        uint32_t written = 0;
        check(out_->ScheduleAudioSamples(const_cast<std::int32_t*>(samples), uint32_t(frames), BMDTimeValue(first),
                                         48000, &written),
              "ScheduleAudioSamples");
        if (written != uint32_t(frames))
            throw CardError("audio buffer full: " + std::to_string(written) + " of " + std::to_string(frames) +
                            " samples scheduled");
    }

    void start(std::int64_t first_frame) override {
        ensure_com();
        if (sender_) {   // starts at the first picture queued
            sender_->start();
            playing_ = true;
            return;
        }
        check(out_->EndAudioPreroll(), "EndAudioPreroll");
        check(out_->StartScheduledPlayback(BMDTimeValue(first_frame) * mode_.fps_den, mode_.fps_num, 1.0),
              "StartScheduledPlayback");
        playing_ = true;
    }

    void stop() override {
        if (!playing_) return;
        ensure_com();
        playing_ = false;
        if (sender_) {
            sender_->stop();
            return;
        }
        BMDTimeValue actual = 0;
        out_->StopScheduledPlayback(0, &actual, mode_.fps_num);
    }

    std::uint32_t buffered_frames() override {
        if (sender_) return sender_->queued_frames();
        uint32_t n = 0;
        out_->GetBufferedVideoFrameCount(&n);
        return n;
    }

    std::optional<double> stream_time_s() override {
        if (!playing_) return std::nullopt;
        if (sender_) return sender_->stream_time_s();
        ensure_com();
        BMDTimeValue t = 0;
        double speed = 0;
        if (out_->GetScheduledStreamTime(1000000000, &t, &speed) != S_OK || !(speed > 0) || t <= 0) return std::nullopt;
        return double(t) / 1e9;
    }

    void on_completion(CompletionFn cb) override {
        std::lock_guard<std::mutex> lk(m_);
        cb_ = std::move(cb);
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, LPVOID* ppv) override {
        if (!ppv) return E_POINTER;
        if (is_iunknown(iid)) { *ppv = static_cast<IUnknown*>(this); AddRef(); return S_OK; }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override { return --refs_; }

    HRESULT STDMETHODCALLTYPE ScheduledFrameCompleted(IDeckLinkVideoFrame* frame, BMDOutputFrameCompletionResult r) override {
        CompletionFn cb;
        std::int64_t k = -1;
        {
            std::lock_guard<std::mutex> lk(m_);
            for (auto it = index_.begin(); it != index_.end(); ++it)
                if (it->frame == frame) { k = it->k; index_.erase(it); break; }
            cb = cb_;
        }
        Completion c = Completion::Displayed;
        if (r == bmdOutputFrameDisplayedLate) c = Completion::Late;
        else if (r == bmdOutputFrameDropped) c = Completion::Dropped;
        else if (r == bmdOutputFrameFlushed) c = Completion::Flushed;
        // ST 2110: the PTP time the frame started leaving (SDK 15.3+). The
        // DeckLink IP HD Optical refuses it too (E_FAIL, Desktop Video 16.6).
        std::optional<std::uint32_t> rtp;
        if (frame && c != Completion::Flushed && c != Completion::Dropped) {
            if (auto md = query<IDeckLinkVideoFrameMetadataExtensions>(frame, IID_IDeckLinkVideoFrameMetadataExtensions)) {
                DLInt v = 0;
                if (md->GetInt(bmdDeckLinkFrameMetadataOutputRTPTimestamp, &v) == S_OK)
                    rtp = static_cast<std::uint32_t>(static_cast<std::uint64_t>(v));
            }
        }
        if (cb) cb(k, c, rtp);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE ScheduledPlaybackHasStopped() override { return S_OK; }

private:
    // --- timed sending (timed_send.hpp) ---
    // Frames left alone after they were sent, in case the driver still
    // reads the last one.
    static constexpr std::size_t kSpareFrames = 3;

    // The ST 2110 card has been seen sending sound 28 ms late through every
    // new start of its output, until the output had run in another format
    // (docs/FINDINGS.md 6.10). So every launch begins with a second of black
    // and silence in one. Best effort: what the card refuses here it refuses
    // again, with a reason, in enable().
    void run_other_format(BMDDisplayMode wanted) {
        const BMDDisplayMode other = wanted == bmdModeHD1080i5994 ? bmdModeHD1080p2997 : bmdModeHD1080i5994;
        constexpr int kW = 1920, kH = 1080, kFrames = 30;
        constexpr BMDTimeValue kDur = 1001;
        constexpr BMDTimeScale kScale = 30000;
        constexpr uint32_t kSamples = 48000;
        const int32_t row = int32_t(v210_row_bytes(kW));
        Ref<IDeckLinkMutableVideoFrame> f;
        if (out_->CreateVideoFrame(kW, kH, row, bmdFormat10BitYUV, bmdFrameFlagDefault, f.out()) != S_OK) return;
        {
            auto buf = query<IDeckLinkVideoBuffer>(f.p, IID_IDeckLinkVideoBuffer);
            void* bytes = nullptr;
            if (!buf || buf->StartAccess(bmdBufferAccessWrite) != S_OK) return;
            buf->GetBytes(&bytes);
            if (bytes) {   // black: Y 64, Cb and Cr 512
                auto* w = static_cast<std::uint32_t*>(bytes);
                for (std::size_t i = 0; i < std::size_t(row) / 4 * kH; ++i)
                    w[i] = i % 2 == 0 ? (512u | 64u << 10 | 512u << 20) : (64u | 512u << 10 | 64u << 20);
            }
            buf->EndAccess(bmdBufferAccessWrite);
        }
        if (out_->EnableVideoOutput(other, bmdVideoOutputFlagDefault) != S_OK) return;
        if (out_->EnableAudioOutput(bmdAudioSampleRate48kHz, bmdAudioSampleType32bitInteger, uint32_t(channels_),
                                    bmdAudioOutputStreamTimestamped) == S_OK) {
            std::vector<std::int32_t> silence(std::size_t(kSamples) * std::size_t(channels_), 0);
            uint32_t done = 0;
            auto sound = [&] {
                uint32_t n = 0;
                if (done < kSamples &&
                    out_->ScheduleAudioSamples(silence.data(), kSamples - done, BMDTimeValue(done), 48000, &n) == S_OK)
                    done += n;
            };
            out_->BeginAudioPreroll();
            for (int k = 0; k < kFrames; ++k) out_->ScheduleVideoFrame(f.p, k * kDur, kDur, kScale);
            sound();
            out_->EndAudioPreroll();
            if (out_->StartScheduledPlayback(0, kScale, 1.0) == S_OK) {
                for (int i = 0; i < 10; ++i) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                    sound();
                }
                BMDTimeValue at = 0;
                out_->StopScheduledPlayback(0, &at, kScale);
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            out_->DisableAudioOutput();
        }
        out_->DisableVideoOutput();
    }

    void open_timed() {
        check(out_->EnableVideoOutput(bmd_mode(mode_), bmdVideoOutputFlagDefault), "EnableVideoOutput");
        check(out_->EnableAudioOutput(bmdAudioSampleRate48kHz, bmdAudioSampleType32bitInteger, uint32_t(channels_),
                                      bmdAudioOutputStreamContinuous),
              "EnableAudioOutput (" + std::to_string(channels_) + " ch)");
    }

    // The sender is done with a frame (its thread; stop()'s caller for Flushed).
    void sent(std::int64_t k, void* frame, TimedSender::Result r) {
        CompletionFn cb;
        {
            std::lock_guard<std::mutex> lk(m_);
            spare_.emplace_back(static_cast<IDeckLinkMutableVideoFrame*>(frame));
            cb = cb_;
        }
        const Completion c = r == TimedSender::Result::Sent      ? Completion::Displayed
                             : r == TimedSender::Result::Dropped ? Completion::Dropped
                                                                 : Completion::Flushed;
        if (cb) cb(k, c, std::nullopt);
    }

    void thread_started() override {
        ensure_com();
#if defined(_WIN32)
        // Sleeps must end within a millisecond or two of the slot.
        timeBeginPeriod(1);
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
#endif
    }
    void thread_ending() override {
#if defined(_WIN32)
        timeEndPeriod(1);
#endif
    }
    bool clock(TimedSender::Clock& c) override {
        BMDTimeValue now = 0, in_frame = 0, per_frame = 0;
        if (out_->GetHardwareReferenceClock(1000000, &now, &in_frame, &per_frame) != S_OK) return false;
        c.now_us = double(now);
        c.boundary_us = double(now - in_frame);
        return true;
    }
    void sleep_ms(int ms) override {
#if defined(_WIN32)
        Sleep(DWORD(ms));
#else
        std::this_thread::sleep_for(std::chrono::milliseconds(ms));
#endif
    }
    bool send(void* frame) override {
        return out_->DisplayVideoFrameSync(static_cast<IDeckLinkMutableVideoFrame*>(frame)) == S_OK;
    }
    std::uint32_t audio_buffered() override {
        uint32_t n = 0;
        out_->GetBufferedAudioSampleFrameCount(&n);
        return n;
    }
    std::uint32_t write_audio(const std::int32_t* samples, std::uint32_t frames) override {
        uint32_t n = 0;
        out_->WriteAudioSamplesSync(const_cast<std::int32_t*>(samples), frames, &n);
        return n;
    }
    bool reopen() override {
        out_->DisableAudioOutput();
        out_->DisableVideoOutput();
        try {
            open_timed();
        } catch (const CardError&) {
            return false;
        }
        return true;
    }

    // --- both ways ---
    struct Pending { IDeckLinkVideoFrame* frame; std::int64_t k; };
    Ref<IDeckLinkOutput> out_;
    Ref<IDeckLinkIPExtensions> streams_;   // null: an SDI card
    const bool ip_;               // an ST 2110 card
    SendMode send_mode_ = SendMode::Auto;
    Mode mode_;
    int channels_ = 0;
    bool enabled_ = false, playing_ = false;
    std::mutex m_;
    std::vector<Pending> index_;  // scheduled frames, by pointer (the SDK holds the reference)
    CompletionFn cb_;
    std::atomic<ULONG> refs_{1};
    std::vector<Ref<IDeckLinkMutableVideoFrame>> spare_;   // sent, to be used again
    std::unique_ptr<TimedSender> sender_;                  // null: scheduled playback
};

// ---------------------------------------------------------------- card

class SdkCard final : public Card {
public:
    SdkCard(Ref<IDeckLink> dl, DeviceInfo info) : dl_(std::move(dl)), info_(std::move(info)) {}
    DeviceInfo info() const override { return info_; }

    // ST 2110 diagnostics (SDK manual 2.4.15, 3.86): IDeckLinkIPExtensions
    // lists the flows, IDeckLinkStatus gives the PTP grandmaster (none = no
    // lock) and the input channel order, IDeckLinkStatistics the DPLL margin
    // of error and the loss-of-lock count. The lock and the flows have been
    // checked on the DeckLink IP HD Optical; it does not implement the last two.
    st2110::CardReport ip_report() override {
        st2110::CardReport r;
        ensure_com();
        auto ipx = query<IDeckLinkIPExtensions>(dl_.p, IID_IDeckLinkIPExtensions);
        if (!ipx) return r;  // an SDI card
        r.ip = true;
        auto status = query<IDeckLinkStatus>(dl_.p, IID_IDeckLinkStatus);
        auto stats = query<IDeckLinkStatistics>(dl_.p, IID_IDeckLinkStatistics);
        if (status) {
            DLString gm = nullptr;
            const HRESULT hr = status->GetString(bmdDeckLinkStatusEthernetPTPGrandmasterIdentity, &gm);
            const std::string g = gm ? take(gm) : std::string();
            r.ptp.available = hr == S_OK || hr == S_FALSE;
            r.ptp.locked = hr == S_OK && !g.empty();
            r.ptp.grandmaster = g;
            DLString order = nullptr;
            if (status->GetString(bmdDeckLinkStatusEthernetAudioInputChannelOrder, &order) == S_OK && order)
                r.audio_channel_order = take(order);
            else if (order)
                take(order);
        }
        if (stats) {
            DLInt v = 0;
            if (stats->GetInt(bmdDeckLinkStatisticPTPLossOfLock, &v) == S_OK) {
                r.ptp.available = true;
                r.ptp.loss_of_lock = static_cast<long long>(v);
            }
            if (r.ptp.locked && stats->GetInt(bmdDeckLinkStatisticPTPDPLLMarginOfError, &v) == S_OK)
                r.ptp.margin_ns = static_cast<long long>(v);
        }
        Ref<IDeckLinkIPFlowIterator> it;
        if (ipx->GetDeckLinkIPFlowIterator(it.out()) != S_OK || !it) return r;
        Ref<IDeckLinkIPFlow> flow;
        while (it->Next(flow.out()) == S_OK && flow) {
            st2110::RawFlow f;
            auto attrs = query<IDeckLinkIPFlowAttributes>(flow.p, IID_IDeckLinkIPFlowAttributes);
            if (attrs) {
                DLInt v = 0;
                if (attrs->GetInt(bmdDeckLinkIPFlowID, &v) == S_OK) f.id = static_cast<long long>(v);
                if (attrs->GetInt(bmdDeckLinkIPFlowDirection, &v) == S_OK)
                    f.input = v == static_cast<DLInt>(bmdDeckLinkIPFlowDirectionInput);
                if (attrs->GetInt(bmdDeckLinkIPFlowType, &v) == S_OK)
                    f.type = v == static_cast<DLInt>(bmdDeckLinkIPFlowTypeVideo)   ? st2110::FlowType::Video
                             : v == static_cast<DLInt>(bmdDeckLinkIPFlowTypeAudio) ? st2110::FlowType::Audio
                             : v == static_cast<DLInt>(bmdDeckLinkIPFlowTypeAncillary) ? st2110::FlowType::Ancillary
                                                                                      : st2110::FlowType::Unknown;
            }
            // An input's own SDP describes what this card sends (seen on the
            // DeckLink IP HD Optical); the stream routed to it is the peer's.
            // Empty while nothing is routed.
            if (f.input) {
                auto set = query<IDeckLinkIPFlowSetting>(flow.p, IID_IDeckLinkIPFlowSetting);
                DLString sdp = nullptr;
                if (set && set->GetString(bmdDeckLinkIPFlowPeerSDP, &sdp) == S_OK && sdp) f.sdp = take(sdp);
                else if (sdp) take(sdp);
            } else if (auto fs = query<IDeckLinkIPFlowStatus>(flow.p, IID_IDeckLinkIPFlowStatus)) {
                DLString sdp = nullptr;
                if (fs->GetString(bmdDeckLinkIPFlowSDP, &sdp) == S_OK && sdp) f.sdp = take(sdp);
                else if (sdp) take(sdp);
            }
            r.flows.push_back(std::move(f));
        }
        return r;
    }

    std::unique_ptr<Input> open_input() override {
        ensure_com();
        auto in = query<IDeckLinkInput>(dl_.p, IID_IDeckLinkInput);
        if (!in) throw CardError(info_.describe() + " has no capture interface");
        auto stats = query<IDeckLinkStatistics>(dl_.p, IID_IDeckLinkStatistics);
        return std::make_unique<SdkInput>(std::move(in), std::move(stats),
                                          query<IDeckLinkIPExtensions>(dl_.p, IID_IDeckLinkIPExtensions));
    }

    std::unique_ptr<Output> open_output() override {
        ensure_com();
        auto out = query<IDeckLinkOutput>(dl_.p, IID_IDeckLinkOutput);
        if (!out) throw CardError(info_.describe() + " has no playout interface");
        return std::make_unique<SdkOutput>(std::move(out), query<IDeckLinkIPExtensions>(dl_.p, IID_IDeckLinkIPExtensions));
    }

private:
    Ref<IDeckLink> dl_;
    DeviceInfo info_;
};

}  // namespace

bool sdk_compiled() { return true; }

std::vector<DeviceInfo> sdk_list_devices(std::string* why) {
    ensure_com();
    std::vector<DeviceInfo> out;
    auto it = make_iterator();
    if (!it) {
        if (why) *why = "no DeckLink driver found (install Blackmagic Desktop Video)";
        return out;
    }
    Ref<IDeckLink> dl;
    for (int i = 0; it->Next(dl.out()) == S_OK; ++i) out.push_back(info_of(dl.p, i));
    if (out.empty() && why) *why = "Desktop Video is installed but reports no DeckLink devices";
    return out;
}

std::shared_ptr<Card> sdk_open_card(int index) {
    ensure_com();
    auto it = make_iterator();
    if (!it) throw CardError("no DeckLink driver found (install Blackmagic Desktop Video)");
    Ref<IDeckLink> dl;
    for (int i = 0; it->Next(dl.out()) == S_OK; ++i)
        if (i == index) {
            DeviceInfo info = info_of(dl.p, i);
            return std::make_shared<SdkCard>(std::move(dl), std::move(info));
        }
    throw CardError("DeckLink device " + std::to_string(index) + " not found");
}

}  // namespace valid::decklink

#include "valid/genpanel.hpp"

#include "valid/json.hpp"

#include <chrono>
#include <filesystem>

namespace valid::genpanel {

namespace fs = std::filesystem;
using clk = std::chrono::steady_clock;

namespace {

constexpr auto kPoll = std::chrono::milliseconds(100);
constexpr double kFontRescanS = 5.0;

std::string json_list(const std::vector<std::string>& v) {
    std::string s = "[";
    for (const auto& x : v) {
        if (s.size() > 1) s += ',';
        s += json::quote(x);
    }
    return s + "]";
}

}  // namespace

Panel::Panel(Options opt, web::Server& web, Hooks hooks)
    : opt_(std::move(opt)), web_(web), hooks_(std::move(hooks)), offsets_(hooks_.initial_offsets), tones_(hooks_.initial_tones), voice_(hooks_.initial_voice), show_qr_(hooks_.initial_show_qr),
      circle_(hooks_.initial_circle), edge_markers_(hooks_.initial_edge_markers) {}

Panel::~Panel() { stop(); }

void Panel::start() {
    fonts_ = idents::font_list(opt_.fonts_dir);
    std::error_code ec;
    const bool saved = !opt_.text_file.empty() && fs::exists(opt_.text_file, ec);
    try {
        text_ = saved || !hooks_.initial_text ? idents::load(opt_.text_file, fonts_) : *hooks_.initial_text;
        // Saved text wins over whatever the live generator started with.
        if (saved && hooks_.live_text)
            hooks_.live_text(text_, text_.font.empty() ? std::string() : (fs::path(opt_.fonts_dir) / text_.font).string());
    } catch (const std::exception& e) {
        // Keep the bad file for the operator to inspect; the next save replaces it.
        text_ = idents::defaults();
        warning_ = std::string("saved generator text was not loaded: ") + e.what();
    }
    if (hooks_.layout)
        web_.set_generator_layout([this](const idents::Text& t) {
            return hooks_.layout(t, t.font.empty() ? std::string() : (fs::path(opt_.fonts_dir) / t.font).string());
        });
    publish();
    thread_ = std::thread([this] { loop(); });
}

void Panel::stop() {
    web_.set_generator_layout(nullptr);
    stop_ = true;
    if (thread_.joinable()) thread_.join();
}

idents::Offsets Panel::offsets() const {
    std::lock_guard<std::mutex> lk(mu_);
    return offsets_;
}

idents::Tones Panel::tones() const {
    std::lock_guard<std::mutex> lk(mu_);
    return tones_;
}

gen::VoiceConfig Panel::voice() const {
    std::lock_guard<std::mutex> lk(mu_);
    return voice_;
}

idents::Text Panel::text() const {
    std::lock_guard<std::mutex> lk(mu_);
    return text_;
}

std::string Panel::state_json() const {
    std::lock_guard<std::mutex> lk(mu_);
    std::string body = idents::to_json(text_);
    body.pop_back();  // reopen the object
    json::Object limits;
    limits.add("max_lines", static_cast<long long>(idents::kMaxLines))
        .add("max_text_bytes", static_cast<long long>(idents::kMaxTextBytes))
        .add("min_size", idents::kMinSize, 3).add("max_size", idents::kMaxSize, 3).add("max_pos", idents::kMaxPos, 3);
    json::Object extra;
    extra.add_raw("fonts", json_list(fonts_)).add("warning", warning_.empty() ? refused_ : warning_)
        .add_raw("limits", limits.str())
        .add_raw("offsets", idents::to_json(offsets_)).add_raw("tones", idents::to_json(tones_))
        .add_raw("tone_names", json_list(idents::tone_names())).add("live_tones", static_cast<bool>(hooks_.live_tones)).add("live", hooks_.live_name)
        .add("show_qr", show_qr_).add("live_qr", static_cast<bool>(hooks_.live_qr))
        .add("circle", circle_).add("edge_markers", edge_markers_).add("live_picture", static_cast<bool>(hooks_.live_picture))
        .add_raw("voice", idents::to_json(voice_)).add("live_voice", static_cast<bool>(hooks_.live_voice));
    const std::string e = extra.str();
    return body + "," + e.substr(1);
}

void Panel::publish() { web_.set_generator_state(state_json()); }

// Through the measurement loop (web::Server::add_note), which logs it as
// an event like any other: JSON log, event history and browsers.
void Panel::event(const std::string& text) { web_.add_note(text); }

void Panel::loop() {
    auto next_scan = clk::now() + std::chrono::duration_cast<clk::duration>(std::chrono::duration<double>(kFontRescanS));
    while (!stop_.load()) {
        bool changed = false;
        for (const auto& a : web_.take_generator_actions()) {
            if (a.kind == web::GeneratorAction::Kind::Text) {
                try {
                    // Already validated by the server; parsed again against
                    // the font list as it is now.
                    idents::Text t = idents::parse(json::parse(a.text_json), idents::font_list(opt_.fonts_dir));
                    const std::string font = t.font.empty() ? std::string() : (fs::path(opt_.fonts_dir) / t.font).string();
                    if (hooks_.check_font && !font.empty()) hooks_.check_font(font);
                    idents::save(opt_.text_file, t);
                    if (hooks_.live_text) hooks_.live_text(t, font);
                    {
                        std::lock_guard<std::mutex> lk(mu_);
                        text_ = std::move(t);
                        warning_.clear();
                    }
                    event("generator text updated (" + a.peer + ")");
                } catch (const std::exception& e) {
                    std::lock_guard<std::mutex> lk(mu_);
                    warning_ = std::string("generator text not saved: ") + e.what();
                }
                changed = true;
            } else if (a.kind == web::GeneratorAction::Kind::Offsets) {
                try {
                    const idents::Offsets o = idents::parse_offsets(json::parse(a.text_json));
                    if (hooks_.live_offsets) hooks_.live_offsets(o);
                    {
                        std::lock_guard<std::mutex> lk(mu_);
                        offsets_ = o;
                    }
                    event(std::string("generator offsets ") + (o.active() ? "set" : "cleared") + " (" + a.peer + ")");
                } catch (const std::exception& e) {
                    std::lock_guard<std::mutex> lk(mu_);
                    warning_ = std::string("generator offsets not applied: ") + e.what();
                }
                changed = true;
            } else if (a.kind == web::GeneratorAction::Kind::Tones) {
                try {
                    const idents::Tones t = idents::parse_tones(json::parse(a.text_json));
                    if (hooks_.live_tones) hooks_.live_tones(t);
                    {
                        std::lock_guard<std::mutex> lk(mu_);
                        tones_ = t;
                    }
                    event("generator tones set (" + a.peer + ")");
                } catch (const std::exception& e) {
                    std::lock_guard<std::mutex> lk(mu_);
                    warning_ = std::string("generator tones not applied: ") + e.what();
                }
                changed = true;
            } else if (a.kind == web::GeneratorAction::Kind::Voice) {
                try {
                    const gen::VoiceConfig v = idents::parse_voice(json::parse(a.text_json));
                    if (hooks_.live_voice) hooks_.live_voice(v);
                    {
                        std::lock_guard<std::mutex> lk(mu_);
                        voice_ = v;
                    }
                    event(std::string("generator voice idents ") + (v.enabled ? "on" : "off") + " (" + a.peer + ")");
                } catch (const std::exception& e) {
                    std::lock_guard<std::mutex> lk(mu_);
                    warning_ = std::string("generator voice idents not applied: ") + e.what();
                }
                changed = true;
            } else if (a.kind == web::GeneratorAction::Kind::Qr) {
                try {
                    const auto v = json::parse(a.text_json);
                    const bool show = v.find("show")->as_bool();
                    if (hooks_.live_qr) hooks_.live_qr(show);
                    {
                        std::lock_guard<std::mutex> lk(mu_);
                        show_qr_ = show;
                    }
                    event(std::string("generator QR code ") + (show ? "shown" : "hidden") + " (" + a.peer + ")");
                } catch (const std::exception& e) {
                    std::lock_guard<std::mutex> lk(mu_);
                    warning_ = std::string("generator QR setting not applied: ") + e.what();
                }
                changed = true;
            } else if (a.kind == web::GeneratorAction::Kind::Picture) {
                try {
                    // Normalised by the server: both fields present.
                    const auto v = json::parse(a.text_json);
                    const std::string circle = v.find("circle")->as_string();
                    const bool edges = v.find("edge_markers")->as_bool();
                    if (hooks_.live_picture) hooks_.live_picture(circle, edges);
                    {
                        std::lock_guard<std::mutex> lk(mu_);
                        circle_ = circle;
                        edge_markers_ = edges;
                    }
                    event("generator circle " + circle + ", edge markers " + (edges ? "on" : "off") + " (" + a.peer + ")");
                } catch (const std::exception& e) {
                    std::lock_guard<std::mutex> lk(mu_);
                    warning_ = std::string("generator picture setting not applied: ") + e.what();
                }
                changed = true;
            }
        }
        if (hooks_.live_error) {
            std::string e = hooks_.live_error();
            if (!e.empty()) e = "the generator refused the last change and keeps its old settings: " + e;
            std::unique_lock<std::mutex> lk(mu_);
            if (e != refused_) {
                refused_ = e;
                changed = true;
                lk.unlock();
                if (!e.empty()) event(e);
            }
        }
        if (clk::now() >= next_scan) {
            auto f = idents::font_list(opt_.fonts_dir);
            std::lock_guard<std::mutex> lk(mu_);
            if (f != fonts_) { fonts_ = std::move(f); changed = true; }
            next_scan = clk::now() + std::chrono::duration_cast<clk::duration>(std::chrono::duration<double>(kFontRescanS));
        }
        if (changed) publish();
        std::this_thread::sleep_for(kPoll);
    }
}

}  // namespace valid::genpanel

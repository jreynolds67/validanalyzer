// Generator panel (spec 15.6): applies what the web UI's generator editor
// sends, on its own thread, independent of the measurement loop.
//
//   - loads the saved ident text at start (idents::load) and serves it
//   - saves each accepted edit (atomically) and publishes the new state to
//     every open page, so two browsers never disagree
//   - keeps the keyed audio offsets (not saved: a restart is back to zero,
//     so offsets are never active by surprise)
//
// The panel does not know how a picture is made: the application supplies
// the hooks that apply the settings to a running generator (valid::gen,
// spec 15). Without one the text can still be edited and saved. Test files
// are made on the command line only (`valid generate`): rendering one beside
// the analyzer took the machine from it.
#pragma once

#include "valid/idents.hpp"
#include "valid/web.hpp"

#include <atomic>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace valid::genpanel {

struct Options {
    std::string text_file;               // where the ident text is saved
    std::string fonts_dir;               // fonts the operator may choose
};

// What the application connects the panel to. Every member is optional.
struct Hooks {
    // A running generator whose output the analyzer is reading (in-app
    // loopback, spec 15): saved text and keyed offsets are applied to it
    // live. The analyzer is never told -- it sees only the new signal.
    std::function<void(const idents::Text&, const std::string& font_path)> live_text;
    // Throws when the generator could not draw text with this font file;
    // asked before the text is saved.
    std::function<void(const std::string& font_path)> check_font;
    // Why the generator turned down the last change, which it finds out only
    // when it builds it ("" = it did not).
    std::function<std::string()> live_error;
    std::function<void(const idents::Offsets&)> live_offsets;
    std::function<void(const idents::Tones&)> live_tones;
    std::function<void(bool)> live_qr;  // show/hide the generator's QR code
    // Voice idents: applied to the live generator (if any).
    // Throws on a configuration the generator rejects.
    std::function<void(const gen::VoiceConfig&)> live_voice;
    gen::VoiceConfig initial_voice;
    bool initial_show_qr = true;
    // Circle mode ("off", "blits", "glits", "blank", "bounce") and edge
    // markers on the live generator.
    std::function<void(const std::string& circle, bool edge_markers)> live_picture;
    std::string initial_circle = "blits";
    bool initial_edge_markers = true;
    idents::Tones initial_tones = idents::default_tones();
    idents::Offsets initial_offsets;  // what the live generator starts with
    // Text to start from when nothing has been saved yet (e.g. what the live
    // generator is showing); idents::defaults() if unset.
    std::optional<idents::Text> initial_text;
    std::string live_name;            // shown on the page, e.g. "loopback input"
    // The generator's own rendering of draft text (font resolved to a path):
    // {"width": W, "height": H, "lines": [{"w","h","png"}]}, png = base64 of
    // the line box's glyph coverage. Thread-safe; called per preview update.
    std::function<std::string(const idents::Text&, const std::string& font_path)> layout;
};

class Panel {
public:
    Panel(Options opt, web::Server& web, Hooks hooks = {});
    ~Panel();
    Panel(const Panel&) = delete;
    Panel& operator=(const Panel&) = delete;

    void start();
    void stop();

    // For tests and the log: the current text.
    idents::Text text() const;
    idents::Offsets offsets() const;
    idents::Tones tones() const;
    gen::VoiceConfig voice() const;
    std::string state_json() const;

private:
    void loop();
    void publish();
    void event(const std::string& text);

    Options opt_;
    web::Server& web_;
    Hooks hooks_;
    std::thread thread_;
    std::atomic<bool> stop_{false};

    mutable std::mutex mu_;
    idents::Text text_;
    idents::Offsets offsets_;
    idents::Tones tones_;
    gen::VoiceConfig voice_;
    bool show_qr_ = true;
    std::string circle_ = "blits";
    bool edge_markers_ = true;
    std::vector<std::string> fonts_;
    std::string warning_;  // shown on the page, e.g. an unreadable saved file
    std::string refused_;  // hooks_.live_error(), shown when there is no warning_
};

}  // namespace valid::genpanel

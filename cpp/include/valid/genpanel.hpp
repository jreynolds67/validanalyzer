// Generator panel (spec 15.6): applies what the web UI's generator editor
// sends, on its own thread, independent of the measurement loop.
//
//   - loads the saved ident text at start (idents::load) and serves it
//   - saves each accepted edit (atomically) and publishes the new state to
//     every open page, so two browsers never disagree
//   - keeps the keyed audio offsets (not saved: a restart is back to zero,
//     so offsets are never active by surprise)
//   - renders on request: calls the Renderer on a worker thread with the
//     saved text and reports progress as "generator" and "event" messages
//
// The panel does not know how a picture is made: the application supplies
// the Renderer (valid::gen, spec 15). Until the generator drives a
// DeckLink output, "applying" the text means the next rendered file
// carries it. With no Renderer the text can still be edited and saved;
// the page shows rendering as unavailable.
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
    std::string output_dir = "renders";  // rendered files go here
};

// Writes a test-signal file at `output_path` with this text (font resolved
// to a path in fonts_dir) and these offsets. Runs on the panel's worker
// thread; should return promptly once `stop` is set. Returns "" on
// success, else the reason.
using Renderer = std::function<std::string(const idents::Text& text, const std::string& font_path,
                                           const idents::Offsets& offsets, const idents::Tones& tones,
                                           const std::string& output_path,
                                           const std::atomic<bool>& stop)>;

// What the application connects the panel to. Every member is optional.
struct Hooks {
    Renderer render;
    // A running generator whose output the analyzer is reading (in-app
    // loopback, spec 15): saved text and keyed offsets are applied to it
    // live. The analyzer is never told -- it sees only the new signal.
    std::function<void(const idents::Text&, const std::string& font_path)> live_text;
    std::function<void(const idents::Offsets&)> live_offsets;
    std::function<void(const idents::Tones&)> live_tones;
    std::function<void(bool)> live_qr;  // show/hide the generator's QR code
    // Voice idents: applied to the live generator (if any) and to renders.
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
    void start_render(const std::string& peer);

    Options opt_;
    web::Server& web_;
    Hooks hooks_;
    std::thread thread_, render_;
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
    // Render state, guarded by mu_.
    std::string render_state_ = "idle";  // idle | running | done | failed
    std::string render_output_, render_message_, render_started_, render_finished_;
    std::atomic<bool> rendering_{false};
};

}  // namespace valid::genpanel

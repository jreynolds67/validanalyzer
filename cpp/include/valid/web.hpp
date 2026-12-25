// Embedded web server for the operator UI (spec 9.1).
//
// Dependency-free HTTP/1.1 over plain sockets (POSIX or Winsock), one
// background thread, plus one per input that encodes its preview.
//
// With two inputs every browser picks the one it looks at: status, events,
// preview and Listen take ?input=N (1 is the default, and stands in for an
// input that does not exist). What is not about one input goes to everyone.
//
//   GET  /                   the UI page (compiled in, or from static_dir)
//   GET  /api/status         the latest display model (JSON)
//   GET  /api/events         Server-Sent Events: every published line, by type;
//                            "alive" {"status_age_s"} on opening and after 1 s
//                            of silence, so the page can tell a dead
//                            connection from an analyzer with nothing new
//   GET  /api/preview.mjpg   live preview (multipart color JPEG, latest frame only)
//   GET  /api/preview.stream the same parts as application/octet-stream (page fetch() reader)
//   GET  /api/preview.jpg    one preview frame (waits for the next frame)
//   GET  /api/listen.stream?l=CH&r=CH  the input audio of two channels (1-16;
//                            r=0: l on both sides; ?mix=all: odd channels left,
//                            even right) as raw 16-bit little-endian
//                            stereo PCM at X-Sample-Rate, for the page's Listen
//                            control. Monitoring only: never part of a measurement.
//   GET  /api/controls       the control descriptors and current values
//   POST /api/controls/<id>  operate a control: {"value": ...}
//   GET  /api/generator      generator ident text, fonts (spec 15.6)
//   PUT  /api/generator      replace the ident text: {"font": ..., "lines": [...]}
//   PUT  /api/generator/offsets  keyed audio offsets: {"global_ms", "channel_ms": [16]}
//   PUT  /api/generator/tones    tone per channel: {"tones": ["valid"|"L"|"R"|"C"|"LFE"|"Ls"|"Rs"|"L2".."Rs2", x16]}
//   PUT  /api/generator/qr       show the generator's QR code: {"show": true|false}
//   PUT  /api/generator/picture  circle mode and edge markers:
//                                {"circle": "off"|"blits"|"glits"|"blank"|"bounce",
//                                 "edge_markers": true|false}
//   PUT  /api/generator/voice    voice idents: idents::parse_voice() document
//   POST /api/generator/unlock   {"password"} -> {"token"}, sent as "Authorization: Bearer"
//                                with every generator request that changes something
//   POST /api/generator/lock     forget this browser's token
//   POST /api/generator/password {"password", "current"}: set (only on the appliance) or change it
//                                (the first one may bring "question" and "answer")
//   POST /api/generator/question {"question", "answer", "current"}: set the security question
//   POST /api/generator/reset    {"answer", "password"}: a new password for the right answer
//   POST /api/generator/layout   the generator's own rendering of draft text, per
//                                line: box size and glyph coverage (PNG), so the
//                                placement preview matches the output exactly
//   GET  /api/generator/fonts/<name>  a font file (fallback preview)
//   GET, PUT /api/labels      channel names in the readout: {"labels": [x16]}; PUT needs the
//                            generator password, with the generator off too
//   GET  /api/ui             page layout defaults: {"columns": {"hidden": [...], "source"}}
//   PUT  /api/ui             save the default hidden columns: {"columns": {"hidden": [...]}}
//   DELETE /api/ui           forget the saved default (back to web.columns, else all shown)
//
// The measurement thread only calls set_status(), publish(), offer_frame()
// and take_actions(), which copy under a mutex and return. A client that
// stops reading is disconnected (stalled or over its backlog cap); nothing
// ever waits on a browser.
//
// Preview: every input's picture is encoded all the time, whether anyone
// watches or not, so that opening the page never adds load beside the
// analyzer. Once per input, on a low-priority thread, whatever the number of
// viewers; a viewer still sending the previous frame skips this one. Size and
// rate are in the configuration only. offer_frame() costs one frame copy at
// the preview rate; the application asks its source for chroma only while
// preview_wants_color() is true, which is for the frames that are taken.
//
// Controls: the application declares controls (buttons, toggles, choices)
// with set_controls(); the page renders whatever is declared. A POST is
// validated here (kind, choice, access) and queued; the application drains
// the queue with take_actions() on its own thread and applies it there, so
// no handler ever runs on the server thread. The generator text works the
// same way: a PUT is validated here (idents::parse) and queued for the
// generator panel (genpanel.hpp), which saves it and publishes the new
// state. Access (spec 9.1): any browser that can reach the page may operate
// the controls and the other settings. Every POST must be Content-Type
// application/json and, when the browser sends an Origin, same-origin -- so
// another web site cannot drive the controls through an operator's browser.
// The channel names and the generator endpoints that change anything also need the generator
// password (generator_password_file),
// from every browser including one on the appliance. It keeps operators out
// of the generator settings; it is not meant to stop an attacker, so
// guesses are not limited.
#pragma once

#include "valid/idents.hpp"
#include "valid/video.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <map>
#include <mutex>
#include <stdexcept>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace valid::web {

struct Options {
    std::string host = "127.0.0.1";   // "0.0.0.0" for the plant network
    int port = 8080;                  // 0: any free port (tests)
    std::string static_dir;           // serve the page from here (development)
    int max_clients = 32;
    // An event-stream client is disconnected when its unsent backlog has not
    // moved for stall_s, or exceeds max_backlog_bytes. Its kernel send
    // buffer is capped (128 kB) so the cap is reached at about that size.
    std::size_t max_backlog_bytes = 8u << 20;
    double stall_s = 5.0;
    // A connection that has not sent a whole request within this is
    // closed: idle or stuck sockets (browser pre-connects, scanners) would
    // otherwise hold the connection slots for good.
    double request_timeout_s = 10.0;

    int inputs = 1;  // inputs a browser can choose from; each has its own preview

    bool preview = true;
    double preview_fps = 30.0;  // 0: no preview
    int preview_width = 1280;   // downscaled to at most this width
    int preview_quality = 70;   // JPEG quality 1..100
    int max_preview_clients = 16;
    int max_listeners = 16;

    bool controls = true;  // false: nothing can be changed from a browser

    // Generator ident text editor (spec 15.6). Off unless a generator panel
    // is attached; fonts are listed from, and served out of, fonts_dir.
    bool generator = false;
    std::string fonts_dir;
    // Holds the hash of the password that unlocks the generator settings
    // (written by the page). Empty: no password; the generator then follows
    // the controls' access rules.
    std::string generator_password_file;

    // Channel names (the readout's Label column): the config's, replaced by
    // the ones saved from the page in labels_file (empty: saving is refused).
    std::map<int, std::string> channel_labels;
    std::string labels_file;

    // Readout table columns (page layout). default_hidden_columns comes from
    // the config (web.columns.hidden); an operator can save another default
    // from the page, kept in ui_file (empty: saving is refused) so it
    // survives restarts and applies to every browser. Column keys are the
    // page's own; the server only checks they are short identifiers.
    std::vector<std::string> default_hidden_columns;
    std::string ui_file;

    // NTP servers (Settings > Clock): GET/PUT/DELETE /api/clock changes the
    // process clock's servers and keeps them in clock_file (empty: they
    // apply until restart only). DELETE goes back to the config's.
    std::string clock_file;
    std::string clock_config_primary, clock_config_fallback;
};

struct WebError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct Choice {
    std::string value, label;
};

struct Control {
    enum class Kind { Button, Toggle, Choice };
    std::string id;
    std::string label;
    Kind kind = Kind::Button;
    std::string group;            // section heading on the page
    std::string help;             // tooltip / one-line explanation
    std::string confirm;          // non-empty: the page asks this before sending
    std::vector<Choice> choices;  // Choice only
    std::string value;            // Toggle: "true"/"false"; Choice: one of choices; Button: ""
    bool enabled = true;
};

// One accepted generator request, for the generator panel to apply.
struct GeneratorAction {
    enum class Kind { Text, Offsets, Tones, Qr, Picture, Voice };
    Kind kind = Kind::Text;
    std::string text_json;  // Text / Offsets: validated, normalized idents::to_json()
    std::string peer;
};

// One accepted control operation, for the application to apply.
struct Action {
    std::string id, value;
    std::string peer;      // client address
};

const char* kind_name(Control::Kind k);

class Server {
public:
    explicit Server(Options opt);
    ~Server();
    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;

    // Binds and starts the server thread. Throws WebError if the address
    // cannot be bound.
    void start();
    void stop();
    int port() const { return port_; }
    std::string url() const;

    // Inputs are counted from 0 here. kAllInputs: for everyone.
    static constexpr int kAllInputs = -1;

    // The display model served at /api/status and sent to new event clients.
    void set_status(std::string json, int input = kAllInputs);
    // One event to every event-stream client watching `input`: `type` is the
    // SSE event name, `json` the data (one line).
    void publish(const std::string& type, const std::string& json, int input = kAllInputs);

    // Live preview: call with every frame, each input from one thread; cheap
    // unless due.
    void offer_frame(const video::Frame& f, double stream_t, int input = 0);
    long long preview_frames_encoded(int input = 0) const;
    // Listening: call with every audio packet (interleaved, `channels` per
    // sample). A no-op unless someone listens to this input.
    void offer_audio(std::span<const double> interleaved, int channels, int sample_rate, int input = 0);
    // Whether the source should attach chroma to its next frame
    // (source::Source::set_want_color): true when that frame is likely to be
    // taken for the preview. Call after offer_frame().
    bool preview_wants_color(int input = 0) const;

    // Replaces the application's controls. Publishes a "controls" event.
    void set_controls(std::vector<Control> controls);
    // Accepted operations since the last call, oldest first.
    std::vector<Action> take_actions();

    // The name of a 1-based channel; empty without one.
    std::string channel_label(int channel) const;

    // Generator: the full state served at GET /api/generator and sent as a
    // "generator" event (idents JSON plus "fonts").
    void set_generator_state(std::string json);
    std::vector<GeneratorAction> take_generator_actions();
    // Non-empty: generator offset and tone changes are refused (409) with
    // this reason (the built-in generator is calibrating itself).
    void set_generator_lock(std::string reason);
    // Operator notes from other threads (the generator editor): queued here
    // and taken by the measurement loop, which logs each one as an event
    // (JSON log, event history, browsers), so a reading that stepped
    // because the generator was changed can be explained later.
    void add_note(std::string text);
    std::vector<std::string> take_notes();
    // Renders draft text for the placement preview (JSON, see genpanel).
    // Called on the server thread: it must be thread-safe and quick (it is
    // a pure text rasterization of at most idents::kMaxLines short lines).
    using LayoutFn = std::function<std::string(const idents::Text&)>;
    void set_generator_layout(LayoutFn fn);

    int clients() const { return n_clients_.load(); }
    int preview_clients() const { return n_preview_.load(); }
    int listen_clients() const { return n_listen_.load(); }

private:
    std::string alive_event(int input);
    struct Client;
    void loop();
    void handle_request(Client& c);
    void handle_control(Client& c, const std::string& id, const std::string& body,
                        const std::string& content_type, const std::string& origin, const std::string& host);
    void handle_generator(Client& c, const std::string& method, const std::string& path, const std::string& body,
                          const std::string& content_type, const std::string& origin, const std::string& host,
                          const std::string& auth);
    // Access check shared by every request that changes something; on
    // refusal fills c.out and returns false.
    void handle_clock(Client& c, const std::string& method, const std::string& body, const std::string& content_type,
                      const std::string& origin, const std::string& host);
    void handle_ui(Client& c, const std::string& method, const std::string& body, const std::string& content_type,
                   const std::string& origin, const std::string& host);
    std::string ui_json(const Client* c);
    void load_ui();
    bool authorize(Client& c, const std::string& content_type, const std::string& origin, const std::string& host);
    std::string access_json() const;
    bool authorize_generator(Client& c, const std::string& content_type, const std::string& origin,
                             const std::string& host, const std::string& auth);
    std::string generator_access_json(const std::string& auth, bool on_appliance) const;
    bool generator_unlocked(const std::string& auth) const;
    void handle_generator_password(Client& c, const std::string& what, const std::string& body,
                                   const std::string& content_type, const std::string& origin, const std::string& host,
                                   const std::string& auth);
    void load_labels();
    void handle_labels(Client& c, const std::string& method, const std::string& body, const std::string& content_type,
                       const std::string& origin, const std::string& host, const std::string& auth);
    void load_generator_password();
    bool save_generator_password(const std::string& record, const std::string& question, const std::string& answer);
    std::string controls_json(const Client* c);
    struct Input;
    Input* input_at(int input) const;
    void encode_loop(Input& in);
    void send_previews(std::vector<Client>& clients, double now);
    void send_listen(std::vector<Client>& clients, double now, int input);
    void close_client(Client& c);

    Options opt_;
    int port_ = 0;
    std::intptr_t listen_ = -1;
    std::thread thread_;
    std::atomic<bool> running_{false};
    std::atomic<int> n_clients_{0};
    std::atomic<int> n_preview_{0};
    std::atomic<int> n_listen_{0};

    mutable std::mutex mu_;
    std::vector<std::unique_ptr<Input>> inputs_;  // fixed once constructed; status under mu_
    struct Pending {
        int input;  // kAllInputs, or the one it is about
        std::string msg;
    };
    std::deque<Pending> pending_;  // framed SSE messages not yet distributed
    // Server thread only: last /api/generator/layout per peer address, so
    // one viewer cannot keep the server thread rasterizing.
    std::map<std::string, double> layout_last_;
    // Generator password, server thread only once running: the stored hash
    // record (empty: none set yet), the unlocked browsers' tokens (lost on
    // a restart), and the security question with its answer's hash record
    // (empty until one is set).
    std::string gen_password_, gen_question_, gen_answer_;
    std::vector<std::string> gen_sessions_;
    std::vector<Control> controls_;
    std::vector<Action> actions_;
    std::string gen_state_ = "{}";
    std::vector<GeneratorAction> gen_actions_;
    std::string gen_lock_;
    std::vector<std::string> notes_;
    LayoutFn gen_layout_;
    std::mutex layout_mu_;  // held for a layout call (see set_generator_layout)
    bool ui_saved_ = false;                // ui_hidden_ came from ui_file
    std::vector<std::string> ui_hidden_;   // the current default hidden columns
};

// The page compiled into the binary.
extern const char* const kIndexHtml;

}  // namespace valid::web

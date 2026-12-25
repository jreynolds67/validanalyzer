// valid: the VALID lip-sync analyzer appliance (spec 9.3).
//
//   valid run --config <file.json>     the measurement service (JSON lines,
//                                      web UI if configured)
//   valid analyze <media> [options]    one recording through the live loop,
//                                      human-readable (bench work)
//   valid profiles [dir]               list source profiles
//   valid generate [options] <out>     render the VALID generator signal to
//                                      a file (spec 15)
//   valid devices                      list DeckLink devices (and the mock)
//   valid version
//
// Ctrl-C / SIGTERM stop `run` cleanly: the current state is logged and a
// stop line is written.

#include "valid/decklink/card.hpp"
#include "valid/gen/cli.hpp"
#include "valid/gen/loopback.hpp"
#include "valid/genbridge.hpp"
#include "valid/genpanel.hpp"
#include "valid/json.hpp"
#include "valid/logfile.hpp"
#include "valid/live.hpp"
#include "valid/profile.hpp"
#include "valid/service.hpp"
#include "valid/single_instance.hpp"
#include "valid/source.hpp"
#include "valid/utc.hpp"
#include "valid/web.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <memory>
#include <thread>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

using namespace valid;
namespace fs = std::filesystem;

namespace {

std::atomic<bool> g_stop{false};
extern "C" void on_signal(int) { g_stop.store(true); }

void usage(std::FILE* to) {
    std::fprintf(to,
                 "valid %s - VALID lip-sync analyzer\n\n"
                 "  valid run --config <file.json>\n"
                 "      Run the measurement service; JSON lines to stdout and/or the log file.\n"
                 "  valid analyze <media> [--profile <json> | --profile-dir <dir>] [--audio <file>]\n"
                 "                [--allow-mismatch] [--realtime] [--log]\n"
                 "      Run one recording through the live loop and print a summary.\n"
                 "      Default profile dir: docs/profiles.\n"
                 "  valid profiles [dir]\n"
                 "      List source profiles and the format each declares.\n"
                 "  valid generate [options] <output>\n"
                 "      Render the generator signal (tones, clock, crosshair, RP 198 background,\n"
                 "      ident text) to a file. See valid generate --help.\n"
                 "  valid devices\n"
                 "      List DeckLink devices for input.device / output.device.\n"
                 "  valid version\n",
                 service::kVersion);
}

int cmd_run(int argc, char** argv) {
    std::string config;
    for (int i = 0; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--config") && i + 1 < argc) config = argv[++i];
        else { std::fprintf(stderr, "valid run: unknown argument '%s'\n", argv[i]); return service::kUsage; }
    }
    if (config.empty()) { std::fprintf(stderr, "valid run: --config <file.json> is required\n"); return service::kUsage; }

    service::Config cfg;
    try {
        cfg = service::load_config(config);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "valid run: %s\n", e.what());
        return service::kUsage;
    }
    // Before anything is opened: the log file, port and card belong to the
    // copy that is running.
    const SingleInstance only;
    if (only.taken()) {
        std::fprintf(stderr, "valid run: VALID is already running on this PC, and only one copy can run at a time. "
                             "This one did not start; the running one is not affected.\n");
        return service::kRefused;
    }
    // One clock for the reader and the generator (QR timestamps).
    utc::start_process_clock(cfg.clock);

    std::vector<std::ostream*> out;
    std::unique_ptr<logfile::RotatingLog> file;
    if (!cfg.log_file.empty()) {
        logfile::Options lo;
        lo.path = cfg.log_file;
        lo.retention_days = cfg.log_retention_days;
        lo.max_bytes = static_cast<std::uint64_t>(cfg.log_max_file_mb * 1024.0 * 1024.0);
        file = std::make_unique<logfile::RotatingLog>(lo);
        if (!*file) { std::fprintf(stderr, "valid run: %s\n", file->error().c_str()); return service::kError; }
        out.push_back(file.get());
    }
    if (cfg.log_stdout) out.push_back(&std::cout);

    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
#ifdef SIGPIPE
    std::signal(SIGPIPE, SIG_IGN);  // a browser closing its connection is not an error
#endif

    std::unique_ptr<web::Server> web;
    if (cfg.web_enabled) {
        cfg.web.inputs = static_cast<int>(cfg.inputs.size());
        web = std::make_unique<web::Server>(cfg.web);
        try {
            web->start();
        } catch (const std::exception& e) {
            std::fprintf(stderr, "valid run: %s\n", e.what());
            return service::kError;
        }
        std::fprintf(stderr, "valid run: web UI at %s\n", web->url().c_str());
    }
    // Until the service runs: for pages opened from now on, and for those
    // already open.
    auto show = [&](const char* key, const std::string& text) {
        if (!web) return;
        json::Object st;
        st.add("type", "status").add("state", "NO_INPUT").add(key, text).add("source", "decklink");
        web->set_status(st.str());
        web->publish("status", st.str());
    };
    // One countdown through the whole start; the service takes it over.
    const double after_open_s = cfg.startup_reopen_s > 0 ? service::kOpenCardS + cfg.startup_reopen_s + service::kLaunchReadingsS : 0;
    // steady_clock counts from the PC start on Windows and Linux.
    for (int last = 0; !g_stop;) {
        const double up_s = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
        if (up_s >= cfg.startup_boot_wait_s) break;
        const int left = static_cast<int>(std::ceil(cfg.startup_boot_wait_s - up_s));
        if (left != last) {
            if (last == 0) {
                const std::string msg = "the PC has just started: opening the card in " + std::to_string(left) + " s";
                json::Object o;
                o.add("t", service::utc_now()).add("type", "event").add("text", msg);
                for (auto* os : out) { *os << o.str() << '\n'; os->flush(); }
                std::fprintf(stderr, "valid run: %s\n", msg.c_str());
            }
            show("booting", service::ready_in(left + after_open_s));
            last = left;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    if (g_stop) return service::kOk;
    // A DeckLink input that is missing or busy (a card not yet up after
    // boot, another app holding it) is retried every few seconds rather
    // than ending the service; the web UI shows NO_INPUT with the reason.
    // Any other input that cannot open is a configuration error.
    bool retry_input = false;
    for (const auto& in : cfg.inputs) retry_input = retry_input || in.type == "decklink";
    if (retry_input || cfg.output_enabled) show("booting", after_open_s > 0 ? service::ready_in(after_open_s) : "Opening the card");
    // Generator out (spec 15.3) first, so a loop through the card (or the
    // mock) has signal on the wire when capture starts. Declared before
    // the inputs, so capture stops first.
    std::unique_ptr<decklink::GeneratorOutput> output;
    try {
        output = service::open_output(cfg);
    } catch (const std::exception& e) {
        json::Object o;
        o.add("t", service::utc_now()).add("type", "error").add("message", e.what());
        for (auto* os : out) { *os << o.str() << '\n'; os->flush(); }
        std::fprintf(stderr, "valid run: %s\n", e.what());
        return service::kError;
    }
    if (output) std::fprintf(stderr, "valid run: generator out on %s\n", output->describe().c_str());
    // Every configured input (dual-input analysis: two at once).
    std::vector<std::unique_ptr<source::Source>> srcs;
    auto open_input = [&]() -> bool {
        std::string last;
        while (!g_stop) {
            try {
                srcs.clear();
                for (const auto& in : cfg.inputs) {
                    try {
                        srcs.push_back(service::open_source(in, &g_stop));
                    } catch (const std::exception& e) {
                        if (cfg.inputs.size() < 2) throw;
                        throw std::runtime_error("input " + std::to_string(in.index + 1) + ": " + e.what());
                    }
                }
                if (!last.empty()) {
                    json::Object o;
                    o.add("t", service::utc_now()).add("type", "event").add("text", "input opened");
                    for (auto* os : out) { *os << o.str() << '\n'; os->flush(); }
                }
                return true;
            } catch (const std::exception& e) {
                const std::string msg = std::string("input: ") + e.what();
                if (msg != last) {
                    json::Object o;
                    o.add("t", service::utc_now()).add("type", "error").add("message", msg);
                    for (auto* os : out) { *os << o.str() << '\n'; os->flush(); }
                    std::fprintf(stderr, "valid run: %s%s\n", msg.c_str(), retry_input ? "; retrying every 5 s" : "");
                    last = msg;
                }
                if (!retry_input) return false;
                for (int i = 0; i < 50 && !g_stop; ++i) {
                    if (i % 10 == 0) show("error", msg);   // the page calls 5 s without one stale
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                }
            }
        }
        return false;
    };
    if (!open_input()) return g_stop ? service::kOk : service::kError;
    // The web UI's generator editor (spec 15.6): its own thread, so it keeps
    // working whatever the measurement loop is doing. With the loopback
    // input or a generator output it drives that generator live; the
    // analyzer below still gets only frames and audio from the inputs. Declared
    // after the inputs and `output`, so it stops before either is destroyed.
    std::unique_ptr<genpanel::Panel> panel;
    if (web && cfg.panel_enabled) {
        gen::LiveGenerator* live = output ? static_cast<gen::LiveGenerator*>(output.get())
                                          : dynamic_cast<gen::LiveGenerator*>(srcs.front().get());
        gen::GeneratorConfig base;  // without a running one: the deployment format
        base.format = gen::find_format("1080p59.94");
        panel = std::make_unique<genpanel::Panel>(cfg.panel, *web, genbridge::hooks(base, live, cfg.panel.fonts_dir));
        panel->start();
    }
    auto views = [&] {
        std::vector<source::Source*> v;
        for (auto& s : srcs) v.push_back(s.get());
        return v;
    };
    auto sum = service::run(cfg, views(), out, g_stop, web.get(), output.get());
    // A DeckLink input that fails mid-run (card removed, driver restarted)
    // is re-opened and the reader restarted, so an unattended appliance
    // comes back without a supervisor. A refused profile is final.
    while (retry_input && !g_stop && sum.exit_code == service::kError) {
        std::fprintf(stderr, "valid run: %s; re-opening the input\n", sum.reason.c_str());
        srcs.clear();
        for (int i = 0; i < 50 && !g_stop; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        if (!open_input()) break;
        sum = service::run(cfg, views(), out, g_stop, web.get(), output.get());
    }
    if (g_stop && sum.exit_code == service::kError) sum.exit_code = service::kOk;
    if (sum.exit_code != service::kOk) std::fprintf(stderr, "valid run: %s\n", sum.reason.c_str());
    return sum.exit_code;
}

int cmd_analyze(int argc, char** argv) {
    std::string media, prof_path, prof_dir = "docs/profiles", audio;
    bool allow = false, realtime = false, log = false;
    for (int i = 0; i < argc; ++i) {
        const char* a = argv[i];
        if (!std::strcmp(a, "--profile") && i + 1 < argc) prof_path = argv[++i];
        else if (!std::strcmp(a, "--profile-dir") && i + 1 < argc) prof_dir = argv[++i];
        else if (!std::strcmp(a, "--audio") && i + 1 < argc) audio = argv[++i];
        else if (!std::strcmp(a, "--allow-mismatch")) allow = true;
        else if (!std::strcmp(a, "--realtime")) realtime = true;
        else if (!std::strcmp(a, "--log")) log = true;
        else if (a[0] != '-' && media.empty()) media = a;
        else { std::fprintf(stderr, "valid analyze: unknown argument '%s'\n", a); return service::kUsage; }
    }
    if (media.empty()) { std::fprintf(stderr, "valid analyze: no media file given\n"); return service::kUsage; }

    std::signal(SIGINT, on_signal);
    std::unique_ptr<source::FileSource> src;
    try {
        src = std::make_unique<source::FileSource>(source::FileOptions{media, audio, realtime, false, &g_stop});
    } catch (const std::exception& e) {
        std::fprintf(stderr, "valid analyze: %s\n", e.what());
        return service::kError;
    }
    const auto fmt = src->format();

    live::Config cfg;
    cfg.format = fmt;
    cfg.allow_profile_mismatch = allow;
    try {
        if (!prof_path.empty()) {
            cfg.profile = profile::load(prof_path);
        } else {
            std::vector<std::string> report;
            auto sel = profile::select(prof_dir, fmt, &report);
            if (!sel) {
                std::printf("input   %s\nno profile in '%s' matches:\n", fmt.describe().c_str(), prof_dir.c_str());
                for (const auto& r : report) std::printf("  %s\n", r.c_str());
                return service::kRefused;
            }
            cfg.profile = *sel;
        }
    } catch (const std::exception& e) {
        std::fprintf(stderr, "valid analyze: profile: %s\n", e.what());
        return service::kError;
    }
    std::printf("input   %s\n        %s\nprofile %s (%s)\n", fmt.describe().c_str(), src->describe().c_str(),
                cfg.profile.name.c_str(), cfg.profile.path.c_str());
    const auto chk = profile::check(cfg.profile, fmt);
    for (const auto& p : chk.problems) std::printf("  MISMATCH %s\n", p.c_str());
    if (!chk.ok && !allow) { std::printf("refused (--allow-mismatch for bench work)\n"); return service::kRefused; }

    live::Analyzer an(cfg);
    long long frames = 0;
    auto drain = [&] {
        for (const auto& e : an.take_events()) std::printf("  %8.3f s  %s\n", e.t_s, e.text.c_str());
        for (const auto& m : an.take_measurements())
            if (log)
                std::printf("  ch%-2d a %.6f v %.6f  cycle %+8.4f ms  median %+8.4f ms  %s\n", m.channel,
                            m.audio_epoch_s, m.video_epoch_s, m.delta_ms, m.headline_ms, analysis::status_name(m.status));
    };
    for (;;) {
        const auto u = src->next();
        if (u.kind == source::Unit::Kind::End) break;
        if (u.kind == source::Unit::Kind::Frame) { ++frames; an.push_frame(u.frame, u.t_s); }
        else if (u.kind == source::Unit::Kind::Audio) an.push_audio(u.audio, u.channels, u.t_s);
        else if (u.kind == source::Unit::Kind::Discontinuity) an.discontinuity(u.text, u.t_s);
        drain();
    }
    if (!g_stop.load()) an.flush();
    drain();

    const auto s = an.snapshot();
    std::printf("\n%lld frames; state %s%s; readings are raw (UNCAL: no K_cal applied)\n", frames,
                live::state_name(s.state), s.profile_overridden ? " (PROFILE OVERRIDDEN)" : "");
    if (s.geometry)
        std::printf("clock (%.2f, %.2f) r %.2f px = (%.5f, %.5f) r %.5f H", s.geometry->center_x, s.geometry->center_y,
                    s.geometry->ring_radius, (s.geometry->center_x + 0.5) / fmt.width,
                    (s.geometry->center_y + 0.5) / fmt.height, s.geometry->ring_radius / fmt.height);
    if (s.band) std::printf("; band %.0f-%.0f px", s.band->lo, s.band->hi);
    std::printf("; event angle %.4f (%s); hand rms %.3f deg; %lld discontinuities\n", s.event_angle_deg.value_or(NAN),
                s.event_angle_source.c_str(), s.hand_fit_rms_deg.value_or(NAN), s.discontinuities);
    std::printf("%-4s %-6s %9s %10s %10s %10s %8s %4s  %-9s %8s %4s %9s %8s\n", "ch", "leg", "f0 Hz", "median ms",
                "min ms", "max ms", "std ms", "n", "status", "coh smp", "pol", "car-edge", "phase");
    for (const auto& c : s.channels) {
        char coh[24] = "------";
        if (c.coherence_samples) std::snprintf(coh, sizeof coh, "%+.4f", *c.coherence_samples);
        std::printf("%-4d %-6s %9.3f %+10.4f %+10.4f %+10.4f %8.4f %4lld  %-9s %8s %4s %+9.3f %+8.2f\n", c.channel,
                    audio::leg_name(c.leg), c.f0_hz.value_or(NAN), c.headline_ms.value_or(NAN), c.min_ms.value_or(NAN),
                    c.max_ms.value_or(NAN), c.std_ms.value_or(NAN), c.n_total, analysis::status_name(c.status), coh,
                    c.inverted ? (*c.inverted ? "INV" : "ok") : "--", c.carrier_minus_edge_samples.value_or(NAN),
                    c.carrier_residual_deg.value_or(NAN));
    }
    if (s.coherence_ref.channel)
        std::printf("coherence reference ch%d%s%s\n", *s.coherence_ref.channel, s.coherence_ref.fallback ? " (fallback)" : "",
                    s.coherence_ref.warning.empty() ? "" : ("; " + s.coherence_ref.warning).c_str());
    return service::kOk;
}

int cmd_devices() {
    std::string why;
    const auto devs = decklink::list_devices(&why);
    std::printf("DeckLink SDK binding: %s\n", decklink::sdk_compiled() ? "built in" : "not in this build");
    if (!why.empty()) std::printf("  %s\n", why.c_str());
    for (const auto& d : devs) {
        std::printf("  %s\n", d.describe().c_str());
        if (!d.model.empty() && d.model != d.name) std::printf("      model %s\n", d.model.c_str());
    }
    std::printf("Use the id in brackets (or part of the name) as input.device / output.device.\n");
    return 0;
}

int cmd_profiles(int argc, char** argv) {
    const std::string dir = argc > 0 ? argv[0] : "docs/profiles";
    if (!fs::is_directory(dir)) { std::fprintf(stderr, "valid profiles: '%s' is not a directory\n", dir.c_str()); return service::kUsage; }
    std::vector<fs::path> files;
    for (const auto& e : fs::directory_iterator(dir))
        if (e.path().extension() == ".json") files.push_back(e.path());
    std::sort(files.begin(), files.end());
    for (const auto& f : files) {
        try {
            const auto p = profile::load(f.string());
            std::printf("%-28s %4dx%-4d @ %-8.4f %2d ch  %-10s  %s\n", f.filename().string().c_str(),
                        p.raster_width.value_or(0), p.raster_height.value_or(0), p.fps.value_or(0), p.channels,
                        p.verified ? "verified" : "UNVERIFIED", p.name.c_str());
        } catch (const std::exception& e) {
            std::printf("%-28s unreadable: %s\n", f.filename().string().c_str(), e.what());
        }
    }
    return service::kOk;
}

int dispatch(int argc, char** argv) {
    if (argc < 2) { usage(stderr); return service::kUsage; }
    const std::string cmd = argv[1];
    if (cmd == "run") return cmd_run(argc - 2, argv + 2);
    if (cmd == "analyze") return cmd_analyze(argc - 2, argv + 2);
    if (cmd == "profiles") return cmd_profiles(argc - 2, argv + 2);
    if (cmd == "devices") return cmd_devices();
    if (cmd == "generate") return gen::cli_main(argc - 2, argv + 2);
    if (cmd == "version" || cmd == "--version") { std::printf("valid %s\n", service::kVersion); return 0; }
    if (cmd == "help" || cmd == "--help" || cmd == "-h") { usage(stdout); return 0; }
    std::fprintf(stderr, "valid: unknown command '%s'\n\n", cmd.c_str());
    usage(stderr);
    return service::kUsage;
}

}  // namespace

// Anything not handled by a command (a decode error in `valid analyze`, a
// log directory that cannot be created) ends with a message and exit code,
// never std::terminate (a crash dialog on Windows).
int main(int argc, char** argv) {
    try {
        return dispatch(argc, argv);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "valid: %s\n", e.what());
    } catch (...) {
        std::fprintf(stderr, "valid: unknown error\n");
    }
    return service::kError;
}

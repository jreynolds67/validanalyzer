// Generator ident text (spec 15.6): the model, the web endpoints and the
// render path.
//
//   - parse() accepts a good document and refuses each kind of bad field
//     with a message naming the line; fonts must come from the folder
//   - save()/load() round-trip; a missing file gives the defaults; a font
//     removed since saving is dropped, not fatal
//   - HTTP: GET /api/generator serves the state; PUT is validated and
//     applied by the panel (saved, published as a "generator" event); a
//     PUT obeys the same access rules as the controls; fonts are served by
//     name only (no path tricks)
//   - offsets: validated (±2000 ms, 16 channels), applied to the live
//     generator, shown as active, not saved
//   - render: the renderer gets the saved text and the font's path on a
//     worker thread; a second render while one runs is refused (409); a
//     build with no renderer says so instead of hanging

#include "valid/genbridge.hpp"
#include "valid/genpanel.hpp"
#include "valid/idents.hpp"
#include "valid/json.hpp"
#include "valid/png.hpp"
#include "valid/web.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <mutex>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
int main() {
    std::printf("SKIP: the HTTP and process parts of this test are POSIX-only for now\n");
    return 0;
}
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

using namespace valid;
namespace fs = std::filesystem;

namespace {

int failures = 0;
void expect(bool ok, const std::string& what) {
    std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) ++failures;
}

bool throws_with(const std::string& doc, const std::vector<std::string>& fonts, const std::string& needle) {
    try {
        idents::parse(json::parse(doc), fonts);
    } catch (const idents::Invalid& e) {
        if (std::string(e.what()).find(needle) != std::string::npos) return true;
        std::printf("       (message was: %s)\n", e.what());
        return false;
    }
    return false;
}

std::string request(int port, const std::string& method, const std::string& path, const std::string& body = "",
                    const std::string& headers = "Host: 127.0.0.1\r\n") {
    const int s = ::socket(AF_INET, SOCK_STREAM, 0);
    timeval tv{3, 0};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(static_cast<unsigned short>(port));
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    ::connect(s, reinterpret_cast<sockaddr*>(&a), sizeof a);
    const std::string req = method + " " + path + " HTTP/1.1\r\n" + headers +
                            "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    ::send(s, req.data(), req.size(), 0);
    std::string out;
    char buf[4096];
    for (ssize_t n; (n = ::recv(s, buf, sizeof buf, 0)) > 0;) out.append(buf, static_cast<std::size_t>(n));
    ::close(s);
    return out;
}

int code_of(const std::string& r) { return r.size() > 12 ? std::atoi(r.c_str() + 9) : 0; }
std::string body_of(const std::string& r) {
    const auto p = r.find("\r\n\r\n");
    return p == std::string::npos ? std::string() : r.substr(p + 4);
}

template <class F>
bool wait_for(F ok, double s = 5.0) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(s);
    while (std::chrono::steady_clock::now() < end) {
        if (ok()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return ok();
}

std::string slurp(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(f)), {});
}

const char* kGood = R"({"font":"Test.ttf","lines":[
  {"text":"STUDIO 4 — ÉCLAIR","x":0.05,"y":0.05,"size":0.055,"color":"#ffcc00"},
  {"text":"a,b,c","x":0.5,"y":0.9,"size":0.04,"color":"#FFFFFF"}]})";

}  // namespace

int main() {
    const fs::path dir = fs::temp_directory_path() / ("valid_idents_" + std::to_string(::getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir / "fonts");
    std::ofstream(dir / "fonts" / "Test.ttf") << "not really a font";
    std::ofstream(dir / "fonts" / "readme.txt") << "ignored";
    std::ofstream(dir / "fonts" / ".hidden.ttf") << "ignored";
    const std::vector<std::string> fonts = idents::font_list((dir / "fonts").string());

    std::printf("model\n");
    expect(fonts == std::vector<std::string>{"Test.ttf"}, "font_list: font files only, no hidden files");
    idents::Text t = idents::parse(json::parse(kGood), fonts);
    expect(t.font == "Test.ttf" && t.lines.size() == 2 && t.lines[0].color == "#FFCC00" &&
               t.lines[0].text == "STUDIO 4 — ÉCLAIR" && t.lines[1].x == 0.5,
           "parse: good document, colour normalized, UTF-8 kept");
    expect(throws_with(R"({"font":"Nope.ttf","lines":[]})", fonts, "not in the fonts folder"), "unknown font refused");
    expect(throws_with(R"({"font":"../etc/passwd","lines":[]})", fonts, "not in the fonts folder"), "path as font refused");
    expect(throws_with(R"({"lines":[{"text":"","x":0,"y":0,"size":0.05,"color":"#FFFFFF"}]})", fonts, "line 1: text is empty"),
           "empty text refused");
    expect(throws_with(R"({"lines":[{"text":"a\nb","x":0,"y":0,"size":0.05,"color":"#FFFFFF"}]})", fonts, "one line"),
           "newline refused");
    expect(throws_with(R"({"lines":[{"text":"ok","x":1.5,"y":0,"size":0.05,"color":"#FFFFFF"}]})", fonts, "\"x\" must be between"),
           "x out of range refused");
    expect(throws_with(R"({"lines":[{"text":"ok","x":0,"y":0,"size":0.9,"color":"#FFFFFF"}]})", fonts, "\"size\" must be between"),
           "size out of range refused");
    expect(throws_with(R"({"lines":[{"text":"ok","x":0,"y":0,"size":0.05,"color":"red"}]})", fonts, "#RRGGBB"),
           "colour name refused");
    expect(throws_with(R"({"lines":[{"text":"ok","x":"0","y":0,"size":0.05,"color":"#FFFFFF"}]})", fonts, "must be a number"),
           "string number refused");
    std::string many = R"({"lines":[)";
    for (int i = 0; i < 9; ++i) many += std::string(i ? "," : "") + R"({"text":"x","x":0,"y":0,"size":0.05,"color":"#FFFFFF"})";
    expect(throws_with(many + "]}", fonts, "at most 8"), "too many lines refused");
    expect(throws_with(R"({"lines":[{"text":")" + std::string(121, 'a') + R"(","x":0,"y":0,"size":0.05,"color":"#FFFFFF"}]})",
                       fonts, "longer than"),
           "overlong text refused");
    expect(throws_with("{\"lines\":[{\"text\":\"\xC0\xAF\",\"x\":0,\"y\":0,\"size\":0.05,\"color\":\"#FFFFFF\"}]}", fonts, "printable"),
           "overlong UTF-8 refused");

    const std::string saved = (dir / "state" / "text.json").string();
    expect(idents::load(saved, fonts).lines.size() == idents::defaults().lines.size(), "load: missing file -> defaults");
    idents::save(saved, t);
    const auto back = idents::load(saved, fonts);
    expect(idents::to_json(back) == idents::to_json(t), "save/load round-trip");
    expect(idents::load(saved, {}).font.empty() && idents::load(saved, {}).lines.size() == 2,
           "load: a font removed since saving is dropped, the lines kept");

    std::printf("bridge\n");
    {
        const auto g = genbridge::to_gen(t);
        expect(g.size() == 2 && g[0].text == t.lines[0].text && g[0].r == 1.0 && std::abs(g[0].g - 0.8) < 1e-12 &&
                   g[0].b == 0.0 && g[1].x == 0.5,
               "to_gen: lines and #RRGGBB -> R'G'B' 0..1");
        gen::GeneratorConfig gc;
        gc.font_path = (dir / "fonts" / "Test.ttf").string();
        gc.text = g;
        const auto back2 = genbridge::text_of(gc, (dir / "fonts").string());
        expect(idents::to_json(back2) == idents::to_json(t), "text_of(to_gen(t)) == t, font by name");
        gc.font_path = "/somewhere/else/Test.ttf";
        expect(genbridge::text_of(gc, (dir / "fonts").string()).font.empty(), "font outside the fonts folder -> none");
        gen::AudioConfig ac;
        ac.global_offset_ms = 3;
        ac.channel_offset_ms[4] = 20;
        const auto o = genbridge::offsets_of(ac);
        expect(o.global_ms == 3 && o.channel_ms[4] == 20 && o.active(), "offsets_of");
        gen::AudioConfig ap;
        ap.carrier_shift_samples[2] = 1.2;
        const auto op = genbridge::offsets_of(ap);
        expect(op.phase_samples[2] == 1.2 && op.active(), "offsets_of: carrier phase shift alone is active");
        idents::Tones tn = idents::default_tones();
        tn[0] = "L"; tn[3] = "LFE"; tn[5] = "Rs";
        ac.tone = genbridge::to_gen(tn);
        expect(ac.tone[0] == gen::ToneRole::BlitsL && ac.tone[3] == gen::ToneRole::BlitsLFE &&
                   genbridge::tones_of(ac) == tn,
               "tones: names <-> gen::ToneRole round trip");
    }
    try {
        idents::parse_offsets(json::parse(R"({"global_ms":1500,"channel_ms":[0,0,0,0,800,0,0,0,0,0,0,0,0,0,0,0]})"));
        expect(false, "channel total beyond ±2000 ms refused");
    } catch (const idents::Invalid& e) {
        expect(std::string(e.what()).find("channel 5 totals") != std::string::npos, "channel total beyond ±2000 ms refused");
    }

    {
        const auto o = idents::parse_offsets(json::parse(
            R"({"global_ms":0,"channel_ms":[0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0],"phase_samples":[0,0,1.25,0,0,0,0,0,0,0,0,0,0,0,0,-0.5]})"));
        expect(o.phase_samples[2] == 1.25 && o.phase_samples[15] == -0.5 && o.active(), "phase_samples parsed");
        const auto back = idents::parse_offsets(json::parse(idents::to_json(o)));
        expect(back.phase_samples == o.phase_samples, "phase_samples round trip");
        expect(!idents::parse_offsets(json::parse(R"({"global_ms":0,"channel_ms":[0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0]})"))
                    .active(), "phase_samples optional");
        try {
            idents::parse_offsets(json::parse(
                R"({"global_ms":0,"channel_ms":[0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0],"phase_samples":[0,21,0,0,0,0,0,0,0,0,0,0,0,0,0,0]})"));
            expect(false, "phase beyond ±20 samples refused");
        } catch (const idents::Invalid& e) {
            expect(std::string(e.what()).find("channel 2") != std::string::npos, "phase beyond ±20 samples refused");
        }
    }

    {
        const std::uint8_t px[6] = {0, 128, 255, 1, 2, 3};
        const std::string p = png::encode_gray(px, 3, 2, 3);
        expect(p.rfind("\x89PNG\r\n\x1a\n", 0) == 0 && p.find("IHDR") == 12 && p.find("IEND") != std::string::npos,
               "png: signature, IHDR first, IEND");
        expect(png::base64("Man") == "TWFu" && png::base64("Ma") == "TWE=" && png::base64("M") == "TQ==", "base64");
    }

    std::printf("http\n");
    // A stand-in renderer: records what it was given and writes a file.
    std::mutex rmu;
    idents::Text rendered;
    std::string rendered_font;
    std::atomic<bool> slow{false};
    idents::Offsets rendered_offsets;
    idents::Tones rendered_tones;
    genpanel::Renderer fake = [&](const idents::Text& tx, const std::string& font, const idents::Offsets& offs,
                                  const idents::Tones& tones, const std::string& out,
                                  const std::atomic<bool>& stop) -> std::string {
        for (int i = 0; slow.load() && i < 50 && !stop.load(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(20));
        std::lock_guard<std::mutex> lk(rmu);
        rendered = tx;
        rendered_font = font;
        rendered_offsets = offs;
        rendered_tones = tones;
        std::ofstream(out) << "rendered";
        return tx.lines.empty() ? "nothing to draw" : "";
    };

    web::Options wo;
    wo.port = 0;
    wo.preview = false;
    wo.generator = true;
    wo.fonts_dir = (dir / "fonts").string();
    web::Server srv(wo);
    srv.start();
    const int port = srv.port();
    genpanel::Options go;
    go.text_file = (dir / "state" / "web.json").string();
    go.fonts_dir = wo.fonts_dir;
    go.output_dir = (dir / "renders").string();
    // A stand-in live generator: records what the panel applies to it.
    std::mutex lmu;
    idents::Text live_text;
    idents::Offsets live_offs;
    int live_offs_calls = 0;
    genpanel::Hooks hooks;
    hooks.render = fake;
    hooks.live_text = [&](const idents::Text& tx, const std::string&) { std::lock_guard<std::mutex> lk(lmu); live_text = tx; };
    hooks.live_offsets = [&](const idents::Offsets& o) { std::lock_guard<std::mutex> lk(lmu); live_offs = o; ++live_offs_calls; };
    idents::Tones live_tones = idents::default_tones();
    hooks.live_tones = [&](const idents::Tones& t) { std::lock_guard<std::mutex> lk(lmu); live_tones = t; };
    std::string live_circle = "blits";
    bool live_edges = true;
    hooks.live_picture = [&](const std::string& c, bool e) { std::lock_guard<std::mutex> lk(lmu); live_circle = c; live_edges = e; };
    hooks.live_name = "loopback input";
    hooks.layout = [](const idents::Text& tx, const std::string& font) {
        return "{\"width\":1920,\"height\":1080,\"n\":" + std::to_string(tx.lines.size()) + ",\"font\":" + json::quote(font) + "}";
    };
    genpanel::Panel panel(go, srv, hooks);
    panel.start();

    auto st = json::parse(body_of(request(port, "GET", "/api/generator")));
    expect(st.find("lines") && st.find("lines")->as_array().size() == idents::defaults().lines.size() &&
               st.find("fonts")->as_array().size() == 1 && st.find("access")->find("allowed")->as_bool(),
           "GET /api/generator: defaults, font list, access");

    const std::string jh = "Host: 127.0.0.1:" + std::to_string(port) + "\r\nContent-Type: application/json\r\n";
    auto r = request(port, "PUT", "/api/generator", kGood, jh);
    expect(code_of(r) == 202, "PUT good text -> 202");
    expect(wait_for([&] { return fs::exists(go.text_file) && panel.text().lines.size() == 2; }),
           "panel applied and saved it");
    st = json::parse(body_of(request(port, "GET", "/api/generator")));
    expect(st.find("font")->as_string() == "Test.ttf" && st.find("lines")->as_array().size() == 2,
           "GET reflects the change");
    {
        std::lock_guard<std::mutex> lk(lmu);
        expect(live_text.lines.size() == 2, "saved text applied to the live generator");
    }

    r = request(port, "POST", "/api/generator/layout", kGood, jh);
    expect(code_of(r) == 200 && body_of(r).find("\"n\":2") != std::string::npos &&
               body_of(r).find((dir / "fonts" / "Test.ttf").string()) != std::string::npos,
           "POST layout: draft text laid out by the hook, font resolved to its path");
    expect(code_of(request(port, "POST", "/api/generator/layout", kGood, "Host: 127.0.0.1\r\nContent-Type: text/plain\r\n")) == 415,
           "layout needs JSON");
    expect(code_of(request(port, "POST", "/api/generator/layout", R"({"font":"Nope.ttf","lines":[]})", jh)) == 400,
           "layout validates like a save");

    std::printf("offsets\n");
    expect(!st.find("offsets")->find("active")->as_bool() && st.find("live")->as_string() == "loopback input",
           "offsets start at zero; live generator named");
    const std::string offs = R"({"global_ms":12.5,"channel_ms":[0,0,0,0,20,0,0,0,0,0,0,0,0,0,0,-7.25]})";
    expect(code_of(request(port, "PUT", "/api/generator/offsets", offs, jh)) == 202, "PUT offsets -> 202");
    expect(wait_for([&] {
               std::lock_guard<std::mutex> lk(lmu);
               return live_offs_calls == 1 && live_offs.global_ms == 12.5 && live_offs.channel_ms[4] == 20 &&
                      live_offs.channel_ms[15] == -7.25;
           }),
           "offsets applied to the live generator");
    st = json::parse(body_of(request(port, "GET", "/api/generator")));
    expect(st.find("offsets")->find("active")->as_bool() && st.find("offsets")->number("global_ms") == 12.5,
           "GET shows the offsets as active");
    expect(code_of(request(port, "PUT", "/api/generator/offsets", R"({"global_ms":2500,"channel_ms":[0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0]})", jh)) == 400,
           "offset beyond ±2000 ms -> 400");
    expect(code_of(request(port, "PUT", "/api/generator/offsets", R"({"global_ms":0,"channel_ms":[0,0]})", jh)) == 400,
           "wrong channel count -> 400");
    expect(code_of(request(port, "PUT", "/api/generator/offsets", offs, "Host: evil.example\r\nContent-Type: application/json\r\n")) == 403,
           "offsets obey the access rules");

    std::printf("tones\n");
    const std::string tones = R"({"tones":["L","R","C","LFE","Ls","Rs","valid","valid","valid","valid","valid","valid","valid","valid","valid","valid"]})";
    expect(code_of(request(port, "PUT", "/api/generator/tones", tones, jh)) == 202, "PUT tones -> 202");
    expect(wait_for([&] {
               std::lock_guard<std::mutex> lk(lmu);
               return live_tones[0] == "L" && live_tones[3] == "LFE" && live_tones[6] == "valid";
           }),
           "tones applied to the live generator");
    expect(code_of(request(port, "PUT", "/api/generator/tones", R"({"tones":["X","R","C","LFE","Ls","Rs","valid","valid","valid","valid","valid","valid","valid","valid","valid","valid"]})", jh)) == 400,
           "unknown tone name -> 400");
    expect(code_of(request(port, "PUT", "/api/generator/tones", R"({"tones":["L"]})", jh)) == 400, "wrong tone count -> 400");
    const std::string tones2 = R"({"tones":["L","R","C","LFE","Ls","Rs","L2","R2","C2","LFE2","Ls2","Rs2","valid","valid","valid","valid"]})";
    expect(code_of(request(port, "PUT", "/api/generator/tones", tones2, jh)) == 202, "PUT BLITS2 tones -> 202");
    expect(wait_for([&] {
               std::lock_guard<std::mutex> lk(lmu);
               return live_tones[6] == "L2" && live_tones[9] == "LFE2" && live_tones[12] == "valid";
           }),
           "BLITS2 tones applied to the live generator");

    std::printf("picture\n");
    expect(code_of(request(port, "PUT", "/api/generator/picture", R"({"circle":"glits","edge_markers":false})", jh)) == 202,
           "PUT picture -> 202");
    expect(wait_for([&] {
               std::lock_guard<std::mutex> lk(lmu);
               return live_circle == "glits" && !live_edges;
           }),
           "circle and edge markers applied to the live generator");
    expect(wait_for([&] {
               const std::string st = body_of(request(port, "GET", "/api/generator"));
               return st.find("\"circle\":\"glits\"") != std::string::npos && st.find("\"edge_markers\":false") != std::string::npos;
           }),
           "GET /api/generator reports the circle and edge markers");
    expect(code_of(request(port, "PUT", "/api/generator/picture", R"({"circle":"spin","edge_markers":true})", jh)) == 400,
           "unknown circle mode -> 400");
    expect(code_of(request(port, "PUT", "/api/generator/picture", R"({"circle":"off"})", jh)) == 400,
           "missing edge_markers -> 400");

    r = request(port, "PUT", "/api/generator", R"({"lines":[{"text":"x","x":2,"y":0,"size":0.05,"color":"#FFFFFF"}]})", jh);
    expect(code_of(r) == 400 && body_of(r).find("line 1") != std::string::npos, "PUT invalid -> 400 naming the line");
    expect(code_of(request(port, "PUT", "/api/generator", "{nope", jh)) == 400, "PUT non-JSON -> 400");
    expect(code_of(request(port, "PUT", "/api/generator", kGood, "Host: 127.0.0.1\r\nContent-Type: text/plain\r\n")) == 415,
           "PUT without JSON content type -> 415");
    expect(code_of(request(port, "PUT", "/api/generator", kGood, jh + "Origin: http://evil.example\r\n")) == 403,
           "PUT cross-origin -> 403");
    expect(code_of(request(port, "PUT", "/api/generator", kGood, "Host: evil.example\r\nContent-Type: application/json\r\n")) == 403,
           "PUT with a non-loopback Host (DNS rebinding) -> 403");
    expect(code_of(request(port, "DELETE", "/api/generator", "", jh)) == 405, "DELETE -> 405");

    r = request(port, "GET", "/api/generator/fonts/Test.ttf");
    expect(code_of(r) == 200 && body_of(r) == "not really a font" && r.find("font/ttf") != std::string::npos,
           "font served by name");
    expect(code_of(request(port, "GET", "/api/generator/fonts/..%2F..%2Fetc%2Fpasswd")) == 404, "encoded path in font name -> 404");
    expect(code_of(request(port, "GET", "/api/generator/fonts/readme.txt")) == 404, "non-font file -> 404");

    std::printf("render\n");
    expect(code_of(request(port, "POST", "/api/generator/render", "{}", jh)) == 202, "POST render -> 202");
    std::string out;
    expect(wait_for([&] {
               const auto s = json::parse(panel.state_json());
               out = s.find("render")->string("output").value_or("");
               return s.find("render")->string("state").value_or("") == "done";
           }),
           "render finished");
    {
        std::lock_guard<std::mutex> lk(rmu);
        expect(idents::to_json(rendered) == idents::to_json(panel.text()) &&
                   rendered_font == (dir / "fonts" / "Test.ttf").string() && slurp(out) == "rendered" &&
                   rendered_offsets.global_ms == 12.5 && rendered_tones[5] == "Rs",
               "renderer got the saved text, the font's path and the offsets");
    }
    st = json::parse(body_of(request(port, "GET", "/api/generator")));
    expect(st.find("render")->string("state").value_or("") == "done" && st.find("can_render")->as_bool(),
           "GET shows the finished render");

    slow = true;
    expect(code_of(request(port, "POST", "/api/generator/render", "{}", jh)) == 202, "second render starts");
    wait_for([&] { return json::parse(panel.state_json()).find("render")->string("state").value_or("") == "running"; });
    expect(code_of(request(port, "POST", "/api/generator/render", "{}", jh)) == 409, "render while one runs -> 409");
    expect(wait_for([&] { return json::parse(panel.state_json()).find("render")->string("state").value_or("") == "done"; }),
           "slow render finished");
    slow = false;

    request(port, "PUT", "/api/generator", R"({"font":"","lines":[]})", jh);
    wait_for([&] { return panel.text().lines.empty(); });
    request(port, "POST", "/api/generator/render", "{}", jh);
    expect(wait_for([&] {
               const auto s = json::parse(panel.state_json());
               return s.find("render")->string("state").value_or("") == "failed" &&
                      s.find("render")->string("message").value_or("") == "nothing to draw";
           }),
           "a renderer error is reported");
    panel.stop();
    srv.stop();

    // No renderer in this build: editing works, rendering says why not.
    web::Server srv2(wo);
    srv2.start();
    go.text_file = (dir / "state" / "norender.json").string();
    genpanel::Panel bare(go, srv2);
    bare.start();
    const std::string jh2 = "Host: 127.0.0.1:" + std::to_string(srv2.port()) + "\r\nContent-Type: application/json\r\n";
    request(srv2.port(), "POST", "/api/generator/render", "{}", jh2);
    expect(wait_for([&] {
               const auto s = json::parse(bare.state_json());
               return s.find("render")->string("state").value_or("") == "failed" && !s.find("can_render")->as_bool();
           }),
           "no renderer -> render reported unavailable");
    bare.stop();
    srv2.stop();

    // Generator off: the endpoints do not exist.
    web::Options off;
    off.port = 0;
    web::Server s2(off);
    s2.start();
    expect(code_of(request(s2.port(), "GET", "/api/generator")) == 404, "generator disabled -> 404");
    s2.stop();

    fs::remove_all(dir);
    std::printf("%s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
#endif

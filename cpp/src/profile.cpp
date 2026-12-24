#include "valid/profile.hpp"

#include "valid/json.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>

namespace valid::profile {

std::string InputFormat::describe() const {
    char buf[128];
    std::snprintf(buf, sizeof buf, "%dx%d%c%.2f, %d ch @ %d Hz", width, height,
                  progressive ? 'p' : 'i', fps(), audio_channels, sample_rate);
    return buf;
}

std::string InputFormat::video_key() const {
    char buf[64];
    std::snprintf(buf, sizeof buf, "%dx%d%c%.2f", width, height, progressive ? 'p' : 'i', fps());
    return buf;
}

SourceProfile load(const std::string& path) {
    const auto doc = json::parse_file(path);
    if (!doc.is_object()) throw std::runtime_error("profile is not a JSON object: " + path);
    SourceProfile p;
    p.path = path;
    p.name = doc.string("name").value_or(std::filesystem::path(path).stem().string());
    p.mode = doc.string("mode").value_or("VALID");
    if (const auto* v = doc.find("verified"); v && v->type() == json::Value::Type::Bool) p.verified = v->as_bool();
    p.cycle_period_s = doc.number("cycle_period_s");
    if (auto sr = doc.number("sample_rate")) p.sample_rate = static_cast<int>(*sr);
    if (auto lead = doc.number("left_gate_lead_samples")) p.left_gate_lead_samples = static_cast<int>(*lead);
    if (const auto* legs = doc.find("legs"); legs && legs->is_object())
        p.channels = static_cast<int>(legs->as_object().size());
    if (const auto* groups = doc.find("groups"); groups && groups->is_array()) {
        char letter = 'A';
        for (const auto& g : groups->as_array()) {
            if (const auto* chs = g.find("channels"); chs && chs->is_array())
                for (const auto& c : chs->as_array())
                    if (c.is_number()) p.group_of[static_cast<int>(c.as_number())] = letter;
            if (letter < 'Z') ++letter;
        }
    }
    if (const auto* video = doc.find("video"); video && video->is_object()) {
        if (const auto* r = video->find("raster"); r && r->is_array() && r->as_array().size() == 2) {
            p.raster_width = static_cast<int>(r->as_array()[0].as_number());
            p.raster_height = static_cast<int>(r->as_array()[1].as_number());
        }
        p.fps = video->number("fps");
        if (const auto* c = video->find("clock_center_fraction"); c && c->is_array() && c->as_array().size() == 2) {
            p.clock_center_x_fraction = c->as_array()[0].as_number();
            p.clock_center_y_fraction = c->as_array()[1].as_number();
        }
        p.ring_radius_fraction = video->number("ring_radius_fraction");
        p.event_hand_angle_deg = video->number("event_hand_angle_deg_eccentric");
        if (!p.event_hand_angle_deg) {
            p.event_hand_angle_deg = video->number("event_hand_angle_deg");
            p.event_angle_line_model = p.event_hand_angle_deg.has_value();
        }
    }
    return p;
}

FormatCheck check(const SourceProfile& p, const InputFormat& f) {
    FormatCheck c;
    char buf[256];
    if (!p.raster_width || !p.raster_height || !p.fps) {
        c.problems.push_back("profile '" + p.name + "' does not declare its video format "
                             "(video.raster, video.fps), so it cannot be verified against the input");
    } else {
        if (*p.raster_width != f.width || *p.raster_height != f.height) {
            std::snprintf(buf, sizeof buf, "raster: input %dx%d, profile %dx%d", f.width, f.height,
                          *p.raster_width, *p.raster_height);
            c.problems.push_back(buf);
        }
        if (std::abs(f.fps() - *p.fps) > kFpsTolerance * *p.fps) {
            std::snprintf(buf, sizeof buf, "frame rate: input %.4f, profile %.4f", f.fps(), *p.fps);
            c.problems.push_back(buf);
        }
    }
    if (!f.progressive && !f.by_field)
        c.problems.push_back("interlaced input: only a DeckLink input is measured field by field (spec 6.6 step 6)");
    if (p.sample_rate && *p.sample_rate != f.sample_rate) {
        std::snprintf(buf, sizeof buf, "sample rate: input %d Hz, profile %d Hz", f.sample_rate, *p.sample_rate);
        c.problems.push_back(buf);
    }
    if (f.audio_channels < 1) c.problems.push_back("input carries no audio channels");
    if (p.channels > 0 && f.audio_channels > 0 && f.audio_channels < p.channels) {
        // Fewer channels than the generator makes is normal: a mixer or a
        // 2110-30 flow often returns only two or three of the 16. Each
        // channel is identified by its own tone, so read what arrives and
        // say so once; channels that carry no tone show NO_TONE as usual.
        std::snprintf(buf, sizeof buf, "input delivers %d audio channels; the profile describes %d. "
                      "Reading the %d that arrive", f.audio_channels, p.channels, f.audio_channels);
        c.warnings.push_back(buf);
    }
    if (!p.verified) c.warnings.push_back("profile '" + p.name + "' is marked unverified (predicted, not measured)");
    if (p.event_angle_line_model)
        c.warnings.push_back("profile's event angle was calibrated with the line hand model "
                             "(no event_hand_angle_deg_eccentric); readings may carry a constant "
                             "bias of a few tenths of a ms until it is recalibrated");
    if (!p.event_hand_angle_deg)
        c.warnings.push_back("profile has no event_hand_angle_deg; it will be calibrated from the flash "
                             "(~10x more sensitive to plant gamma/contrast processing)");
    c.ok = c.problems.empty();
    return c;
}

std::optional<SourceProfile> select(const std::string& dir, const InputFormat& f,
                                    std::vector<std::string>* report) {
    namespace fs = std::filesystem;
    std::vector<fs::path> files;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(dir, ec))
        if (e.is_regular_file() && e.path().extension() == ".json") files.push_back(e.path());
    std::sort(files.begin(), files.end());
    std::optional<SourceProfile> chosen;
    for (const auto& file : files) {
        try {
            auto p = load(file.string());
            const auto c = check(p, f);
            if (c.ok && !chosen) {
                chosen = std::move(p);
                if (report) report->push_back(file.filename().string() + ": selected");
            } else if (report) {
                std::string why = c.ok ? "also matches (first match kept)" : c.problems.front();
                report->push_back(file.filename().string() + ": " + why);
            }
        } catch (const std::exception& ex) {
            if (report) report->push_back(file.filename().string() + ": unreadable (" + ex.what() + ")");
        }
    }
    return chosen;
}

}  // namespace valid::profile

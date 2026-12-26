#include "valid/route_file.hpp"

#include "valid/json.hpp"
#include "valid/write_file.hpp"

#include <utility>

namespace valid {

RouteFile::RouteFile(std::string path) : path_(std::move(path)) {
    std::error_code ec;
    if (!std::filesystem::exists(path_, ec)) return;
    try {
        const auto doc = json::parse_file(path_);
        if (!doc.is_object()) return;
        for (const auto& [input, r] : doc.as_object())
            all_[input] = {r.string("video").value_or(""), r.string("audio").value_or("")};
    } catch (const std::exception&) {
        // The next change writes it anew.
    }
}

decklink::Routes RouteFile::last(const std::string& input) const {
    std::lock_guard<std::mutex> lk(m_);
    const auto it = all_.find(input);
    return it == all_.end() ? decklink::Routes{} : it->second;
}

void RouteFile::note(const std::string& input, const decklink::Routes& now) {
    std::lock_guard<std::mutex> lk(m_);
    const auto it = all_.find(input);
    decklink::Routes next = it == all_.end() ? decklink::Routes{} : it->second;
    if (!now.video.empty()) next.video = now.video;
    if (!now.audio.empty()) next.audio = now.audio;
    if (next == (it == all_.end() ? decklink::Routes{} : it->second)) {
        if (written_) return;
    } else {
        all_[input] = std::move(next);
    }
    json::Object o;
    for (const auto& [name, r] : all_) o.add_raw(name, json::Object().add("video", r.video).add("audio", r.audio).str());
    written_ = write_file(path_, o.str());
}

}  // namespace valid

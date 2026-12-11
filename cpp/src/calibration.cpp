#include "valid/calibration.hpp"

#include "valid/json.hpp"

#include <filesystem>
#include <stdexcept>

namespace valid::calibration {

std::optional<Entry> Store::find(const std::string& mode, const std::string& format,
                                 const std::string& source) const {
    for (const auto& e : entries)
        if (e.mode == mode && e.format == format && e.source == source) return e;
    return std::nullopt;
}

Store load(const std::string& path) {
    Store s;
    s.path = path;
    if (path.empty() || !std::filesystem::exists(path)) return s;
    const auto doc = json::parse_file(path);
    const auto* list = doc.find("entries");
    if (!list || !list->is_array()) throw std::runtime_error(path + ": no \"entries\" array");
    for (const auto& v : list->as_array()) {
        Entry e;
        e.mode = v.string("mode").value_or("VALID");
        e.format = v.string("format").value_or("");
        e.source = v.string("source").value_or("");
        const auto k = v.number("k_cal_ms");
        if (e.format.empty() || e.source.empty() || !k)
            throw std::runtime_error(path + ": every entry needs format, source and k_cal_ms");
        e.k_cal_ms = *k;
        e.measured = v.string("measured").value_or("");
        e.note = v.string("note").value_or("");
        s.entries.push_back(std::move(e));
    }
    return s;
}

}  // namespace valid::calibration

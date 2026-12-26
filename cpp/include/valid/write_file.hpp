// A small settings file written whole or not at all.
#pragma once

#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

namespace valid {

// Writes `text` to a new file and moves it into place, so a failure leaves
// the old one whole.
inline bool write_file(const std::string& name, const std::string& text, bool owner_only = false) {
    if (name.empty()) return false;
    const std::filesystem::path file(name), tmp(name + ".tmp");
    std::error_code ec;
    if (file.has_parent_path()) std::filesystem::create_directories(file.parent_path(), ec);
    bool ok = false;
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        std::error_code perm;  // best effort: Windows keeps the folder's permissions
        if (owner_only)
            std::filesystem::permissions(tmp, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write, perm);
        f << text << "\n";
        f.close();
        ok = !f.fail();
    }
    if (ok) { std::filesystem::rename(tmp, file, ec); ok = !ec; }
    if (!ok) std::filesystem::remove(tmp, ec);
    return ok;
}

}  // namespace valid

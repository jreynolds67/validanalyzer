// What each input of an ST 2110 card was last connected to, kept on disk: the
// card forgets it when Windows restarts (docs/FINDINGS.md 6.23).
//
//   { "<input>": { "video": "<SDP>", "audio": "<SDP>" }, ... }
//
// The file has the senders' addresses in it, so it stays on this computer.
#pragma once

#include "valid/decklink/card.hpp"

#include <map>
#include <mutex>
#include <string>

namespace valid {

class RouteFile {
public:
    // A file that is missing or damaged is an empty one.
    explicit RouteFile(std::string path);
    decklink::Routes last(const std::string& input) const;
    // `now`: what is connected. A part that is empty keeps what it was before.
    // Written when it changes, and again at the next call if that failed. Any thread.
    void note(const std::string& input, const decklink::Routes& now);

private:
    const std::string path_;
    mutable std::mutex m_;
    std::map<std::string, decklink::Routes> all_;
    bool written_ = true;
};

}  // namespace valid

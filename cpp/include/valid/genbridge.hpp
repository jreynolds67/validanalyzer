// Connects the web UI's generator panel (genpanel) to the generator
// (valid::gen): translates the editor's model to the generator's, renders
// files, and applies edits live to the in-app loopback source.
//
// This is the only place that knows both sides. Nothing here is visible to
// the analyzer: the loopback source it drives hands the reader frames and
// audio only (gen/loopback.hpp).
#pragma once

#include "valid/gen/generator.hpp"
#include "valid/gen/live.hpp"
#include "valid/genpanel.hpp"
#include "valid/idents.hpp"

#include <string>
#include <vector>

namespace valid::genbridge {

std::vector<gen::TextLine> to_gen(const idents::Text& t);
idents::Offsets offsets_of(const gen::AudioConfig& a);
std::array<gen::ToneRole, gen::kChannels> to_gen(const idents::Tones& t);
idents::Tones tones_of(const gen::AudioConfig& a);

// The editor's view of a generator config: lines as they are, colour as
// #RRGGBB, and the font by name if it is a file directly in fonts_dir
// (otherwise none -- the browser can only name fonts from that folder).
idents::Text text_of(const gen::GeneratorConfig& cfg, const std::string& fonts_dir);

// Hooks for genpanel::Panel: with `live`, saved text and applied offsets go
// to the running generator; the placement preview shows its picture, or
// `base`'s without one.
// `live` must outlive the panel.
genpanel::Hooks hooks(const gen::GeneratorConfig& base, gen::LiveGenerator* live, const std::string& fonts_dir);

}  // namespace valid::genbridge

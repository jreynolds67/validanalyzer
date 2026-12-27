// A generator running live, whose settings the web UI's editor can change
// while it plays: the in-app loopback source (gen::LoopbackSource) or the
// DeckLink playout (decklink::GeneratorOutput). genbridge drives either
// through this interface.
#pragma once

#include "valid/gen/generator.hpp"

#include <array>
#include <string>
#include <vector>

namespace valid::gen {

class LiveGenerator {
public:
    virtual ~LiveGenerator() = default;
    // Thread-safe. Offsets in ms, positive = audio late, |total| <= 6000.
    // A change is built off-air and applied at the next epoch frame.
    virtual void set_offsets(double global_ms, const std::array<double, kChannels>& channel_ms) = 0;
    // Same, plus per-channel polarity inversion.
    virtual void set_offsets(double global_ms, const std::array<double, kChannels>& channel_ms,
                             const std::array<bool, kChannels>& invert) = 0;
    // Same, plus per-channel carrier phase shift in samples (gates left in
    // place), the coherence readout's test impairment. All in one change.
    virtual void set_offsets(double global_ms, const std::array<double, kChannels>& channel_ms,
                             const std::array<bool, kChannels>& invert,
                             const std::array<double, kChannels>& carrier_shift_samples) = 0;
    // Per-channel tone family (VALID or a BLITS role).
    virtual void set_tones(const std::array<ToneRole, kChannels>& tones) = 0;
    // Voice idents (voice.hpp); applied with the next change, like the
    // others. Throws std::invalid_argument on a bad configuration.
    virtual void set_voice(const VoiceConfig& voice) = 0;
    // Show or hide the QR code (generator-style beacon); applied with the
    // next change, like the others.
    virtual void set_show_qr(bool show) = 0;
    // The circle mode and the edge markers (commercial generator settings);
    // applied with the next change, like the others.
    virtual void set_picture(CircleMode circle, bool edge_markers) = 0;
    // Thread-safe. Empty font_path = no text.
    virtual void set_text(const std::string& font_path, const std::vector<TextLine>& lines, bool default_idents) = 0;
    // The configuration on air; whether a change is waiting; the error that
    // rejected the last change (the previous settings stay on air).
    virtual GeneratorConfig settings() const = 0;
    virtual bool change_pending() const = 0;
    virtual std::string last_error() const = 0;
    virtual std::vector<std::string> warnings() const = 0;
    // Shown in the editor, e.g. "loopback input", "DeckLink output".
    virtual std::string live_name() const = 0;
};

}  // namespace valid::gen

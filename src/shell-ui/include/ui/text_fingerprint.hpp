#pragma once

#include <echo/foundation/primitives.hpp>

#include <array>
#include <optional>
#include <string>
#include <string_view>

namespace echo::publish {
struct ChannelRecord;
struct KeyRecord;
}  // namespace echo::publish

namespace echo::ui {

// A cryptographic fingerprint (a CDN signing key's id) is the one hex a user is shown (FWR-84): users compare it to
// verify the key, so it is the key's real identifier. Every fingerprint is formatted here and nowhere else, and only
// the key readers below make one (FWR-102), so no other id can be shown as a fingerprint.
class Fingerprint {
public:
    const std::array<u8, 8>& bytes() const noexcept { return bytes_; }
    friend bool operator==(const Fingerprint&, const Fingerprint&) = default;

private:
    explicit Fingerprint(const std::array<u8, 8>& bytes) noexcept : bytes_(bytes) {}
    friend Fingerprint                key_fingerprint(const publish::KeyRecord&);
    friend std::optional<Fingerprint> channel_key_fingerprint(const publish::ChannelRecord&);
    friend std::optional<Fingerprint> channel_previous_fingerprint(const publish::ChannelRecord&);
    friend std::optional<Fingerprint> fingerprint_from_text(std::string_view);
    std::array<u8, 8> bytes_;
};

// The key readers: a recorded key, the key a channel is signed by and the one it rotates from, and a parse of either
// form below, ignoring case, spaces and the "fingerprint" label, so the agent can pass back what it was shown.
Fingerprint                key_fingerprint(const publish::KeyRecord&);
std::optional<Fingerprint> channel_key_fingerprint(const publish::ChannelRecord&);
std::optional<Fingerprint> channel_previous_fingerprint(const publish::ChannelRecord&);
std::optional<Fingerprint> fingerprint_from_text(std::string_view text);

// "fingerprint 08a1 b2c3 d4e5 f607": grouped in fours and labelled, for text the user reads.
std::string fingerprint_text(const Fingerprint& fingerprint);
// "08a1b2c3d4e5f607": the stored and exchanged form (settings files, JSON id fields).
std::string fingerprint_digits(const Fingerprint& fingerprint);

}  // namespace echo::ui

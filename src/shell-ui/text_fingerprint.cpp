#include <ui/text_fingerprint.hpp>

#include <echo/publish/signing.hpp>

namespace echo::ui {
namespace {

constexpr char kDigits[] = "0123456789abcdef";
constexpr std::string_view kLabel = "fingerprint";

int nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool label_at(std::string_view text) {
    if (text.size() < kLabel.size()) return false;
    for (std::size_t i = 0; i < kLabel.size(); ++i)
        if ((text[i] | 0x20) != kLabel[i]) return false;
    return true;
}

}  // namespace

Fingerprint key_fingerprint(const publish::KeyRecord& key) { return Fingerprint(key.id); }

std::optional<Fingerprint> channel_key_fingerprint(const publish::ChannelRecord& channel) {
    if (!channel.key) return std::nullopt;
    return Fingerprint(*channel.key);
}

std::optional<Fingerprint> channel_previous_fingerprint(const publish::ChannelRecord& channel) {
    if (!channel.previous) return std::nullopt;
    return Fingerprint(*channel.previous);
}

std::string fingerprint_digits(const Fingerprint& fingerprint) {
    std::string out;
    out.reserve(fingerprint.bytes().size() * 2);
    for (const u8 b : fingerprint.bytes()) {
        out += kDigits[b >> 4];
        out += kDigits[b & 15];
    }
    return out;
}

std::string fingerprint_text(const Fingerprint& fingerprint) {
    const std::array<u8, 8>& bytes = fingerprint.bytes();
    std::string out(kLabel);
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        if (i % 2 == 0) out += ' ';
        out += kDigits[bytes[i] >> 4];
        out += kDigits[bytes[i] & 15];
    }
    return out;
}

std::optional<Fingerprint> fingerprint_from_text(std::string_view text) {
    while (!text.empty() && text.front() == ' ') text.remove_prefix(1);
    if (label_at(text)) text.remove_prefix(kLabel.size());
    std::array<u8, 8> out{};
    std::size_t       count = 0;
    int               high  = -1;
    for (const char c : text) {
        if (c == ' ') continue;
        const int value = nibble(c);
        if (value < 0 || count == out.size()) return std::nullopt;
        if (high < 0) {
            high = value;
        } else {
            out[count++] = static_cast<u8>(high << 4 | value);
            high = -1;
        }
    }
    if (high >= 0 || count != out.size()) return std::nullopt;
    return Fingerprint(out);
}

}  // namespace echo::ui

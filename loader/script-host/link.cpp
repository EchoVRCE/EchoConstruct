#include "link.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>

#include "game_abi.hpp"

namespace script_host {

namespace {

constexpr std::size_t  kLongestLink = 2048;
constexpr std::int64_t kReadyToOpen = 1;
constexpr std::int64_t kOpened = 2;

bool is_digit(char c) { return c >= '0' && c <= '9'; }
bool is_alphanumeric(char c) { return is_digit(c) || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
bool is_hex(char c) { return is_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }

// A name, and perhaps a port. No user name before it: that makes a link look like it leads elsewhere.
bool is_host(std::string_view host) {
    const std::size_t colon = host.find(':');
    if (colon != host.npos) {
        if (!std::ranges::all_of(host.substr(colon + 1), is_digit)) return false;
        host = host.substr(0, colon);
    }
    return !host.empty() && is_alphanumeric(host.front()) &&
           std::ranges::all_of(host, [](char c) { return is_alphanumeric(c) || c == '-' || c == '.'; });
}

}  // namespace

bool is_link(std::string_view link) {
    constexpr std::string_view start = "https://", others = "-._~:/?#[]@!$&()*+,;=";
    if (link.size() > kLongestLink || !link.starts_with(start)) return false;
    const std::string_view rest = link.substr(start.size());
    if (!is_host(rest.substr(0, rest.find_first_of("/?#")))) return false;
    for (std::size_t i = 0; i < rest.size(); ++i) {
        if (is_alphanumeric(rest[i]) || others.find(rest[i]) != others.npos) continue;
        if (rest[i] != '%' || rest.size() - i < 3 || !is_hex(rest[i + 1]) || !is_hex(rest[i + 2])) return false;
    }
    return true;
}

std::string_view text_input(const void* input) {
    const char* const text = static_cast<const char*>(input);
    const std::size_t length = strnlen(text, sizeof(string_t));
    return length < sizeof(string_t) ? std::string_view(text, length) : std::string_view();
}

bool open_instead_of_game(void* thread) {
    Thread& t = *static_cast<Thread*>(thread);
    if (t.nodestate != kReadyToOpen) return true;
    t.nodestate = kOpened;
    const std::string_view link = text_input(t.nodebuffer);
    if (!is_link(link)) return false;
    if (open_in_browser) open_in_browser(std::string(link));
    return true;
}

}  // namespace script_host

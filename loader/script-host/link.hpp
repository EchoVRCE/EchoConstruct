// Links a map opens. On the PC the game's own step puts the link into a Windows command line, so the host opens it itself.
#pragma once

#include <string>
#include <string_view>

namespace script_host {

inline constexpr unsigned long long kOpenLinkStep = 0xcddf37be457719af;   // OpenHyperlinkNode

// https://, a host name, and only characters a web address may hold (RFC 3986, no single quote).
bool is_link(std::string_view link);

// The text of an input of 64 bytes; empty when it has no end there.
std::string_view text_input(const void* input);

// Opens a web page. The loader sets it on the PC; without it no page opens.
inline void (*open_in_browser)(const std::string& link) = nullptr;

// PC only, before the game's step runs on `thread`. When the step is about to open its link, the page opens here and the
// step counts as done, so the game never opens it. False: the link was refused.
bool open_instead_of_game(void* thread);

// The comparison with the originals lets the game's step go on instead.
inline bool (*before_link_step)(void* thread) = &open_instead_of_game;

}  // namespace script_host

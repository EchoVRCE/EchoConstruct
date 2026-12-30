#pragma once
// Material socket keys (row 72, FWR-125, FWR-135): the text form, parse and order of the contract's SocketId and
// EditedSocket. Text is written only where it is saved or sent.
#include <compare>
#include <cstddef>
#include <functional>
#include <iosfwd>
#include <optional>
#include <string>
#include <string_view>

#include <echo_contracts.hpp>

namespace echo::model {

std::ostream&           operator<<(std::ostream&, const SocketId&);      // "param:"/"tex:"/"map:" + 16 lower hex digits
std::optional<SocketId> parse_socket_id(std::string_view text);          // that form back; a curated name or "default" gives none
bool                    spells(const SocketId&, std::string_view text);  // `text` is exactly that form; no text is built
std::optional<u64>      key_value(const EditedSocket&, SocketKeyKind);   // the value of a socket keyed by that kind, else none

EditedSocket         edited_socket(std::string_view text);   // text that is exactly a SocketId's form becomes that key, else a name
std::strong_ordering operator<=>(const EditedSocket&, const EditedSocket&) noexcept;   // as the saved text sorts
std::ostream&        operator<<(std::ostream&, const EditedSocket&);   // the saved text: the key's form, or the name
// That saved text for a byte writer (persistence's user_edited list), without building a string.
std::size_t saved_text_size(const EditedSocket&);
void        write_saved_text(const EditedSocket&, const std::function<void(char)>& put);
// The same text as a string, for a saved or sent text field (material.json, the agent's replies).
std::string saved_text(const SocketId&);
std::string saved_text(const EditedSocket&);

}  // namespace echo::model

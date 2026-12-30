#pragma once

// foundation: the primitives every other module shares. Depends on the standard library only
// (contracts/layers.txt), so nothing here may reach for a model, a codec or a file format.
//
// echo::rad_hash and echo::signed64_less are declared by the frozen contract
// (design/contracts/echo_contracts.hpp) and defined in this module. The declarations below are the
// ones the contract does not carry.

#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <vector>

#include <echo_contracts.hpp>

namespace echo {

// The rad_hash fold started from `seed` instead of ~0: rad_hash(s) == rad_hash_seeded(~0ull, s).
// The engine keys a static instance's lightmap meshes this way, seeded with the actor's nodeid.
u64 rad_hash_seeded(u64 seed, std::string_view s) noexcept;

// A path as UTF-8 text, for messages, logs, keys and hashes. path::string() converts through the ANSI
// code page and throws for a name outside it, such as a profile folder whose name holds U+0141 under cp1252.
// Never throws; an unpaired surrogate in a name becomes U+FFFD.
std::string path_utf8(const std::filesystem::path&);
std::string generic_path_utf8(const std::filesystem::path&);

// The path UTF-8 text names, the inverse of path_utf8: path(std::string) would read the text as ANSI.
// Never throws; a malformed byte becomes U+FFFD.
std::filesystem::path path_from_utf8(std::string_view);

// UTF-8 text as UTF-16, for the wide Windows calls. Never throws; a malformed byte becomes U+FFFD.
std::wstring utf16_from_utf8(std::string_view);

}  // namespace echo

namespace echo::fs_bytes {

// The low-level byte sink. write_package() is its only caller in the product; the export-path
// modules (assembler/bakes/codecs/distribution) may not open a file themselves, which is what
// `single-writer` asserts. Keeping the primitive here rather than inside the export path is what
// lets that assertion be about one function instead of about a scattering of ofstreams.
Status write_all_bytes(const std::filesystem::path&, std::span<const u8>);

Result<std::vector<u8>> read_all_bytes(const std::filesystem::path&);

// read_all_bytes for a file this process just wrote: an indexer or antivirus scanner may hold it open for a
// moment, so an open refused by access denied or a sharing/lock violation is retried for up to 750 ms.
// Any other failure returns at once.
Result<std::vector<u8>> read_all_bytes_retrying(const std::filesystem::path&);

// Bytes from `offset` to end of file. Missing/short (file shorter than `offset`) is an empty
// result, not an error -- callers polling a growing file expect that, not a diagnostic.
Result<std::vector<u8>> read_bytes_from(const std::filesystem::path&, std::uint64_t offset);

}  // namespace echo::fs_bytes

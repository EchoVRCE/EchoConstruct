#include <echo/persistence/blob_ref.hpp>

#include <echo/foundation/outside_name.hpp>
#include <echo/foundation/primitives.hpp>

#include <charconv>
#include <cstdio>
#include <utility>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>
#pragma comment(lib, "bcrypt.lib")

namespace echo::persist {
namespace {

constexpr std::string_view kHeader = "emk2-carried\t1";

Diagnostic blocking(std::string code, std::string message, std::string subject) {
    return {Severity::Blocking, std::move(code), std::move(message), std::move(subject), {}};
}

// Where a carried file may come from: the game files, the project's own level data (both relative), or a full path this
// computer wrote itself.
bool may_read_locator(std::string_view locator, bool from_this_pc) {
    if (is_plain_relative_path(locator)) return true;
    const std::filesystem::path file = path_from_utf8(locator);
    return is_chosen_file(file) || (from_this_pc && file.is_absolute() && is_local_reference(file));
}

std::vector<std::string_view> split(std::string_view text, char sep) {
    std::vector<std::string_view> parts;
    std::size_t start = 0;
    for (;;) {
        const std::size_t end = text.find(sep, start);
        parts.push_back(text.substr(start, end - start));
        if (end == std::string_view::npos) return parts;
        start = end + 1;
    }
}

template <class T>
bool parse_number(std::string_view text, T& out, int base = 10) {
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), out, base);
    return ec == std::errc{} && end == text.data() + text.size();
}

bool parse_sha(std::string_view hex, model::Sha256& out) {
    if (hex.size() != out.size() * 2) return false;
    for (std::size_t i = 0; i < out.size(); ++i) {
        if (!parse_number(hex.substr(i * 2, 2), out[i], 16)) return false;
    }
    return true;
}

std::string join_offsets(const std::vector<u32>& offsets) {
    std::string text;
    for (std::size_t i = 0; i < offsets.size(); ++i) {
        if (i != 0) text += ',';
        text += std::to_string(offsets[i]);
    }
    return text;
}

bool parse_offsets(std::string_view text, u64 file_size, std::vector<u32>& out) {
    if (text.empty()) return true;
    for (std::string_view item : split(text, ',')) {
        u32 offset = 0;
        if (!parse_number(item, offset) || offset + sizeof(u64) > file_size) return false;
        out.push_back(offset);
    }
    return true;
}

bool fits_a_column(std::string_view text) {
    return text.find_first_of("\t\r\n") == std::string_view::npos;
}

}  // namespace

Result<model::Sha256> sha256(std::span<const u8> bytes) {
    model::Sha256 digest{};
    const bool fits = bytes.size() <= 0xFFFFFFFFu;
    if (!fits || !BCRYPT_SUCCESS(BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0,
                                            const_cast<PUCHAR>(bytes.data()),
                                            static_cast<ULONG>(bytes.size()), digest.data(),
                                            static_cast<ULONG>(digest.size())))) {
        return Result<model::Sha256>({blocking("PER.SHA256", "BCryptHash failed to hash a buffer",
                                               std::to_string(bytes.size()) + " bytes")});
    }
    return digest;
}

std::string sha256_hex(const model::Sha256& digest) {
    std::string hex;
    hex.reserve(digest.size() * 2);
    char pair[3];
    for (u8 b : digest) {
        std::snprintf(pair, sizeof pair, "%02x", b);
        hex += pair;
    }
    return hex;
}

Result<std::string> encode_carried(const model::CarriedSet& set) {
    std::string text(kHeader);
    text += '\n';
    char type_hex[24];
    std::vector<std::filesystem::path> own;
    for (const model::CarriedFile& f : set.files) {
        if (!fits_a_column(f.type_name) || !fits_a_column(f.locator)
            || !fits_a_column(f.stale_on_edit)) {
            return Result<std::string>({blocking(
                "PER.CARRIED.ENCODE", "a carried file's name, locator or note holds a tab or a "
                "line break, which the carried list cannot store", f.type_name)});
        }
        if (std::filesystem::path locator = path_from_utf8(f.locator); locator.is_absolute()) own.push_back(std::move(locator));
        std::snprintf(type_hex, sizeof type_hex, "0x%016llX",
                      static_cast<unsigned long long>(static_cast<u64>(f.type)));
        text += f.type_name + '\t' + type_hex + '\t' + sha256_hex(f.sha256) + '\t'
                + std::to_string(f.size) + '\t' + (f.not_read_from.empty() ? f.locator : f.not_read_from) + '\t';
        text += join_offsets(f.identity_offsets) + '\t' + join_offsets(f.parent_offsets) + '\t'
                + f.stale_on_edit;
        if (f.name != 0) {
            char name_hex[24];
            std::snprintf(name_hex, sizeof name_hex, "0x%016llX", static_cast<unsigned long long>(f.name));
            text += std::string("\t") + name_hex;
        }
        text += '\n';
    }
    note_chosen_files(own);
    return text;
}

Result<model::CarriedSet> decode_carried(std::string_view text, bool from_this_pc) {
    std::vector<std::string_view> lines = split(text, '\n');
    if (lines.empty() || lines.front() != kHeader) {
        return Result<model::CarriedSet>({blocking(
            "PER.CARRIED.HEADER", "the carried list does not start with its format header",
            std::string(kHeader))});
    }
    if (lines.back().empty()) lines.pop_back();

    model::CarriedSet set;
    std::vector<Diagnostic> warnings;
    for (std::size_t n = 1; n < lines.size(); ++n) {
        const std::vector<std::string_view> cols = split(lines[n], '\t');
        const std::string where = "carried list line " + std::to_string(n + 1);
        model::CarriedFile f;
        u64 type = 0;
        // A ninth column names a custom map's own file; a file named after the level has none.
        const bool named = cols.size() == 9;
        const bool ok = (cols.size() == 8 || (named && cols[8].starts_with("0x") && parse_number(cols[8].substr(2), f.name, 16) && f.name != 0))
                        && !cols[0].empty() && cols[1].starts_with("0x")
                        && parse_number(cols[1].substr(2), type, 16) && parse_sha(cols[2], f.sha256)
                        && parse_number(cols[3], f.size) && !cols[4].empty()
                        && parse_offsets(cols[5], f.size, f.identity_offsets)
                        && parse_offsets(cols[6], f.size, f.parent_offsets);
        if (!ok) {
            return Result<model::CarriedSet>({blocking(
                "PER.CARRIED.ROW", "a carried-file row is malformed (8 tab-separated columns: "
                "type, type hash, sha256, size, locator, identity offsets, parent offsets, note; a ninth "
                "names a custom map's own file)",
                where)});
        }
        f.type_name = std::string(cols[0]);
        f.type = static_cast<ResourceTypeHash>(type);
        f.locator = std::string(cols[4]);
        if (!may_read_locator(f.locator, from_this_pc)) {
            warnings.push_back({Severity::Warning, "PER.CARRIED.OUTSIDE",
                                "The map wants to read one of its level files from " + f.locator
                                    + ", which is not part of the map or the game files. It was not read, so that part of the level is missing. "
                                      "Ask whoever made the map to save it again and send all its files.", f.type_name, {}});
            f.not_read_from = std::exchange(f.locator, "not-read/level-file");
        }
        f.stale_on_edit = std::string(cols[7]);
        set.files.push_back(std::move(f));
    }
    Result<model::CarriedSet> out(std::move(set));
    for (Diagnostic& d : warnings) out.add(std::move(d));
    return out;
}

Result<std::vector<model::CarriedBlob>> resolve_carried(const model::CarriedSet& set,
                                                        const std::filesystem::path& corpus_root) {
    std::vector<Diagnostic>          refusals;
    std::vector<model::CarriedBlob> blobs;
    blobs.reserve(set.files.size());
    for (const model::CarriedFile& f : set.files) {
        const std::filesystem::path path = (corpus_root / f.locator).make_preferred();
        Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(path);
        if (!bytes.has_value()) {
            refusals.push_back(blocking(
                "PER.CARRIED.MISSING",
                "a carried level file is not in the corpus, so the export would ship without it. "
                "Point the project at the game extract it was imported from, or re-import the level: "
                + echo::path_utf8(path),
                f.type_name));
            continue;
        }
        Result<model::Sha256> digest = sha256(bytes.value());
        if (bytes.value().size() != f.size || !digest.has_value() || digest.value() != f.sha256) {
            refusals.push_back(blocking(
                "PER.CARRIED.CHANGED",
                "a carried level file's bytes differ from the ones imported (sha256 "
                + sha256_hex(f.sha256) + "). The corpus changed under the project; re-import the "
                "level: " + echo::path_utf8(path),
                f.type_name));
            continue;
        }
        blobs.push_back({&f, std::move(bytes.value())});
    }
    if (!refusals.empty()) return Result<std::vector<model::CarriedBlob>>(std::move(refusals));
    return blobs;
}

}  // namespace echo::persist

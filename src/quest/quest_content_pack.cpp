#include <echo/quest/quest_content_pack.hpp>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>
#include <set>
#include <utility>

#include <echo/distribution/play.hpp>
#include <echo/foundation/hex_key.hpp>
#include <echo/quest/headset_link.hpp>
#include <echo/scripting/toolchain_install.hpp>
#include <miniz.h>
#include <yyjson.h>

namespace echo::quest {

Result<std::unique_ptr<script::Archive>> open_zip_archive(const std::filesystem::path& zip);   // steps_script.cpp

namespace {

namespace fs = std::filesystem;
using foundation::HexKey;

constexpr std::string_view kManifests = "data/rad15/android/manifests/";
constexpr std::string_view kPackages = "data/rad15/android/packages/";
constexpr std::string_view kLibraries = "lib/arm64-v8a/";
constexpr std::string_view kPrograms = "scripts/";
constexpr std::size_t      kMaxFiles = 4096;
constexpr u64              kMaxIndexBytes = 16ull << 20;
constexpr u64              kMaxZipBytes = 0xF0000000ull;   // the runtime reads no zip64
constexpr u32              kMaxOrder = 1000000;

Status refusal(std::string message, const fs::path& file) {
    return Status(std::vector{Diagnostic{Severity::Blocking, "QUEST.PACK.CONTENT", std::move(message), path_utf8(file), std::nullopt}});
}
Diagnostic index_fault(std::string what) {
    return {Severity::Blocking, "QUEST.PACK.CONTENT", "pack.json: " + std::move(what), std::string(kContentIndex), std::nullopt};
}

bool is_hex(std::string_view s, std::size_t digits) {
    return s.size() == digits && s.find_first_not_of("0123456789abcdef") == std::string_view::npos;
}
bool is_pack_id(std::string_view id) {
    return !id.empty() && id.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-_") == std::string_view::npos && id != "xmas" && id != "combat";
}

std::optional<std::string_view> after(std::string_view text, std::string_view start) {
    return text.starts_with(start) ? std::optional(text.substr(start.size())) : std::nullopt;
}

// (manifest, part) of "data/rad15/android/packages/<16 hex>_<n>", without leading zeros and with at most four digits.
std::optional<std::pair<std::string, u32>> package_part(std::string_view member) {
    const auto rest = after(member, kPackages);
    if (!rest || rest->size() < 18 || rest->size() > 21 || !is_hex(rest->substr(0, 16), 16) || (*rest)[16] != '_') return std::nullopt;
    const std::string_view digits = rest->substr(17);
    if (digits.find_first_not_of("0123456789") != std::string_view::npos || (digits.size() > 1 && digits[0] == '0')) return std::nullopt;
    u32 part = 0;
    for (const char c : digits) part = part * 10 + static_cast<u32>(c - '0');
    return std::pair{std::string(rest->substr(0, 16)), part};
}

struct FreeDoc {
    void operator()(yyjson_doc* d) const { yyjson_doc_free(d); }
};

std::string text_of(yyjson_val* v) { return yyjson_is_str(v) ? std::string(yyjson_get_str(v), yyjson_get_len(v)) : std::string(); }

std::optional<u64> hex_of(yyjson_val* v) {
    const std::string text = text_of(v);
    return is_hex(text, 16) ? foundation::parse_hex(text) : std::nullopt;
}

std::string json_text(std::string_view s) {
    std::string out = "\"";
    for (const char c : s) {
        if (c == '"' || c == '\\') out += '\\';
        if (static_cast<unsigned char>(c) < 0x20) {
            char esc[7];
            std::snprintf(esc, sizeof esc, "\\u%04x", static_cast<unsigned>(c));
            out += esc;
        } else {
            out += c;
        }
    }
    return out + "\"";
}

// Which of the runtime's rules the pack breaks; empty when none.
std::string broken_rule(const ContentPack& pack) {
    if (!is_pack_id(pack.id)) return "the id " + json_text(pack.id) + " is not one a content pack may have";
    if (pack.order > kMaxOrder) return "the order is above 1000000";
    if (pack.files.empty() || pack.files.size() > kMaxFiles) return "it lists " + std::to_string(pack.files.size()) + " files; 1 to 4096 fit";
    std::set<std::string>                manifests;
    std::map<std::string, std::set<u32>> parts;
    bool                                 libraries = false, programs = false;
    for (const auto& [name, file] : pack.files) {
        if (!is_hex(file.sha256, 64)) return name + " has no sha256";
        if (const auto manifest = after(name, kManifests); manifest && is_hex(*manifest, 16)) manifests.emplace(*manifest);
        else if (const auto part = package_part(name)) parts[part->first].insert(part->second);
        else if (library_script(name)) libraries = true;
        else if (program_script(name)) programs = true;
        else return name + " is not a file a content pack may hold";
    }
    if (libraries && programs) return "it holds scripts both as libraries and as programs, and no headset runtime takes both";
    for (const auto& [manifest, sha] : pack.base_manifests)
        if (!is_hex(manifest, 16) || !is_hex(sha, 64) || !manifests.contains(manifest)) return "the base manifest " + manifest + " is not in the pack, or has no sha256";
    // The game has no other way to a manifest of a map: one that is not laid over the game's own is never read.
    if (manifests.size() != 1 || pack.base_manifests.size() != 1) return "it must hold one manifest, made from one of the game's";
    if (parts.size() != 1 || !parts.contains(*manifests.begin())) return "its package parts are not those of its manifest";
    const std::set<u32>& numbers = parts.begin()->second;
    if (*numbers.rbegin() - *numbers.begin() + 1 != numbers.size()) return "a package part is missing between its first and its last";
    return {};
}

struct Sink {
    std::FILE* file{};
    u64        at{};
};
std::size_t write_at(void* opaque, mz_uint64 offset, const void* bytes, std::size_t n) {
    auto* sink = static_cast<Sink*>(opaque);
    if (sink->at != offset && _fseeki64(sink->file, static_cast<long long>(offset), SEEK_SET) != 0) return 0;
    const std::size_t wrote = std::fwrite(bytes, 1, n, sink->file);
    sink->at = offset + wrote;
    return wrote;
}

bool write_zip(const fs::path& to, std::span<const ContentMember> members) {
    Sink sink{_wfopen(to.c_str(), L"wb"), 0};
    if (sink.file == nullptr) return false;
    mz_zip_archive zip{};
    zip.m_pWrite = write_at;
    zip.m_pIO_opaque = &sink;
    bool ok = mz_zip_writer_init(&zip, 0) != MZ_FALSE;
    for (const ContentMember& m : members)
        ok = ok && mz_zip_writer_add_mem(&zip, m.name.c_str(), m.bytes.data(), m.bytes.size(), MZ_BEST_SPEED) != MZ_FALSE;
    ok = ok && mz_zip_writer_finalize_archive(&zip) != MZ_FALSE;
    mz_zip_writer_end(&zip);
    return std::fclose(sink.file) == 0 && ok;
}

}  // namespace

std::string content_pack_id(std::string_view map_name) {
    std::string id;
    for (const char c : map_name) {
        if (c >= 'A' && c <= 'Z') id += static_cast<char>(c - 'A' + 'a');
        else if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-') id += c;
        else id += '_';
    }
    return is_pack_id(id) ? id : "map_" + id;
}
std::string content_pack_file_name(std::string_view map_name) { return "content-" + content_pack_id(map_name) + ".zip"; }

std::string manifest_member(u64 manifest) { return std::string(kManifests) + key_spelling(HexKey(manifest)); }
std::string package_member(u64 manifest, u32 part) {
    return std::string(kPackages) + key_spelling(HexKey(manifest)) + "_" + std::to_string(part);
}
std::string library_member(u64 script) { return std::string(kLibraries) + "lib" + key_spelling(HexKey(script)) + ".so"; }

std::optional<u64> library_script(std::string_view member) {
    const auto name = after(member, kLibraries);
    if (!name || name->size() != 22 || !name->starts_with("lib") || !name->ends_with(".so") || !is_hex(name->substr(3, 16), 16)) return std::nullopt;
    return foundation::parse_hex(name->substr(3, 16));
}

std::string program_member(u64 script) { return std::string(kPrograms) + key_spelling(HexKey(script)) + ".ecsp"; }

std::optional<u64> program_script(std::string_view member) {
    const auto name = after(member, kPrograms);
    if (!name || name->size() != 21 || !name->ends_with(".ecsp") || !is_hex(name->substr(0, 16), 16)) return std::nullopt;
    return foundation::parse_hex(name->substr(0, 16));
}

std::string content_pack_json(const ContentPack& pack) {
    std::string out = "{\n  \"format\": 1,\n  \"id\": " + json_text(pack.id) + ",\n  \"version\": " + json_text(pack.version) +
                      ",\n  \"order\": " + std::to_string(pack.order) + ",\n  \"base_manifest_sha256\": {";
    const char* next = "";
    for (const auto& [manifest, sha] : pack.base_manifests) {
        out += next + json_text(manifest) + ": " + json_text(sha);
        next = ", ";
    }
    out += "},\n  \"files\": {";
    next = "\n    ";
    for (const auto& [name, file] : pack.files) {
        out += next + json_text(name) + ": {\"sha256\": " + json_text(file.sha256) + ", \"size\": " + std::to_string(file.size) + "}";
        next = ",\n    ";
    }
    out += "\n  },\n  \"echoconstruct\": {\n    \"replaces_level\": " + (pack.replaces_level ? json_text(*pack.replaces_level) : std::string("null")) +
           ",\n    \"swapped_rows\": [";
    next = "\n      ";
    for (const SwappedRow& row : pack.swapped) {
        const auto hex = [](u64 v) { return json_text(key_spelling(HexKey(v))); };
        out += next + std::string("{\"type\": ") + hex(row.stock.first) + ", \"stock\": " + hex(row.stock.second) + ", \"ours\": " + hex(row.ours.second) + "}";
        next = ",\n      ";
    }
    out += "]";
    if (pack.needs_combat)
        out += ",\n    \"needs_combat\": {\"version\": " + json_text(pack.needs_combat->version) + ", \"pack_json_sha256\": " + json_text(pack.needs_combat->pack_json_sha256) + "}";
    if (!pack.server_file_sha256.empty()) out += ",\n    " + json_text(kfclvl::kServerFileKey) + ": " + json_text(pack.server_file_sha256);
    return out + "\n  }\n}\n";
}

Result<ContentPack> parse_content_pack(std::string_view json) {
    const auto refuse = [](std::string what) { return Result<ContentPack>(std::vector{index_fault(std::move(what))}); };
    const std::unique_ptr<yyjson_doc, FreeDoc> doc(yyjson_read(json.data(), json.size(), 0));
    yyjson_val* const root = doc ? yyjson_doc_get_root(doc.get()) : nullptr;
    if (!yyjson_is_obj(root)) return refuse("it is not a JSON object");
    if (yyjson_get_uint(yyjson_obj_get(root, "format")) != 1) return refuse("the format is not 1");
    ContentPack pack;
    pack.id = text_of(yyjson_obj_get(root, "id"));
    pack.version = text_of(yyjson_obj_get(root, "version"));
    yyjson_val* const order = yyjson_obj_get(root, "order");
    if (!yyjson_is_uint(order) || yyjson_get_uint(order) > kMaxOrder) return refuse("the order is not a number from 0 to 1000000");
    pack.order = static_cast<u32>(yyjson_get_uint(order));

    std::size_t i = 0, n = 0;
    yyjson_val *key = nullptr, *value = nullptr;
    yyjson_val* const base = yyjson_obj_get(root, "base_manifest_sha256");
    yyjson_obj_foreach(base, i, n, key, value) pack.base_manifests.emplace(text_of(key), text_of(value));
    yyjson_val* const files = yyjson_obj_get(root, "files");
    yyjson_obj_foreach(files, i, n, key, value) {
        yyjson_val* const size = yyjson_obj_get(value, "size");
        if (!yyjson_is_uint(size)) return refuse(text_of(key) + " has no size");
        if (!pack.files.emplace(text_of(key), ContentPack::File{text_of(yyjson_obj_get(value, "sha256")), yyjson_get_uint(size)}).second)
            return refuse(text_of(key) + " is listed twice");
    }
    yyjson_val* const ours = yyjson_obj_get(root, "echoconstruct");
    if (yyjson_val* const level = yyjson_obj_get(ours, "replaces_level"); yyjson_is_str(level)) pack.replaces_level = text_of(level);
    yyjson_val* const swapped = yyjson_obj_get(ours, "swapped_rows");
    yyjson_arr_foreach(swapped, i, n, value) {
        const std::optional<u64> type = hex_of(yyjson_obj_get(value, "type")), stock = hex_of(yyjson_obj_get(value, "stock")), row = hex_of(yyjson_obj_get(value, "ours"));
        if (!type || !stock || !row) return refuse("a swapped row does not read");
        pack.swapped.push_back({{*type, *stock}, {*type, *row}});
    }
    if (yyjson_val* const combat = yyjson_obj_get(ours, "needs_combat")) {
        pack.needs_combat = {text_of(yyjson_obj_get(combat, "version")), text_of(yyjson_obj_get(combat, "pack_json_sha256"))};
        if (!is_hex(pack.needs_combat->pack_json_sha256, 64)) return refuse("the combat pack it needs has no sha256");
    }
    pack.server_file_sha256 = text_of(yyjson_obj_get(ours, std::string(kfclvl::kServerFileKey).c_str()));
    if (std::string broken = broken_rule(pack); !broken.empty()) return refuse(std::move(broken));
    return pack;
}

namespace {

// Gives a finished file its name, with the INSTALL.txt that names its sums.
bool move_into_place(const fs::path& partial, const fs::path& zip, const ContentPack& pack, std::string_view json) {
    const fs::path            steps = zip.parent_path() / "INSTALL.txt", new_steps = fs::path(steps).concat(L".partial");
    const Result<std::string> sum = script::sha256_of_file(partial);
    if (!sum.has_value()) return false;
    std::ofstream by_hand(new_steps, std::ios::binary | std::ios::trunc);
    by_hand << put_on_by_hand(pack, sum.value(), dist::digest_hex(dist::Digest::Sha256, {reinterpret_cast<const u8*>(json.data()), json.size()}));
    by_hand.close();
    std::error_code ec;
    if (by_hand) {
        fs::rename(partial, zip, ec);
        if (!ec) fs::rename(new_steps, steps, ec);
        if (!ec) return true;
    }
    fs::remove(new_steps, ec);
    return false;
}

}  // namespace

Status write_content_pack(const fs::path& zip, ContentPack pack, std::span<const ContentMember> members, const PackFileCheck& check) {
    pack.files.clear();
    u64 bytes = kMaxIndexBytes;
    for (const ContentMember& m : members) {
        bytes += m.bytes.size() + 256;
        if (!pack.files.emplace(m.name, ContentPack::File{dist::digest_hex(dist::Digest::Sha256, m.bytes), m.bytes.size()}).second)
            return refusal("The Quest pack holds " + m.name + " twice. This is an editor defect; please report it.", zip);
    }
    if (std::string broken = broken_rule(pack); !broken.empty())
        return refusal("The Quest pack would not load, because " + broken + ". This is an editor defect; please report it.", zip);
    if (bytes > kMaxZipBytes) return refusal("The map is too large for Quest: its file would pass 4 GB. Set a Quest texture cap or remove content.", zip);

    const std::string          json = content_pack_json(pack);
    std::vector<ContentMember> all{{std::string(kContentIndex), {reinterpret_cast<const u8*>(json.data()), json.size()}}};
    all.insert(all.end(), members.begin(), members.end());
    std::ranges::sort(std::ranges::subrange(all.begin() + 1, all.end()), {}, &ContentMember::name);
    const fs::path  partial = fs::path(zip).concat(L".partial");
    std::error_code ec;
    fs::create_directories(zip.parent_path(), ec);
    if (write_zip(partial, all)) {
        if (const Status passed = check ? check(partial) : Status{}; !passed.ok()) {
            fs::remove(partial, ec);
            return passed;
        }
        if (move_into_place(partial, zip, pack, json)) return {};
    }
    fs::remove(partial, ec);
    return refusal("Windows did not let the editor write " + path_utf8(zip) + ". Check the disk has room and try again; nothing was kept.", zip);
}

Status put_server_file_hash(const fs::path& zip, const std::string& sha256) {
    const fs::path partial = fs::path(zip).concat(L".partial");
    ContentPack    pack;
    std::string    json;
    const Status   copied = dist::copy_zip_changed(zip, partial, std::string(kContentIndex), [&](const std::string& old) {
        Result<ContentPack> read = parse_content_pack(old);
        if (!read.has_value()) return std::string();
        pack = std::move(read.value());
        pack.server_file_sha256 = sha256;
        return json = content_pack_json(pack);
    });
    if (!copied.ok()) return copied;
    if (move_into_place(partial, zip, pack, json)) return {};
    std::error_code ec;
    fs::remove(partial, ec);
    return refusal("Windows did not let the editor change " + path_utf8(zip) + ".", zip);
}

Result<ContentPack> unpack_content_pack(const fs::path& zip, const fs::path& folder) {
    std::error_code ec;
    bool            made = false;
    const auto      refuse = [&](std::string why) {
        std::error_code cleanup;
        if (made) fs::remove_all(folder, cleanup);
        return Result<ContentPack>(std::vector{Diagnostic{Severity::Blocking, "QUEST.PACK.CONTENT", std::move(why), path_utf8(zip), std::nullopt}});
    };
    if (fs::file_size(zip, ec) > kMaxZipBytes || ec) return refuse("The file can't be opened, or is larger than 4 GB.");
    made = fs::create_directories(folder, ec);
    if (!made) return refuse("It can't be unpacked to " + path_utf8(folder) + ".");
    Result<std::unique_ptr<script::Archive>> opened = open_zip_archive(zip);
    if (!opened.has_value()) return refuse("It is not a whole zip file.");
    script::Archive&                         archive = *opened.value();
    const std::vector<script::ArchiveEntry>& entries = archive.entries();
    const auto index = std::ranges::find(entries, kContentIndex, &script::ArchiveEntry::name);
    if (index == entries.end() || index->size > kMaxIndexBytes) return refuse("It holds no pack.json.");
    const auto place_of = [&](const script::ArchiveEntry& e) { return folder / path_from_utf8(e.name); };
    if (!archive.extract(static_cast<std::size_t>(index - entries.begin()), place_of(*index)).ok()) return refuse("pack.json is damaged.");
    const Result<std::vector<u8>> json = fs_bytes::read_all_bytes(place_of(*index));
    if (!json.has_value()) return refuse("pack.json does not read.");
    Result<ContentPack> pack = parse_content_pack({reinterpret_cast<const char*>(json.value().data()), json.value().size()});
    if (!pack.has_value()) return refuse(pack.diagnostics().front().message);

    const auto& files = pack.value().files;
    if (entries.size() != files.size() + 1) return refuse("It holds " + std::to_string(entries.size()) + " files, and pack.json lists " + std::to_string(files.size()) + ".");
    for (std::size_t i = 0; i < entries.size(); ++i) {
        if (entries[i].name == kContentIndex) continue;
        const auto listed = files.find(entries[i].name);   // a listed name can't leave the folder
        if (listed == files.end()) return refuse(entries[i].name + " is not in pack.json's list.");
        const fs::path place = place_of(entries[i]);
        fs::create_directories(place.parent_path(), ec);
        if (entries[i].size != listed->second.size || !archive.extract(i, place).ok()) return refuse(listed->first + " is damaged.");
        const Result<std::string> sum = script::sha256_of_file(place);
        if (!sum.has_value() || sum.value() != listed->second.sha256) return refuse(listed->first + " is not the file pack.json lists.");
    }
    return pack;
}

}  // namespace echo::quest

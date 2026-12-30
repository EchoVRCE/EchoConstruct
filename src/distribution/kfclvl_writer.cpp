#include <echo/distribution/play.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/distribution/stock_index.hpp>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <functional>
#include <set>
#include <system_error>

#include <echo/distribution/engine_mount.hpp>
#include <echo/distribution/install_detect.hpp>
#include <echo/distribution/kfclvl_format.hpp>
#include <echo/distribution/map_stock.hpp>
#include <echo/distribution/owned_dir.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/foundation/work_counters.hpp>

#include <miniz.h>
#include <zstd.h>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <bcrypt.h>
#pragma comment(lib, "bcrypt.lib")

namespace echo::dist {
namespace {

namespace fs = std::filesystem;

Diagnostic refusal(std::string code, std::string message, std::string subject = {}) {
    return {Severity::Blocking, "KFCLVL." + std::move(code), std::move(message), std::move(subject), {}};
}

Diagnostic export_refusal(std::string_view code, std::string message, std::string subject = {}) {
    return {Severity::Blocking, std::string(code), std::move(message), std::move(subject), {}};
}

std::string hex16(u64 value) {
    char text[17];
    std::snprintf(text, sizeof text, "%016llx", static_cast<unsigned long long>(value));
    return text;
}

std::string json_string(std::string_view text) {
    std::string out = "\"";
    for (char c : text) {
        const auto byte = static_cast<unsigned char>(c);
        if (c == '"' || c == '\\') {
            out += '\\';
            out += c;
        } else if (byte < 0x20) {
            char escaped[7];
            std::snprintf(escaped, sizeof escaped, "\\u%04x", byte);
            out += escaped;
        } else {
            out += c;
        }
    }
    return out + "\"";
}

Diagnostic stage_read_refusal(std::string message, std::string subject, const Result<std::vector<u8>>& read) {
    for (const Diagnostic& d : read.diagnostics()) message += "; " + d.message;
    return refusal("STAGE_READ", std::move(message), std::move(subject));
}

// write_engine_mount writes to disk; the pair is read back as zip members and the stage removed.
Result<BuiltPackage> build_win10_package(std::span<const ShippedRow> rows, u64 package_hash, const fs::path& stage,
                                         std::vector<Member>& members) {
    std::vector<MountArtifact> artifacts;
    BuiltPackage               built{package_hash, 0, {}};
    for (const ShippedRow& r : rows) {
        artifacts.push_back({r.type, r.name, r.bytes});
        built.rows.push_back({r.type, r.name, r.bytes.size(), digest_hex(Digest::Sha256, r.bytes)});
    }
    const Status wrote = write_engine_mount(artifacts, package_hash, stage, "win10");
    if (!wrote.ok()) {
        std::vector<Diagnostic> diags(wrote.diagnostics().begin(), wrote.diagnostics().end());
        return diags;
    }

    const std::string name = hex16(package_hash);
    const std::string prefix(kfclvl::kOverlayPlatformDir);
    Result<std::vector<u8>> manifest = fs_bytes::read_all_bytes_retrying(stage / "win10" / "manifests" / name);
    if (!manifest.has_value()) return std::vector{stage_read_refusal("the engine manifest just written cannot be read back", name, manifest)};
    members.push_back({prefix + "manifests/" + name, std::move(manifest.value())});

    for (u32 part = 0;; ++part) {
        const std::string part_name = name + "_" + std::to_string(part);
        const fs::path    part_path = stage / "win10" / "packages" / part_name;
        std::error_code   ec;
        if (!fs::exists(part_path, ec)) break;
        Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes_retrying(part_path);
        if (!bytes.has_value()) return std::vector{stage_read_refusal("a package part just written cannot be read back", part_name, bytes)};
        members.push_back({prefix + "packages/" + part_name, std::move(bytes.value())});
        built.parts = part + 1;
    }
    if (built.parts == 0) return std::vector{refusal("STAGE_EMPTY", "write_engine_mount produced no package part", name)};

    std::sort(built.rows.begin(), built.rows.end(), [](const PackageRow& a, const PackageRow& b) {
        return a.type_hash != b.type_hash ? a.type_hash < b.type_hash : a.resource_hash < b.resource_hash;
    });
    return built;
}

std::string package_json(const BuiltPackage& package) {
    std::string out = "{\n    \"package\": \"" + hex16(package.package_hash) + "\",\n    \"parts\": " +
                      std::to_string(package.parts) + ",\n    \"rows\": [";
    for (std::size_t i = 0; i < package.rows.size(); ++i) {
        const PackageRow& row = package.rows[i];
        out += i == 0 ? "\n" : ",\n";
        out += "      {\"type\": \"" + hex16(row.type_hash) + "\", \"name\": \"" + hex16(row.resource_hash) +
               "\", \"size\": " + std::to_string(row.size) + ", \"sha256\": \"" + row.sha256 + "\"}";
    }
    return out + "\n    ]\n  }";
}

struct ScriptRow {
    u64         asset_hash{};
    RowRole     role{};
    std::size_t size{};
    std::string sha256;
    const MapScript* game = nullptr;   // the row names a script of the game; the file holds no DLL
    bool             program{};
};

// One "scripts" row (docs/formats/map_scripts.md).
std::string script_row_json(const ScriptRow& s) {
    const std::string asset = "{\"asset\": \"" + hex16(s.asset_hash) + "\", ", sha = "\"sha256\": \"" + s.sha256 + "\"}";
    if (s.program) return asset + "\"kind\": \"program\", " + sha;
    if (s.game == nullptr) {
        return asset + "\"role\": \"" + (s.role == RowRole::Add ? "add" : "override") + "\", \"size\": " + std::to_string(s.size) + ", " + sha;
    }
    std::string renames;
    for (const kfclvl::LevelRename& r : s.game->level_from) {
        renames += (renames.empty() ? "{\"from\": " : ", {\"from\": ") + json_string(r.from) + ", \"to\": " + json_string(r.to) + "}";
    }
    return asset + "\"kind\": \"game\", \"source\": \"" + hex16(s.game->game_script) + "\", \"level_from\": [" + renames + "], " + sha;
}

// What decides the manifest beyond the rows: the replacement flag and the chain hashes.
struct Identity {
    bool replaces_stock{};
    u64  parent_hash{};         // 0 when the map has no parent (a replacement of the root)
    u64  clone_source_hash{};   // 0 when the map is not a clone
};

std::string manifest_json(kfclvl::MapPlatform platform, const MapFile& map, const Identity& identity, const BuiltPackage& adds,
                          const std::vector<kfclvl::format2::OverrideEntry>& overrides,
                          const std::vector<kfclvl::format2::ConfigRedirect>& redirects, const std::vector<ScriptRow>& scripts,
                          const std::vector<Member>& members, const std::vector<std::string>& member_sha256, bool has_thumbnail) {
    std::string gametypes;
    for (const std::string& g : map.gametypes) gametypes += (gametypes.empty() ? "" : ", ") + json_string(g);

    std::string override_rows;
    for (const kfclvl::format2::OverrideEntry& o : overrides) {
        override_rows += override_rows.empty() ? "\n" : ",\n";
        override_rows += "    {\"type\": \"" + hex16(o.type) + "\", \"name\": \"" + hex16(o.name) + "\", \"alias\": \"" + hex16(o.alias) + "\"}";
    }
    std::string redirect_rows;
    for (const kfclvl::format2::ConfigRedirect& r : redirects) {
        redirect_rows += redirect_rows.empty() ? "\n" : ",\n";
        redirect_rows += "    {\"key\": \"" + hex16(r.key) + "\", \"alias\": \"" + hex16(r.alias) + "\"}";
    }
    std::string script_rows;
    for (const ScriptRow& s : scripts) {
        script_rows += script_rows.empty() ? "\n" : ",\n";
        script_rows += "    " + script_row_json(s);
    }
    std::string member_rows;
    for (std::size_t i = 0; i < members.size(); ++i) {
        member_rows += member_rows.empty() ? "\n" : ",\n";
        member_rows += "    {\"path\": " + json_string(members[i].path) + ", \"size\": " +
                       std::to_string(members[i].bytes.size()) + ", \"sha256\": \"" + member_sha256[i] + "\"}";
    }
    const auto list = [](const std::string& rows) { return "[" + rows + (rows.empty() ? "" : "\n  ") + "]"; };

    const bool        by_name = std::ranges::any_of(scripts, [](const ScriptRow& s) { return s.game != nullptr || s.program; });
    const std::string loader_api = std::to_string(by_name ? kfclvl::format2::kScriptNamesLoaderApi : kfclvl::format2::kPlainMapLoaderApi);

    // The order is kfclvl::format2::kManifestKeys.
    std::string out = "{\n";
    out += "  \"format\": " + std::to_string(kfclvl::format2::kFormatVersion) + ",\n";
    out += "  \"name\": " + json_string(map.name) + ",\n";
    out += "  \"level_hash\": \"" + hex16(static_cast<u64>(rad_hash(map.name))) + "\",\n";
    out += "  \"parent\": " + json_string(map.parent) + ",\n";
    out += "  \"parent_hash\": \"" + hex16(identity.parent_hash) + "\",\n";
    out += "  \"gametypes\": [" + gametypes + "],\n";
    out += "  \"author\": " + json_string(map.author) + ",\n";
    out += "  \"version\": " + json_string(map.version) + ",\n";
    out += "  \"loader_min\": " + loader_api + ",\n";
    out += "  \"loader_max\": " + loader_api + ",\n";
    out += "  \"replaces_stock\": " + std::string(identity.replaces_stock ? "true" : "false") + ",\n";
    out += "  \"clone_source_hash\": \"" + hex16(identity.clone_source_hash) + "\",\n";
    out += "  \"adds\": " + package_json(adds) + ",\n";
    out += "  \"overrides\": " + list(override_rows) + ",\n";
    out += "  \"config_redirects\": " + list(redirect_rows) + ",\n";
    out += "  \"scripts\": " + list(script_rows) + ",\n";
    out += "  \"members\": " + list(member_rows) + ",\n";
    const kfclvl::EngineLimits& limits = map.engine_limits;
    const bool android = platform == kfclvl::MapPlatform::Android;
    std::vector<std::string> optional_keys;
    if (!map.submode.empty()) optional_keys.push_back("\"" + std::string(kfclvl::kSubmodeKey) + "\": " + json_string(map.submode));
    // Only when asked for (D2c 10.1); the loader reads it by name. The numbers size the PC engine, so Quest omits them.
    if (limits.any() && !android) {
        optional_keys.push_back("\"" + std::string(kfclvl::kEngineLimitsKey) + "\": {\"thread_scratch_mb\": " +
                                std::to_string(limits.thread_scratch_mb) +
                                ", \"physics_zone_stack_mb\": " + std::to_string(limits.physics_zone_stack_mb) +
                                ", \"stack_max_allocs\": " + std::to_string(limits.stack_max_allocs) + "}");
    }
    if (!map.made_with.empty())
        optional_keys.push_back("\"" + std::string(kfclvl::kMadeWithKey) + "\": " + json_string(map.made_with));
    // After every known key, where PC loaders skip unknown keys; the PC file never has it.
    if (android) optional_keys.push_back("\"" + std::string(kfclvl::kPlatformKey) + "\": \"android\"");
    out += "  \"thumbnail\": " + json_string(has_thumbnail ? kfclvl::kThumbnailMember : "");
    for (const std::string& key : optional_keys) out += ",\n  " + key;
    return out + "\n}\n";
}

// Each member is deflated and kept that way only if it shrank (the per-member STORE/DEFLATE probe). With
// `probe_large`, a member over 16 MiB whose first 4 MiB deflate by under 2% is stored without deflating it whole:
// ASTC does not compress, and deflating hundreds of MB of it costs seconds for nothing.
struct SpillFile {
    HANDLE handle = INVALID_HANDLE_VALUE;
    u64    size = 0;
    SpillFile(const SpillFile&) = delete;
    SpillFile& operator=(const SpillFile&) = delete;
    explicit SpillFile(const fs::path& path)
        : handle(CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                             FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr)) {}
    ~SpillFile() {
        if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
    }
};

mz_bool append_to_spill(const void* bytes, int n, void* opaque) {
    auto* spill = static_cast<SpillFile*>(opaque);
    DWORD wrote = 0;
    if (!WriteFile(spill->handle, bytes, static_cast<DWORD>(n), &wrote, nullptr) || wrote != static_cast<DWORD>(n)) return MZ_FALSE;
    spill->size += wrote;
    return MZ_TRUE;
}

enum class SpilledDeflate { Added, Failed, Unavailable };

// A package part runs to a gigabyte: its deflate stream goes to a delete-on-close file and is added back through a
// read-only mapping, so the member and its compressed copy never sit in memory together. The stream is the one
// tdefl_compress_mem_to_heap makes; Unavailable (nothing written to the zip) when the file cannot be used.
SpilledDeflate add_deflated_via_file(mz_zip_archive& zip, const Member& m, const fs::path& spill_path, mz_uint deflate_flags,
                                     mz_uint compressed_flags, mz_uint stored_flags) {
    SpillFile spill(spill_path);
    if (spill.handle == INVALID_HANDLE_VALUE) return SpilledDeflate::Unavailable;
    if (!tdefl_compress_mem_to_output(m.bytes.data(), m.bytes.size(), append_to_spill, &spill, static_cast<int>(deflate_flags))) {
        return SpilledDeflate::Unavailable;
    }
    bool added = false;
    if (spill.size < m.bytes.size()) {
        HANDLE      mapping = CreateFileMappingW(spill.handle, nullptr, PAGE_READONLY, 0, 0, nullptr);
        const void* view = mapping != nullptr ? MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0) : nullptr;
        if (view != nullptr) {
            const auto crc = static_cast<mz_uint32>(mz_crc32(MZ_CRC32_INIT, m.bytes.data(), m.bytes.size()));
            added = mz_zip_writer_add_mem_ex_v2(&zip, m.path.c_str(), view, static_cast<std::size_t>(spill.size), nullptr, 0,
                                                compressed_flags, m.bytes.size(), crc, nullptr, nullptr, 0, nullptr, 0);
            UnmapViewOfFile(view);
        }
        if (mapping != nullptr) CloseHandle(mapping);
        if (view == nullptr) return SpilledDeflate::Unavailable;
    } else {
        added = mz_zip_writer_add_mem_ex_v2(&zip, m.path.c_str(), m.bytes.data(), m.bytes.size(), nullptr, 0, stored_flags, 0, 0,
                                            nullptr, nullptr, 0, nullptr, 0);
    }
    return added ? SpilledDeflate::Added : SpilledDeflate::Failed;
}

// spill: the streamed form's file for a large member's deflate stream (and the store probe); null for the in-memory form.
bool add_member(mz_zip_archive& zip, const Member& m, const fs::path* spill) {
    const bool probe_large = spill != nullptr;
    constexpr mz_uint kStoredFlags = static_cast<mz_uint>(MZ_NO_COMPRESSION) | static_cast<mz_uint>(MZ_ZIP_FLAG_ASCII_FILENAME);
    constexpr mz_uint kCompressedFlags =
        static_cast<mz_uint>(MZ_ZIP_FLAG_COMPRESSED_DATA) | static_cast<mz_uint>(MZ_ZIP_FLAG_ASCII_FILENAME);
    // Level 1 over level 6 on dyson's 72 MB: 1.05 s vs 2.7 s for a file 5% larger. Export is in B9.
    const mz_uint deflate_flags =
        tdefl_create_comp_flags_from_zip_params(MZ_BEST_SPEED, -MZ_DEFAULT_WINDOW_BITS, MZ_DEFAULT_STRATEGY);
    constexpr std::size_t kProbeFrom = std::size_t{16} << 20;
    constexpr std::size_t kProbeBytes = std::size_t{4} << 20;

    bool deflate = !m.bytes.empty();
    if (deflate && probe_large && m.bytes.size() > kProbeFrom) {
        std::size_t probe_size = 0;
        void* probe = tdefl_compress_mem_to_heap(m.bytes.data(), kProbeBytes, &probe_size, static_cast<int>(deflate_flags));
        deflate = probe != nullptr && probe_size * 50 < kProbeBytes * 49;
        mz_free(probe);
        if (deflate) {
            const SpilledDeflate spilled = add_deflated_via_file(zip, m, *spill, deflate_flags, kCompressedFlags, kStoredFlags);
            if (spilled != SpilledDeflate::Unavailable) return spilled == SpilledDeflate::Added;
        }
    }
    std::size_t compressed_size = 0;
    void*       compressed = deflate ? tdefl_compress_mem_to_heap(m.bytes.data(), m.bytes.size(), &compressed_size,
                                                                   static_cast<int>(deflate_flags))
                                     : nullptr;
    bool added = false;
    if (compressed != nullptr && compressed_size < m.bytes.size()) {
        const auto crc = static_cast<mz_uint32>(mz_crc32(MZ_CRC32_INIT, m.bytes.data(), m.bytes.size()));
        added = mz_zip_writer_add_mem_ex_v2(&zip, m.path.c_str(), compressed, compressed_size, nullptr, 0, kCompressedFlags,
                                            m.bytes.size(), crc, nullptr, nullptr, 0, nullptr, 0);
    } else {
        added = mz_zip_writer_add_mem_ex_v2(&zip, m.path.c_str(), m.bytes.data(), m.bytes.size(), nullptr, 0, kStoredFlags, 0, 0,
                                            nullptr, nullptr, 0, nullptr, 0);
    }
    mz_free(compressed);
    return added;
}

std::string info_json(const MapFile& map) {
    std::string tags;
    for (const std::string& t : map.tags) tags += (tags.empty() ? "" : ", ") + json_string(t);
    return "{\n  \"title\": " + json_string(map.title) + ",\n  \"description\": " + json_string(map.description) +
           ",\n  \"tags\": [" + tags + "]\n}\n";
}

Result<std::vector<u8>> zip_members(const std::vector<Member>& members) {
    u64 total = 0;
    for (const Member& m : members) total += m.bytes.size() + 128;
    // zip64 would be needed past 4 GiB, and the format has none.
    if (total >= 0xF0000000ull) return std::vector{refusal("TOO_LARGE", "the map file would exceed the 4 GiB zip limit")};

    mz_zip_archive zip{};
    if (!mz_zip_writer_init_heap(&zip, 0, static_cast<size_t>(total / 2 + 4096))) {
        return std::vector{refusal("ZIP", "the zip writer could not start")};
    }
    for (const Member& m : members) {
        if (!add_member(zip, m, nullptr)) {
            mz_zip_writer_end(&zip);
            return std::vector{refusal("ZIP", "the zip writer refused a member", m.path)};
        }
    }

    void*  archive = nullptr;
    size_t archive_size = 0;
    if (!mz_zip_writer_finalize_heap_archive(&zip, &archive, &archive_size)) {
        mz_zip_writer_end(&zip);
        return std::vector{refusal("ZIP", "the zip writer could not finish the archive")};
    }
    const auto*     first = static_cast<const u8*>(archive);
    std::vector<u8> out(first, first + archive_size);
    mz_zip_writer_end(&zip);   // frees the heap archive too
    return out;
}

Status validate(const MapFile& map, kfclvl::MapPlatform platform) {
    Status status;
    // Quest scripts are StreamingScriptAndroid rows inside the package (Q7), never overlay DLLs.
    if (platform == kfclvl::MapPlatform::Android && !map.scripts.empty()) {
        status.add(refusal("SCRIPTS_ANDROID", "a Quest map carries its scripts as package rows, not as DLLs", map.name));
    }
    if (!kfclvl::is_valid_map_name(map.name)) {
        status.add(refusal("NAME", "a map name is lower-case letters, digits and '_', starts with a letter, at most 63 characters", map.name));
    }
    if (map.gametypes.empty()) status.add(refusal("GAMETYPE", "the map names no gametype", map.name));
    if (!map.thumbnail_png.empty()) {
        const std::optional<PngSize> png = png_size(map.thumbnail_png);
        if (!png) {
            status.add(refusal("THUMBNAIL", "the map's picture is not a PNG file", map.name));
        } else if (png->width == 0 || png->height == 0 || png->width > kMaxThumbnailSide || png->height > kMaxThumbnailSide
                   || map.thumbnail_png.size() > kMaxThumbnailBytes) {
            status.add(refusal("THUMBNAIL", "the map's picture must be at most 2048 x 2048 pixels and 4 MB", map.name));
        }
    }
    const auto has_control = [](std::string_view text) {
        return std::any_of(text.begin(), text.end(), [](char c) { return static_cast<unsigned char>(c) < 0x20; });
    };
    if (map.version.empty() || map.version.size() > kMaxVersionLength || has_control(map.version)) {
        status.add(refusal("VERSION", "a map version is 1 to 32 characters on one line, like 1 or 1.2", map.version));
    }
    if (map.author.size() > kMaxAuthorLength || has_control(map.author)) {
        status.add(refusal("AUTHOR", "an author is at most 127 characters on one line", map.name));
    }
    if (map.title.size() > kMaxTitleLength || has_control(map.title)) {
        status.add(refusal("TITLE", "a map title is at most 64 characters on one line", map.name));
    }
    if (map.description.size() > kMaxDescriptionLength) {
        status.add(refusal("DESCRIPTION", "a map description is at most 1000 characters", map.name));
    }
    if (map.tags.size() > kMaxTags) status.add(refusal("TAGS", "a map has at most 8 tags", map.name));
    for (const std::string& tag : map.tags) {
        if (tag.empty() || tag.size() > kMaxTagLength || has_control(tag) || tag.find(',') != std::string::npos) {
            status.add(refusal("TAGS", "a tag is 1 to 24 characters without commas", tag));
        }
    }
    if (!map.submode.empty() && !kfclvl::is_submode(map.submode)) {
        status.add(refusal("SUBMODE", "the sub-mode '" + map.submode + "' is not payload or capture_point", map.name));
    }
    for (const std::string& g : map.gametypes) {
        if (!kfclvl::is_valid_gametype(g)) status.add(refusal("GAMETYPE", "a gametype is letters, digits, '_' and '.'", g));
    }

    std::vector<std::pair<u64, u64>> keys;
    for (const MapResource& r : map.resources) {   // a zero-byte resource is valid: stock levels ship them
        keys.emplace_back(r.type_hash, r.resource_hash);
    }
    std::sort(keys.begin(), keys.end());
    if (const auto dup = std::adjacent_find(keys.begin(), keys.end()); dup != keys.end()) {
        status.add(refusal("DUPLICATE_KEY", "the same resource key appears twice", hex16(dup->first) + "." + hex16(dup->second)));
    }

    std::vector<u64> assets;
    for (const MapScript& s : map.scripts) {
        if (s.program.empty() && (s.dll.size() < 2 || s.dll[0] != 'M' || s.dll[1] != 'Z')) {
            status.add(refusal("SCRIPT_NOT_DLL", "a script is not a PE file", hex16(s.asset_hash)));
        }
        assets.push_back(s.asset_hash);
    }
    std::sort(assets.begin(), assets.end());
    if (const auto dup = std::adjacent_find(assets.begin(), assets.end()); dup != assets.end()) {
        status.add(refusal("DUPLICATE_SCRIPT", "the same script asset appears twice", hex16(*dup)));
    }

    const u64 adds_id = static_cast<u64>(rad_hash(map.name));
    if (adds_id == kfclvl::kStockManifestMain || adds_id == kfclvl::kStockManifestAux) {
        status.add(refusal("STOCK_PACKAGE_ID", "the map's package id is a stock manifest id; rename the map", map.name));
    }
    if (map.config_redirects.size() > kfclvl::format2::kMaxConfigRedirects) {
        status.add(refusal("CONFIG_REDIRECTS", "a map redirects at most " + std::to_string(kfclvl::format2::kMaxConfigRedirects) + " JsonConfig keys", map.name));
    }
    return status;
}

std::optional<levels::Scope> replacement_scope(const MapStock& stock, std::string_view level) {
    const std::optional<StockLevelInfo> info = stock.level(level);
    return info ? std::optional(info->scope) : std::nullopt;
}

// Replacement flag, parent and clone source against the roster (R4, m6, re-audit N4).
Result<Identity> identity_of(const MapFile& map, const MapStock& stock) {
    const u64                level_hash = static_cast<u64>(rad_hash(map.name));
    const std::optional<u64> replaced_parent = stock.stock_parent(level_hash);
    Identity                 identity;
    identity.replaces_stock = replaced_parent.has_value();
    identity.parent_hash = map.parent.empty() ? 0 : static_cast<u64>(rad_hash(map.parent));
    if (identity.replaces_stock) {
        if (!map.force_replace_stock) {
            return std::vector{export_refusal(export_codes::kReplacesStockNeedsAck,
                                              replaces_stock_warning(map.name, replacement_scope(stock, map.name)) +
                                                  " Tick \"I understand: replace " + map.name +
                                                  "\" (or pass --force-replace-stock) to export it.",
                                              map.name)};
        }
        if (identity.parent_hash != *replaced_parent) {
            return std::vector{export_refusal(export_codes::kCustomParent,
                                              "A replacement of " + map.name + " must load under that level's own parent (" +
                                                  (*replaced_parent == 0 ? std::string("none") : "0x" + hex16(*replaced_parent)) +
                                                  "), not '" + map.parent + "'.",
                                              map.name)};
        }
    } else if (map.parent.empty() || !stock.stock_parent(identity.parent_hash)) {
        return std::vector{export_refusal(export_codes::kCustomParent,
                                          "A map must load under a level the game ships; '" + map.parent + "' is not one.", map.name)};
    }
    if (!map.clone_source.empty()) {
        identity.clone_source_hash = static_cast<u64>(rad_hash(map.clone_source));
        if (!stock.stock_parent(identity.clone_source_hash)) {
            return std::vector{refusal("CLONE_SOURCE", "the level a map was cloned from must be a level the game ships", map.clone_source)};
        }
    }
    return identity;
}

template <class T>
std::vector<Diagnostic> diagnostics_of(const Result<T>& failed) {
    return {failed.diagnostics().begin(), failed.diagnostics().end()};
}

// The loader reads every alias from the manifest and never derives one (kfclvl_format.hpp), so when a changed stock
// file's map-scoped name is taken, the next free salt under the same map name serves, with an Info. The map keeps
// its name: a stock-named map stays the stock replacement the user chose.
Result<u64> free_alias(std::string_view map_name, u64 stock_name, const std::function<bool(u64)>& taken,
                       std::vector<Diagnostic>& notes, const std::string& subject) {
    Result<keys::MapScopedKey> alias = keys::override_alias(map_name, stock_name);
    if (!alias.has_value()) return diagnostics_of(alias);
    if (!taken(static_cast<u64>(alias.value().hash))) return static_cast<u64>(alias.value().hash);
    const std::string scope = perf::mutant("rename-stock") ? std::string(map_name) + "_custom" : std::string(map_name);
    for (int salt = 1; salt < 1000; ++salt) {
        Result<keys::MapScopedKey> salted = keys::map_scoped(scope, "override/" + hex16(stock_name) + "/" + std::to_string(salt));
        if (!salted.has_value()) return diagnostics_of(salted);
        const u64 hash = static_cast<u64>(salted.value().hash);
        if (taken(hash)) continue;
        notes.push_back({Severity::Info, std::string(export_codes::kAliasCollision),
                         "A changed file's map-scoped name (" + subject + ") is also a name the game ships, so the export "
                             "gave it a fresh one. Nothing to do.",
                         subject, {}});
        return hash;
    }
    return std::vector{export_refusal(export_codes::kAliasCollision,
                                      "A changed file's map-scoped name and 999 fresh ones are all names the game ships; rename the map.",
                                      subject)};
}

struct PackfileRename {
    u64  stock{};
    u64  alias{};
    bool streamed{};   // some texture of the map streams from it
};

// Texture mips stream by packfile names read out of the texture's bytes, which no redirect reaches
// (P0b-F16). So a stock packfile with changed bytes ships under its map-scoped name, as do its
// stock-named twins of the other packfile type, and every texture of the map that streams from it
// is repointed there; a repointed stock texture then ships as an ordinary override. `owned` holds
// the repointed texture bytes the returned spans point into.
Result<std::vector<MapResource>> repoint_changed_packfiles(const MapFile& map, const MapStock& stock, const MapPlatformOps& ops,
                                                           std::vector<std::vector<u8>>& owned, std::vector<Diagnostic>& notes) {
    const auto is_texture_packfile_type = [&ops](u64 type) { return type == ops.packfile_type || type == ops.packfile_cache_type; };
    std::vector<PackfileRename> renames;
    for (const MapResource& r : map.resources) {
        if (!is_texture_packfile_type(r.type_hash) || !stock.contains(r.type_hash, r.resource_hash)) continue;
        Result<bool> same = stock.same_bytes(r.type_hash, r.resource_hash, r.bytes);
        if (!same.has_value()) return diagnostics_of(same);
        if (same.value()) continue;
        const auto taken = [&](u64 h) {
            return stock.contains(ops.packfile_type, h) || stock.contains(ops.packfile_cache_type, h)
                   || std::ranges::any_of(renames, [&](const PackfileRename& p) { return p.alias == h && p.stock != r.resource_hash; });
        };
        Result<u64> alias = free_alias(map.name, r.resource_hash, taken, notes, hex16(r.type_hash) + "." + hex16(r.resource_hash));
        if (!alias.has_value()) return diagnostics_of(alias);
        renames.push_back({r.resource_hash, alias.value()});
    }
    if (renames.empty()) return map.resources;
    std::sort(renames.begin(), renames.end(), [](const PackfileRename& a, const PackfileRename& b) { return a.stock < b.stock; });
    renames.erase(std::unique(renames.begin(), renames.end(), [](const PackfileRename& a, const PackfileRename& b) { return a.stock == b.stock; }),
                  renames.end());
    const auto rename_of = [&renames](u64 name) -> PackfileRename* {
        const auto at = std::lower_bound(renames.begin(), renames.end(), name, [](const PackfileRename& r, u64 n) { return r.stock < n; });
        return at != renames.end() && at->stock == name ? &*at : nullptr;
    };

    std::vector<MapResource> resources = map.resources;
    std::vector<std::pair<u64, u64>> shipped_twins;
    for (MapResource& r : resources) {
        if (is_texture_packfile_type(r.type_hash)) {
            if (const PackfileRename* rename = rename_of(r.resource_hash)) {
                shipped_twins.emplace_back(r.type_hash, r.resource_hash);
                r.resource_hash = rename->alias;
            }
            continue;
        }
        constexpr std::size_t kSlotBytes = sizeof(u64);
        // The Android texture keeps the PC header's 16 packfile-name slots at +0 (texture_quest_format.hpp).
        if (r.type_hash != ops.texture_type || r.bytes.size() < kfclvl::format2::kTextureStreamedSlots * kSlotBytes) continue;
        std::vector<u8>* repointed = nullptr;
        for (std::size_t slot = 0; slot < kfclvl::format2::kTextureStreamedSlots; ++slot) {
            u64 name;
            std::memcpy(&name, r.bytes.data() + slot * kSlotBytes, kSlotBytes);
            PackfileRename* rename = rename_of(name);
            if (rename == nullptr) continue;
            if (repointed == nullptr) repointed = &owned.emplace_back(r.bytes.begin(), r.bytes.end());
            std::memcpy(repointed->data() + slot * kSlotBytes, &rename->alias, kSlotBytes);
            rename->streamed = true;
        }
        if (repointed != nullptr) r.bytes = *repointed;
    }

    std::sort(shipped_twins.begin(), shipped_twins.end());
    for (const PackfileRename& rename : renames) {
        const std::string subject = hex16(ops.packfile_type) + "." + hex16(rename.stock);
        if (!rename.streamed) {
            return std::vector{export_refusal(export_codes::kPackfileStockName,
                                              "A changed texture packfile is not streamed by any texture of the map, so the game would never read "
                                              "the map's copy. Export the texture that uses it along with it.",
                                              subject)};
        }
        for (const u64 type : {ops.packfile_type, ops.packfile_cache_type}) {
            if (stock.contains(type, rename.stock) && !std::binary_search(shipped_twins.begin(), shipped_twins.end(), std::pair(type, rename.stock))) {
                return std::vector{export_refusal(export_codes::kPackfileStockName,
                                                  "A changed texture packfile moves to a map-scoped name, but the map lacks its other half that the "
                                                  "game ships under the same name.",
                                                  hex16(type) + "." + hex16(rename.stock))};
            }
        }
    }
    return resources;
}

}  // namespace

std::string digest_hex(Digest kind, std::span<const u8> bytes) {
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    const wchar_t*    id = kind == Digest::Md5 ? BCRYPT_MD5_ALGORITHM : BCRYPT_SHA256_ALGORITHM;
    const ULONG       length = kind == Digest::Md5 ? 16 : 32;
    if (BCryptOpenAlgorithmProvider(&algorithm, id, nullptr, 0) != 0) return {};

    UCHAR              digest[32]{};
    BCRYPT_HASH_HANDLE hash = nullptr;
    bool               ok = BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0) == 0;
    constexpr std::size_t kChunk = 1u << 30;   // BCryptHashData takes a ULONG length
    for (std::size_t at = 0; ok && at < bytes.size(); at += kChunk) {
        const auto chunk = static_cast<ULONG>(std::min(kChunk, bytes.size() - at));
        ok = BCryptHashData(hash, const_cast<PUCHAR>(bytes.data() + at), chunk, 0) == 0;
    }
    ok = ok && BCryptFinishHash(hash, digest, length, 0) == 0;
    if (hash != nullptr) BCryptDestroyHash(hash);
    BCryptCloseAlgorithmProvider(algorithm, 0);
    if (!ok) return {};

    std::string out;
    for (ULONG i = 0; i < length; ++i) {
        char pair[3];
        std::snprintf(pair, sizeof pair, "%02x", digest[i]);
        out += pair;
    }
    return out;
}

std::optional<PngSize> png_size(std::span<const u8> bytes) {
    static constexpr u8 kSignature[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    if (bytes.size() < 24 || !std::equal(std::begin(kSignature), std::end(kSignature), bytes.begin())
        || std::memcmp(bytes.data() + 12, "IHDR", 4) != 0) {
        return std::nullopt;
    }
    const auto be32 = [&bytes](std::size_t at) {
        return u32{bytes[at]} << 24 | u32{bytes[at + 1]} << 16 | u32{bytes[at + 2]} << 8 | u32{bytes[at + 3]};
    };
    return PngSize{be32(16), be32(20)};
}

namespace {

// What the zip is made of: manifest.json first, then the members in zip order, and the warnings a written file carries.
struct AssembledMap {
    std::vector<Member>     members;
    std::vector<Diagnostic> warnings;
};

Result<AssembledMap> assemble_map(const MapFile& map, const MapStock& stock, const MapPlatformOps& ops, const fs::path& scratch_dir) {
    if (Status valid = validate(map, ops.platform); !valid.ok()) {
        return std::vector<Diagnostic>(valid.diagnostics().begin(), valid.diagnostics().end());
    }
    Result<Identity> identity = identity_of(map, stock);
    if (!identity.has_value()) return std::vector<Diagnostic>(identity.diagnostics().begin(), identity.diagnostics().end());

    std::vector<std::vector<u8>>     repointed_bytes;
    std::vector<Diagnostic>          notes;
    Result<std::vector<MapResource>> resources = repoint_changed_packfiles(map, stock, ops, repointed_bytes, notes);
    if (!resources.has_value()) return diagnostics_of(resources);

    // M7: a stock key with the stock bytes is not shipped; any other stock key ships under its alias.
    std::vector<ShippedRow>                     rows;
    std::vector<kfclvl::format2::OverrideEntry> overrides;
    std::size_t                                 session_held = 0;
    std::set<std::pair<u64, u64>>               own_keys;   // the ADDS rows and the aliases given so far
    for (const MapResource& r : resources.value()) {
        if (!stock.contains(r.type_hash, r.resource_hash)) own_keys.emplace(r.type_hash, r.resource_hash);
    }
    for (const MapResource& r : resources.value()) {
        if (!stock.contains(r.type_hash, r.resource_hash)) {
            rows.push_back({r.type_hash, r.resource_hash, r.bytes});
            continue;
        }
        Result<bool> same = stock.same_bytes(r.type_hash, r.resource_hash, r.bytes);
        if (!same.has_value()) return std::vector<Diagnostic>(same.diagnostics().begin(), same.diagnostics().end());
        if (same.value()) continue;
        // The quest-map-overrides-global must-fail: the changed row replaces the stock row for every level.
        if (ops.platform == kfclvl::MapPlatform::Android && perf::mutant("quest-map-overrides-global")) {
            rows.push_back({r.type_hash, r.resource_hash, r.bytes});
            continue;
        }
        const auto taken = [&](u64 h) { return stock.contains(r.type_hash, h) || own_keys.contains({r.type_hash, h}); };
        Result<u64> alias = free_alias(map.name, r.resource_hash, taken, notes, hex16(r.type_hash) + "." + hex16(r.resource_hash));
        if (!alias.has_value()) return diagnostics_of(alias);
        const u64 alias_hash = alias.value();
        own_keys.emplace(r.type_hash, alias_hash);
        rows.push_back({r.type_hash, alias_hash, r.bytes});
        overrides.push_back({r.type_hash, r.resource_hash, alias_hash});
        session_held += stock.session_held(r.type_hash, r.resource_hash);
    }
    if (rows.empty()) {
        if (identity.value().replaces_stock) {
            return std::vector{export_refusal(export_codes::kNoChanges,
                                              "Every file of this replacement is the same as the game's own " + map.name +
                                                  ", so it would change nothing. Edit the level, or export it under a new name.",
                                              map.name)};
        }
        return std::vector{export_refusal(export_codes::kEmpty, "The map carries no resources.", map.name)};
    }
    {
        std::vector<std::pair<u64, u64>> keys;
        for (const ShippedRow& r : rows) keys.emplace_back(r.type, r.name);
        std::sort(keys.begin(), keys.end());
        if (const auto dup = std::adjacent_find(keys.begin(), keys.end()); dup != keys.end()) {
            return std::vector{export_refusal(export_codes::kAliasCollision, "A changed file's map-scoped name is also the name of another file of the map.",
                                              hex16(dup->first) + "." + hex16(dup->second))};
        }
    }
    std::sort(overrides.begin(), overrides.end(), [](const auto& a, const auto& b) { return a.type != b.type ? a.type < b.type : a.name < b.name; });

    std::vector<kfclvl::format2::ConfigRedirect> redirects = map.config_redirects;
    std::sort(redirects.begin(), redirects.end(), [](const auto& a, const auto& b) { return a.key < b.key; });
    for (const kfclvl::format2::ConfigRedirect& r : redirects) {
        const bool alias_shipped = std::any_of(rows.begin(), rows.end(), [&](const ShippedRow& row) { return row.name == r.alias; });
        if (r.alias == r.key || !alias_shipped) {
            return std::vector{refusal("CONFIG_REDIRECT", "a JsonConfig redirect must point at a key of the map's own", hex16(r.key) + "->" + hex16(r.alias))};
        }
    }

    const fs::path  stage = scratch_dir / ("kfclvl_stage_" + map.name);
    // The stage sits beside the user's chosen output file: a folder there of the same name is not the editor's.
    if (Status cleared = remove_owned_dir(stage); !cleared.ok()) return std::vector<Diagnostic>(cleared.diagnostics().begin(), cleared.diagnostics().end());
    if (Status made = make_owned_dir(stage); !made.ok()) return std::vector<Diagnostic>(made.diagnostics().begin(), made.diagnostics().end());
    std::vector<Member>  overlay;
    Result<BuiltPackage> adds = ops.build_package(rows, static_cast<u64>(rad_hash(map.name)), stage, overlay);
    (void)remove_owned_dir(stage);   // a stage left behind is cleared by the next export of this map
    if (!adds.has_value()) return std::vector<Diagnostic>(adds.diagnostics().begin(), adds.diagnostics().end());

    // A DLL is a script of an opened older map. Without a program beside it, the map stays one an older loader runs.
    const bool programs = std::ranges::any_of(map.scripts, [](const MapScript& s) { return !s.program.empty(); });
    const bool by_name = programs || std::ranges::all_of(map.scripts, [](const MapScript& s) { return s.game_script != 0; });
    std::vector<ScriptRow> scripts;
    for (const MapScript& s : map.scripts) {
        const bool                program = !s.program.empty(), game = !program && by_name && s.game_script != 0;
        const std::span<const u8> bytes = program ? s.program : s.dll;
        scripts.push_back({s.asset_hash, s.role, bytes.size(), digest_hex(Digest::Sha256, bytes), game ? &s : nullptr, program});
        if (game) continue;
        overlay.push_back({std::string(kfclvl::kOverlayScriptsDir) + hex16(s.asset_hash) + (program ? ".ecsp" : ".dll"),
                           std::vector<u8>(bytes.begin(), bytes.end())});
    }
    std::sort(scripts.begin(), scripts.end(), [](const ScriptRow& a, const ScriptRow& b) { return a.asset_hash < b.asset_hash; });
    std::sort(overlay.begin(), overlay.end(), [](const Member& a, const Member& b) { return a.path < b.path; });

    AssembledMap assembled;
    assembled.warnings = std::move(notes);
    std::vector<Member>& members = assembled.members;
    const bool has_thumbnail = !map.thumbnail_png.empty();
    if (has_thumbnail) {
        members.push_back({std::string(kfclvl::kThumbnailMember),
                           std::vector<u8>(map.thumbnail_png.begin(), map.thumbnail_png.end())});
    }
    if (!map.title.empty() || !map.description.empty() || !map.tags.empty()) {
        const std::string info = info_json(map);
        members.push_back({std::string(kfclvl::kInfoMember), std::vector<u8>(info.begin(), info.end())});
    }
    for (Member& m : overlay) members.push_back(std::move(m));

    std::vector<std::string> member_sha256;
    for (const Member& m : members) member_sha256.push_back(digest_hex(Digest::Sha256, m.bytes));
    bool digests_ok = std::none_of(member_sha256.begin(), member_sha256.end(), [](const std::string& d) { return d.empty(); });
    for (const ScriptRow& s : scripts) digests_ok = digests_ok && !s.sha256.empty();
    for (const PackageRow& row : adds.value().rows) digests_ok = digests_ok && !row.sha256.empty();
    if (!digests_ok) return std::vector{refusal("DIGEST", "SHA-256 is unavailable from Windows CNG, so the map file cannot list its hashes")};

    const std::string json = manifest_json(ops.platform, map, identity.value(), adds.value(), overrides, redirects, scripts, members,
                                           member_sha256, has_thumbnail);
    members.insert(members.begin(), Member{std::string(kfclvl::kManifestMember), std::vector<u8>(json.begin(), json.end())});
    const std::optional<levels::Scope> scope =
        identity.value().replaces_stock ? replacement_scope(stock, map.name) : std::optional(levels::Scope::Play);
    if (identity.value().replaces_stock) {
        assembled.warnings.push_back({Severity::Warning, std::string(export_codes::kReplacesStock), replaces_stock_warning(map.name, scope), map.name, {}});
    }
    // A Process-scoped replacement is live for the whole session, so its session-held changes apply everywhere.
    if (session_held > 0 && scope != levels::Scope::Process) {
        assembled.warnings.push_back({Severity::Warning, std::string(export_codes::kSessionHeld), session_held_warning(session_held), map.name, {}});
    }
    return assembled;
}

struct FileSink {
    std::FILE* file{};
    u64        at{};
};

std::size_t write_at(void* opaque, mz_uint64 offset, const void* data, std::size_t n) {
    auto* sink = static_cast<FileSink*>(opaque);
    if (offset != sink->at && _fseeki64(sink->file, static_cast<long long>(offset), SEEK_SET) != 0) return 0;
    const std::size_t wrote = std::fwrite(data, 1, n, sink->file);
    sink->at = offset + wrote;
    return wrote;
}

// The streamed form: each member goes into the file and is freed before the next, so the archive is never held in
// memory (an F1 arena is hundreds of MB of ASTC). The same members and flags as zip_members, plus the store probe;
// a large member's deflate stream waits in <file>.deflate, beside the file.
Status zip_members_to_file(std::vector<Member> members, const fs::path& file) {
    u64 total = 0;
    for (const Member& m : members) total += m.bytes.size() + 128;
    if (total >= 0xF0000000ull) return Status({refusal("TOO_LARGE", "the map file would exceed the 4 GiB zip limit")});

    fs::path deflate_spill = file;
    deflate_spill += ".deflate";
    FileSink sink{_wfopen(file.c_str(), L"wb"), 0};
    if (sink.file == nullptr) return Status({refusal("WRITE", "could not create the map file", echo::path_utf8(file))});
    mz_zip_archive zip{};
    zip.m_pWrite = write_at;
    zip.m_pIO_opaque = &sink;
    bool        ok = mz_zip_writer_init(&zip, 0);
    std::string failed_member;
    for (Member& m : members) {
        if (!ok) break;
        ok = add_member(zip, m, &deflate_spill);
        if (!ok) failed_member = m.path;
        std::vector<u8>().swap(m.bytes);
    }
    ok = ok && mz_zip_writer_finalize_archive(&zip);
    mz_zip_writer_end(&zip);
    ok = std::fclose(sink.file) == 0 && ok;
    if (!ok) {
        std::error_code ec;
        fs::remove(file, ec);
        return Status({refusal("ZIP", "the zip writer could not write the map file", failed_member.empty() ? echo::path_utf8(file) : failed_member)});
    }
    return {};
}

class StockIndexMapStock final : public MapStock {
public:
    explicit StockIndexMapStock(const StockIndex& stock) : stock_(stock) {}
    bool contains(u64 type, u64 name) const noexcept override { return stock_.contains(type, name); }
    Result<bool> same_bytes(u64 type, u64 name, std::span<const u8> bytes) const override { return stock_.same_bytes(type, name, bytes); }
    bool session_held(u64 type, u64 name) const noexcept override { return stock_.session_held(type, name); }
    std::optional<StockLevelInfo> level(std::string_view name) const override { return stock_.level(name); }
    std::optional<u64> stock_parent(u64 level_hash) const noexcept override { return stock_.stock_parent(level_hash); }

private:
    const StockIndex& stock_;
};

}  // namespace

const MapPlatformOps& win10_map_platform() {
    static const MapPlatformOps ops{kfclvl::MapPlatform::Win10,
                                    kfclvl::kOverlayPlatformDir,
                                    kfclvl::format2::kTypeRawTexturePackfile,
                                    kfclvl::format2::kTypeRawTexturePackfileCache,
                                    kfclvl::format2::kTypeTexture,
                                    build_win10_package};
    return ops;
}

Result<std::vector<u8>> build_map_file(const MapFile& map, const MapStock& stock, const MapPlatformOps& ops, const fs::path& scratch_dir) {
    Result<AssembledMap> assembled = assemble_map(map, stock, ops, scratch_dir);
    if (!assembled.has_value()) return diagnostics_of(assembled);
    Result<std::vector<u8>> file = zip_members(assembled.value().members);
    if (!file.has_value()) return file;
    for (Diagnostic& d : assembled.value().warnings) file.add(std::move(d));
    return file;
}

Status write_map_file(const MapFile& map, const MapStock& stock, const MapPlatformOps& ops, const fs::path& out_file) {
    // Written aside and renamed, so a failed export never leaves a half-written map where a good one was.
    fs::path partial = out_file;
    partial += ".partial";
    std::vector<Diagnostic> warnings;
    if (ops.platform == kfclvl::MapPlatform::Win10) {
        Result<std::vector<u8>> bytes = build_map_file(map, stock, ops, out_file.parent_path());
        warnings.assign(bytes.diagnostics().begin(), bytes.diagnostics().end());
        if (!bytes.has_value()) return Status(std::move(warnings));
        Status wrote = fs_bytes::write_all_bytes(partial, bytes.value());
        if (!wrote.ok()) return wrote;
    } else {
        Result<AssembledMap> assembled = assemble_map(map, stock, ops, out_file.parent_path());
        if (!assembled.has_value()) return Status(diagnostics_of(assembled));
        warnings = std::move(assembled.value().warnings);
        if (Status wrote = zip_members_to_file(std::move(assembled.value().members), partial); !wrote.ok()) return wrote;
    }
    std::error_code ec;
    fs::rename(partial, out_file, ec);
    if (ec) {
        fs::remove(partial, ec);
        return Status({refusal("RENAME", "could not move the finished map file into place", echo::path_utf8(out_file))});
    }
    return Status(std::move(warnings));
}

Result<std::vector<u8>> build_map_file(const MapFile& map, const StockIndex& stock, const fs::path& scratch_dir) {
    return build_map_file(map, StockIndexMapStock(stock), win10_map_platform(), scratch_dir);
}

Status write_map_file(const MapFile& map, const StockIndex& stock, const fs::path& out_file) {
    return write_map_file(map, StockIndexMapStock(stock), win10_map_platform(), out_file);
}

Result<std::string> read_map_manifest(const fs::path& kfclvl) {
    Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(kfclvl);
    if (!bytes.has_value()) return std::vector<Diagnostic>(bytes.diagnostics().begin(), bytes.diagnostics().end());
    mz_zip_archive zip{};
    if (!mz_zip_reader_init_mem(&zip, bytes.value().data(), bytes.value().size(), 0)) {
        return std::vector{refusal("NOT_A_MAP", "the file is not a map file (not a zip)", echo::path_utf8(kfclvl))};
    }
    // Every map file in the maps folders is read here, also ones other people made.
    constexpr mz_uint64      kMaxManifestBytes = 64ull << 20;
    std::size_t              size = 0;
    mz_zip_archive_file_stat stat{};
    const int  index = mz_zip_reader_locate_file(&zip, std::string(kfclvl::kManifestMember).c_str(), nullptr, 0);
    const bool readable = index >= 0 && mz_zip_reader_file_stat(&zip, static_cast<mz_uint>(index), &stat) && stat.m_uncomp_size <= kMaxManifestBytes;
    void*      text = readable ? mz_zip_reader_extract_to_heap(&zip, static_cast<mz_uint>(index), &size, 0) : nullptr;
    mz_zip_reader_end(&zip);
    if (text == nullptr) return std::vector{refusal("NOT_A_MAP", "the file has no manifest.json", echo::path_utf8(kfclvl))};
    std::string manifest(static_cast<const char*>(text), size);
    mz_free(text);

    const std::optional<std::uint64_t> format = kfclvl::format2::manifest_format(manifest);
    if (!format) return std::vector{refusal("NOT_A_MAP", "the file's manifest.json does not start with its format number", echo::path_utf8(kfclvl))};
    if (*format != kfclvl::format2::kFormatVersion) {
        return std::vector{refusal("WRONG_FORMAT", kfclvl::format2::wrong_format_sentence(echo::path_utf8(kfclvl.filename()), *format), echo::path_utf8(kfclvl))};
    }
    return manifest;
}

namespace {

std::size_t read_at(void* opaque, mz_uint64 offset, void* data, std::size_t n) {
    auto* file = static_cast<std::FILE*>(opaque);
    return _fseeki64(file, static_cast<long long>(offset), SEEK_SET) == 0 ? std::fread(data, 1, n, file) : 0;
}

bool copy_zip_changed(std::FILE* in, u64 in_bytes, std::FILE* out, const std::string& member, const std::function<std::string(std::string)>& change) {
    mz_zip_archive from{};
    from.m_pRead = read_at;
    from.m_pIO_opaque = in;
    if (!mz_zip_reader_init(&from, in_bytes, 0)) return false;
    FileSink       sink{out, 0};
    mz_zip_archive to{};
    to.m_pWrite = write_at;
    to.m_pIO_opaque = &sink;
    bool ok = mz_zip_writer_init(&to, 0), changed = false;
    for (mz_uint i = 0; ok && i < mz_zip_reader_get_num_files(&from); ++i) {
        char name[512];
        mz_zip_reader_get_filename(&from, i, name, sizeof name);
        if (name != member) {
            ok = mz_zip_writer_add_from_zip_reader(&to, &from, i);
            continue;
        }
        std::size_t size = 0;
        void*       bytes = mz_zip_reader_extract_to_heap(&from, i, &size, 0);
        const std::string text = bytes != nullptr ? change(std::string(static_cast<const char*>(bytes), size)) : std::string();
        mz_free(bytes);
        ok = changed = !text.empty() && add_member(to, {member, {text.begin(), text.end()}}, nullptr);
    }
    ok = ok && changed && mz_zip_writer_finalize_archive(&to);
    mz_zip_writer_end(&to);
    mz_zip_reader_end(&from);
    return ok;
}

}  // namespace

Status copy_zip_changed(const fs::path& from, const fs::path& to, const std::string& member, const std::function<std::string(std::string)>& change) {
    std::error_code ec;
    const u64       bytes = fs::file_size(from, ec);
    std::FILE*      in = ec ? nullptr : _wfopen(from.c_str(), L"rb");
    std::FILE*      out = in != nullptr ? _wfopen(to.c_str(), L"wb") : nullptr;
    bool            ok = out != nullptr && copy_zip_changed(in, bytes, out, member, change);
    if (in != nullptr) std::fclose(in);
    if (out != nullptr) {
        ok = std::fclose(out) == 0 && ok;   // a full disk may show only now
        if (!ok) fs::remove(to, ec);
    }
    return ok ? Status{} : Status({refusal("ZIP", "the file could not be written anew with its " + member + " changed", echo::path_utf8(from))});
}

Status put_server_file_hash(const fs::path& kfclvl, const std::string& sha256) {
    const fs::path partial = fs::path(kfclvl).concat(L".partial");
    const Status   copied = copy_zip_changed(kfclvl, partial, std::string(kfclvl::kManifestMember), [&](std::string manifest) {
        constexpr std::string_view kEnd = "\n}\n";   // manifest_json's
        if (!manifest.ends_with(kEnd)) return std::string();
        manifest.resize(manifest.size() - kEnd.size());
        return manifest + ",\n  \"" + std::string(kfclvl::kServerFileKey) + "\": " + json_string(sha256) + std::string(kEnd);
    });
    if (!copied.ok()) return copied;
    std::error_code ec;
    fs::rename(partial, kfclvl, ec);
    if (!ec) return {};
    std::error_code ignored;
    fs::remove(partial, ignored);
    return Status({refusal("RENAME", "could not move the finished map file into place", echo::path_utf8(kfclvl))});
}

Result<std::map<std::string, std::vector<u8>>> read_map_scripts(const fs::path& kfclvl) {
    Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(kfclvl);
    if (!bytes.has_value()) return std::vector<Diagnostic>(bytes.diagnostics().begin(), bytes.diagnostics().end());
    mz_zip_archive zip{};
    if (!mz_zip_reader_init_mem(&zip, bytes.value().data(), bytes.value().size(), 0)) {
        return std::vector{refusal("NOT_A_MAP", "the file is not a map file (not a zip)", echo::path_utf8(kfclvl))};
    }
    std::map<std::string, std::vector<u8>> scripts;
    bool                                   extracted = true;
    for (mz_uint i = 0; i < mz_zip_reader_get_num_files(&zip) && extracted; ++i) {
        char name[512];
        mz_zip_reader_get_filename(&zip, i, name, sizeof name);
        const std::string_view member(name);
        if (!member.starts_with(kfclvl::kOverlayScriptsDir) || !member.ends_with(".dll")) continue;
        std::size_t size = 0;
        void*       data = mz_zip_reader_extract_to_heap(&zip, i, &size, 0);
        extracted = data != nullptr;
        if (data == nullptr) break;
        scripts[std::string(member)].assign(static_cast<const u8*>(data), static_cast<const u8*>(data) + size);
        mz_free(data);
    }
    mz_zip_reader_end(&zip);
    if (!extracted) return std::vector{refusal("NOT_A_MAP", "a script DLL in the map file cannot be extracted", echo::path_utf8(kfclvl))};
    return scripts;
}

Result<MapRows> read_map_rows(const fs::path& kfclvl) {
    Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(kfclvl);
    if (!bytes.has_value()) return std::vector<Diagnostic>(bytes.diagnostics().begin(), bytes.diagnostics().end());
    mz_zip_archive zip{};
    if (!mz_zip_reader_init_mem(&zip, bytes.value().data(), bytes.value().size(), 0)) {
        return std::vector{refusal("NOT_A_MAP", "the file is not a map file (not a zip)", echo::path_utf8(kfclvl))};
    }
    const std::string manifests = std::string(kfclvl::kOverlayPlatformDir) + "manifests/";
    const std::string packages = std::string(kfclvl::kOverlayPlatformDir) + "packages/";
    std::map<std::string, std::vector<u8>> members;
    bool extracted = true;
    for (mz_uint i = 0; i < mz_zip_reader_get_num_files(&zip) && extracted; ++i) {
        char name[512];
        mz_zip_reader_get_filename(&zip, i, name, sizeof name);
        const std::string_view member(name);
        if (!member.starts_with(kfclvl::kOverlayPlatformDir)) continue;
        std::size_t size = 0;
        void*       data = mz_zip_reader_extract_to_heap(&zip, i, &size, 0);
        extracted = data != nullptr;
        if (data == nullptr) break;
        members[std::string(member)].assign(static_cast<const u8*>(data), static_cast<const u8*>(data) + size);
        mz_free(data);
    }
    mz_zip_reader_end(&zip);
    const auto damaged = [&](const std::string& what) {
        return std::vector{refusal("NOT_A_MAP", "the map file's package " + what, echo::path_utf8(kfclvl))};
    };
    if (!extracted) return damaged("cannot be extracted");

    MapRows rows;
    for (const auto& [name, manifest_bytes] : members) {
        if (!name.starts_with(manifests)) continue;
        const std::string package = name.substr(manifests.size());
        Result<Manifest> manifest = read_manifest_bytes(manifest_bytes, name);
        if (!manifest.has_value()) return std::vector<Diagnostic>(manifest.diagnostics().begin(), manifest.diagnostics().end());
        const Manifest& m = manifest.value();
        std::vector<std::vector<u8>> frames(m.frames.size());
        for (std::size_t f = 0; f < m.frames.size(); ++f) {
            const FrameEntry& frame = m.frames[f];
            const auto part = members.find(packages + package + "_" + std::to_string(frame.package_path_index));
            if (part == members.end() || u64{frame.cumulative_offset} + frame.compressed_size > part->second.size()) {
                return damaged(package + " is missing frame " + std::to_string(f));
            }
            frames[f].resize(frame.decompressed_size);
            const std::size_t got = ZSTD_decompress(frames[f].data(), frames[f].size(), part->second.data() + frame.cumulative_offset,
                                                    frame.compressed_size);
            if (ZSTD_isError(got) || got != frames[f].size()) return damaged(package + " frame " + std::to_string(f) + " does not decompress");
        }
        for (const ResourceIndexEntry& r : m.resources) {
            if (r.frame_index >= frames.size() || u64{r.offset} + r.size > frames[r.frame_index].size()) {
                return damaged(package + " has a resource outside its frame");
            }
            const std::vector<u8>& frame = frames[r.frame_index];
            rows[{r.type_hash, r.resource_hash}].assign(frame.begin() + r.offset, frame.begin() + r.offset + r.size);
        }
    }
    return rows;
}

}  // namespace echo::dist

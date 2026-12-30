#include <echo/distribution/map_file_reader.hpp>

#include <algorithm>
#include <charconv>
#include <cstring>
#include <optional>
#include <set>
#include <string_view>
#include <system_error>
#include <utility>

#include <echo/distribution/engine_mount.hpp>
#include <echo/distribution/install_detect.hpp>
#include <echo/distribution/kfclvl_format.hpp>

#include <miniz.h>
#include <zstd.h>

namespace echo::dist {
namespace {

namespace fs = std::filesystem;

// Ceilings for a map, far above any an export has made (the largest is about 120 MB with 300 members).
constexpr u64 kMaxFileBytes = 2ull << 30;
constexpr u64 kMaxMembers = 4096;
constexpr u64 kMaxManifestBytes = 16ull << 20;
constexpr u64 kMaxScriptBytes = 64ull << 20;
constexpr u64 kMaxTableBytes = 16ull << 20;
constexpr u64 kMaxRows = 100'000;
constexpr u64 kMaxFrameBytes = 256ull << 20;
constexpr u64 kMaxUnpackedBytes = 4ull << 30;

// What `packed` bytes may unpack to: a small file never asks for much, whatever sizes it names.
constexpr u64 most_unpacked(u64 packed, u64 ratio, u64 ceiling, u64 free = u64{1} << 20) { return std::min(ceiling, free + packed * ratio); }
constexpr u64 kPlainRatio = 64;     // manifest.json and scripts, each
constexpr u64 kMembersRatio = 8;    // all members against the whole file
constexpr u64 kRowsRatio = 32;      // all resources against the whole file
constexpr u64 kFreeBytes = 128ull << 20;   // on top of both: a small map's finished lighting is mostly empty and packs 20 times

std::vector<Diagnostic> damaged(std::string why) {
    return {{Severity::Blocking, std::string(kMapFileDamaged), "This map file is damaged or isn't complete, so it can't be opened. Download or copy it again.",
             std::move(why), {}}};
}

struct OpenZip {
    mz_zip_archive zip{};
    bool           open{};
    explicit OpenZip(std::span<const u8> bytes) : open(mz_zip_reader_init_mem(&zip, bytes.data(), bytes.size(), 0) != 0) {}
    ~OpenZip() {
        if (open) mz_zip_reader_end(&zip);
    }
    OpenZip(const OpenZip&) = delete;
    OpenZip& operator=(const OpenZip&) = delete;
};

std::optional<u64> hex16_value(std::string_view text) {
    u64 value = 0;
    if (text.size() != 16) return std::nullopt;
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value, 16);
    return ec == std::errc{} && end == text.data() + text.size() ? std::optional(value) : std::nullopt;
}

std::optional<std::vector<u8>> extract(OpenZip& from, mz_uint index, const mz_zip_archive_file_stat& stat, u64 most) {
    if (stat.m_method != kfclvl::kMethodStore && stat.m_method != kfclvl::kMethodDeflate) return std::nullopt;
    if (stat.m_uncomp_size > most) return std::nullopt;
    std::vector<u8> out(static_cast<std::size_t>(stat.m_uncomp_size));
    if (!out.empty() && !mz_zip_reader_extract_to_mem(&from.zip, index, out.data(), out.size(), 0)) return std::nullopt;
    return out;
}

// read_manifest_bytes takes memory for the size in the header, which this checks first.
bool table_size_is_sane(std::span<const u8> bytes) {
    u64 payload = 0;
    if (bytes.size() < 24) return false;
    std::memcpy(&payload, bytes.data() + 8, sizeof payload);
    return payload <= most_unpacked(bytes.size(), kPlainRatio, kMaxTableBytes);
}

}  // namespace

Result<MapFileParts> read_map_file_parts(const fs::path& kfclvl_file) {
    std::error_code ec;
    const u64       size = fs::file_size(kfclvl_file, ec);
    if (ec) return std::vector<Diagnostic>{{Severity::Blocking, "MAPFILE.READ", "This map file can't be read: " + ec.message() + ".", path_utf8(kfclvl_file), {}}};
    if (size > kMaxFileBytes) return damaged("the file is larger than any map");
    Result<std::vector<u8>> file = fs_bytes::read_all_bytes(kfclvl_file);
    if (!file.has_value()) return std::vector<Diagnostic>(file.diagnostics().begin(), file.diagnostics().end());

    OpenZip from(file.value());
    if (!from.open) return damaged("not a zip");
    const mz_uint count = mz_zip_reader_get_num_files(&from.zip);
    if (count > kMaxMembers) return damaged("too many members");

    MapFileParts out;
    out.file_bytes = file.value().size();
    bool quest = kfclvl::is_quest_map_file_name(kfclvl_file.filename().native());
    // One allowance for all members: entries may share their packed bytes, so no member's own ratio bounds the sum.
    u64  left = most_unpacked(out.file_bytes, kMembersRatio, kMaxUnpackedBytes, kFreeBytes);
    for (mz_uint i = 0; i < count; ++i) {
        mz_zip_archive_file_stat stat{};
        if (!mz_zip_reader_file_stat(&from.zip, i, &stat)) return damaged("a member's entry does not read");
        const std::string_view name = stat.m_filename;
        quest = quest || name.starts_with(kfclvl::kOverlayAndroidDir);
        const bool manifest = name == kfclvl::kManifestMember, package = name.starts_with(kfclvl::kOverlayPlatformDir);
        const bool program = name.ends_with(".ecsp");
        const bool script = name.starts_with(kfclvl::kOverlayScriptsDir) && (program || name.ends_with(".dll"));
        if (!manifest && !package && !script) continue;
        if (stat.m_comp_size > out.file_bytes || stat.m_uncomp_size > left) return damaged("the members unpack to too much");
        const u64 most = package ? left : most_unpacked(stat.m_comp_size, kPlainRatio, manifest ? kMaxManifestBytes : kMaxScriptBytes);
        std::optional<std::vector<u8>> bytes = extract(from, i, stat, most);
        if (!bytes) return damaged(std::string(name) + " does not unpack");
        left -= bytes->size();
        if (manifest) {
            if (!out.manifest.empty()) return damaged("two manifests");
            out.manifest.assign(bytes->begin(), bytes->end());
        } else if (script) {
            std::string_view asset = name.substr(kfclvl::kOverlayScriptsDir.size());
            asset = asset.substr(0, asset.rfind('.'));
            const std::optional<u64> hash = hex16_value(asset);
            if (!hash || !(program ? out.programs : out.scripts).emplace(*hash, std::move(*bytes)).second) return damaged("a script's name");
        } else if (!out.members.emplace(std::string(name), std::move(*bytes)).second) {
            return damaged("two members of one name");
        }
    }
    const std::optional<std::string> platform = kfclvl::manifest_platform(out.manifest);
    if (quest || (platform && *platform == "android")) {
        return std::vector<Diagnostic>{{Severity::Blocking, std::string(kMapFileQuest),
                                        "This is the Quest version of a map, and only the PC version can be opened. Ask its maker for the file "
                                        "without \"quest\" in its name.", {}, {}}};
    }
    const std::optional<std::uint64_t> format = kfclvl::manifest_format(out.manifest);
    if (!format) return damaged("no manifest.json");
    if (*format != kfclvl::kFormatVersion) {
        const std::string text = *format < kfclvl::kFormatVersion
                                     ? "This map was exported by a very old EchoConstruct and can't be opened. Open its project instead, if you have it."
                                     : "This map was exported by a newer EchoConstruct. Update EchoConstruct, then open it again.";
        return std::vector<Diagnostic>{{Severity::Blocking, "MAPFILE.FORMAT", text, {}, {}}};
    }
    return out;
}

Status read_map_file_rows(const MapFileParts& map, const MapRowSink& take) {
    const std::string manifests = std::string(kfclvl::kOverlayPlatformDir) + "manifests/";
    const std::string packages = std::string(kfclvl::kOverlayPlatformDir) + "packages/";
    const auto        broken = [](std::string why) { return Status(damaged(std::move(why))); };
    const u64         most = most_unpacked(map.file_bytes, kRowsRatio, kMaxUnpackedBytes, kFreeBytes);

    std::set<std::pair<u64, u64>> taken;
    u64                           frame_bytes = 0, row_bytes = 0;   // each held to `most`: rows may share a block, and a block may have no use
    for (auto at = map.members.lower_bound(manifests); at != map.members.end() && at->first.starts_with(manifests); ++at) {
        const std::string package = at->first.substr(manifests.size());
        if (!table_size_is_sane(at->second)) return broken("the package's list names an impossible size");
        Result<Manifest> read = read_manifest_bytes(at->second, "manifest");
        if (!read.has_value()) return broken("the package's list does not read");
        Manifest& manifest = read.value();
        if (taken.size() + manifest.resources.size() > kMaxRows) return broken("too many rows");
        std::ranges::stable_sort(manifest.resources, {}, &ResourceIndexEntry::frame_index);

        std::vector<u8> frame;
        u32             in_frame = ~0u;
        for (const ResourceIndexEntry& row : manifest.resources) {
            if (row.frame_index >= manifest.frames.size()) return broken("a row names a block that isn't there");
            if (!taken.emplace(row.type_hash, row.resource_hash).second) return broken("two rows of one name");
            if (row.frame_index != in_frame) {
                const FrameEntry& f = manifest.frames[row.frame_index];
                const auto        part = map.members.find(packages + package + "_" + std::to_string(f.package_path_index));
                if (part == map.members.end() || u64{f.cumulative_offset} + f.compressed_size > part->second.size()) return broken("a block lies outside its part");
                const u8* const          packed = part->second.data() + f.cumulative_offset;
                const unsigned long long declared = ZSTD_getFrameContentSize(packed, f.compressed_size);
                if (f.decompressed_size > kMaxFrameBytes || declared != f.decompressed_size) return broken("a block's size");
                if ((frame_bytes += f.decompressed_size) > most) return broken("the blocks unpack to too much");
                frame.resize(f.decompressed_size);
                const std::size_t got = ZSTD_decompress(frame.data(), frame.size(), packed, f.compressed_size);
                if (ZSTD_isError(got) || got != frame.size()) return broken("a block does not unpack");
                in_frame = row.frame_index;
            }
            if (u64{row.offset} + row.size > frame.size()) return broken("a row lies outside its block");
            if ((row_bytes += row.size) > most) return broken("the rows unpack to too much");
            if (Status done = take(row.type_hash, row.resource_hash, std::span(frame).subspan(row.offset, row.size)); !done.ok()) return done;
        }
    }
    return taken.empty() ? broken("no rows") : Status{};
}

}  // namespace echo::dist

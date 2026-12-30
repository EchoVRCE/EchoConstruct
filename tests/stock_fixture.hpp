#pragma once

// A StockIndex over a stand-in install for tests that write .kfclvl files without the game: one stock
// manifest holding `stock_rows` (none by default, so every row a test writes is an ADD), its
// extracted corpus, empty session load lists, and the source tree's own level tables.

#include <charconv>
#include <cstdio>
#include <cstring>
#include <map>
#include <optional>
#include <filesystem>
#include <span>
#include <string_view>
#include <vector>

#include <echo/distribution/engine_mount.hpp>
#include <echo/distribution/install_detect.hpp>
#include <echo/distribution/kfclvl_format.hpp>
#include <echo/distribution/stock_index.hpp>
#include "scratch_guard.hpp"

namespace echo::testing {

inline Result<dist::StockIndex> fixture_stock_index(const std::filesystem::path& dir, std::span<const dist::MountArtifact> stock_rows = {}) {
    namespace fs = std::filesystem;
    static const std::vector<u8> kPlaceholder{0};
    const dist::MountArtifact    placeholder{0x0FEEDFACE0D2C001ULL, 0x0FEEDFACE0D2C001ULL, kPlaceholder};
    std::vector<dist::MountArtifact> rows(stock_rows.begin(), stock_rows.end());
    if (rows.empty()) rows.push_back(placeholder);   // a manifest needs one row

    char main_name[17];
    std::snprintf(main_name, sizeof main_name, "%016llx", static_cast<unsigned long long>(kfclvl::kStockManifestMain));
    const fs::path install = dir / "install";
    const fs::path corpus = dir / "corpus" / main_name;
    if (Status wrote = dist::write_engine_mount(rows, kfclvl::kStockManifestMain, install / "_data" / "0" / "rad15", "win10"); !wrote.ok()) {
        return std::vector<Diagnostic>(wrote.diagnostics().begin(), wrote.diagnostics().end());
    }
    const auto put = [](const fs::path& file, std::span<const u8> bytes) {
        std::error_code ec;
        fs::create_directories(file.parent_path(), ec);
        return fs_bytes::write_all_bytes(file, bytes);
    };
    for (const dist::MountArtifact& a : rows) {
        (void)put(corpus / dist::corpus_bucket_name(a.type_hash) / dist::corpus_file_name(a.resource_hash), a.bytes);
    }
    static const std::vector<u8> kEmptyLoadList(16, 0);   // no dependencies, entries or stamps; trailer 0
    for (std::string_view level : {"r14_glb_global_root", "r14_glb_global_mp", "r14_glb_global_tutorial", "mnu_master", "mnu_master_mp_ingame"}) {
        (void)put(corpus / dist::corpus_bucket_name(static_cast<u64>(rad_hash("carchiveresourceWin10"))) /
                      dist::corpus_file_name(static_cast<u64>(rad_hash(level))),
                  kEmptyLoadList);
    }
    const fs::path registry = fs::path(__FILE__).parent_path().parent_path() / "registry";
    return dist::StockIndex::load(install, corpus, registry);
}

// A stand-in game install for the real extracted corpus: its main and aux manifests list every file
// of `corpus` and of its sibling aux folder under the key and size the game ships it with, and point
// at an empty package. StockIndex reads only those keys and sizes and hashes the corpus files
// themselves, so an export classified against it matches one classified against the real install
// whose extraction the corpus is. Returns the install root to pass as install_root.
inline Result<std::filesystem::path> corpus_stand_in_install(const std::filesystem::path& dir, const std::filesystem::path& corpus) {
    namespace fs = std::filesystem;
    const auto refused = [](std::string message, const fs::path& subject) {
        return std::vector{Diagnostic{Severity::Blocking, "STAND_IN.CORPUS", std::move(message), subject.string()}};
    };
    const fs::path win10 = dir / "install" / "_data" / "0" / "rad15" / "win10";
    std::error_code ec;
    if (!echo::test::claim_scratch(dir / "install", {corpus})) return refused("the stand-in install folder is not a test scratch folder", dir / "install");
    fs::create_directories(win10 / "manifests", ec);
    fs::create_directories(win10 / "packages", ec);

    // A bucket or file is named by its hash as 0x<HEX> or by the name that hashes to it; only a name
    // that respells to itself is a key.
    const auto key_of = [](const std::string& name, const auto& respell) -> std::optional<u64> {
        u64 key = static_cast<u64>(rad_hash(name));
        if (name.starts_with("0x")) {
            const auto [end, err] = std::from_chars(name.data() + 2, name.data() + name.size(), key, 16);
            if (err != std::errc{} || end != name.data() + name.size()) return std::nullopt;
        }
        return respell(key) == name ? std::optional(key) : std::nullopt;
    };
    const auto bucket_name_of = [](u64 type) { return dist::corpus_bucket_name(type); };
    const auto file_stem_of = [](u64 resource) { return fs::path(dist::corpus_file_name(resource)).stem().string(); };

    for (const u64 manifest_id : {kfclvl::kStockManifestMain, kfclvl::kStockManifestAux}) {
        char name[17];
        std::snprintf(name, sizeof name, "%016llx", static_cast<unsigned long long>(manifest_id));
        const fs::path folder = manifest_id == kfclvl::kStockManifestMain ? corpus : corpus.parent_path() / name;
        if (!fs::is_directory(folder, ec)) {
            if (manifest_id == kfclvl::kStockManifestMain) return refused("the corpus folder is missing", folder);
            continue;
        }
        std::map<std::pair<u64, u64>, u32> sizes;
        u32 largest = 0;
        for (const fs::directory_entry& bucket : fs::directory_iterator(folder, ec)) {
            if (!bucket.is_directory(ec)) continue;
            const std::optional<u64> type = key_of(bucket.path().filename().string(), bucket_name_of);
            if (!type) {
                // A folder that holds no resource files (notes left beside the buckets) is not a bucket.
                bool holds_resources = false;
                for (const fs::directory_entry& file : fs::directory_iterator(bucket.path(), ec)) holds_resources |= file.path().extension() == ".bin";
                if (!holds_resources) continue;
                return refused("a corpus bucket does not name a type hash", bucket.path());
            }
            for (const fs::directory_entry& file : fs::directory_iterator(bucket.path(), ec)) {
                if (!file.is_regular_file(ec) || file.path().extension() != ".bin") continue;
                const std::optional<u64> resource = key_of(file.path().stem().string(), file_stem_of);
                if (!resource) return refused("a corpus file does not name a resource hash", file.path());
                const u64 size = file.file_size(ec);
                if (ec || size > (256ull << 20)) return refused("a corpus file cannot be sized or exceeds one frame", file.path());
                sizes[{*type, *resource}] = static_cast<u32>(size);
                largest = std::max(largest, static_cast<u32>(size));
            }
        }
        dist::Manifest manifest;
        manifest.package_count = 1;
        manifest.block_size = 0x80000;
        manifest.frames.push_back({0, 0, 0, largest});
        for (const auto& [key, size] : sizes) manifest.resources.push_back({key.first, key.second, 0, 0, size, 0});
        const std::vector<u8> payload = dist::write_manifest_payload(manifest);
        std::vector<u8> file{'N', 'O', 'N', 'E', 24, 0, 0, 0};
        for (const u64 v : {static_cast<u64>(payload.size()), static_cast<u64>(payload.size())})
            for (int b = 0; b < 8; ++b) file.push_back(static_cast<u8>(v >> (8 * b)));
        file.insert(file.end(), payload.begin(), payload.end());
        if (Status wrote = fs_bytes::write_all_bytes(win10 / "manifests" / name, file); !wrote.ok()) {
            return std::vector<Diagnostic>(wrote.diagnostics().begin(), wrote.diagnostics().end());
        }
        if (Status wrote = fs_bytes::write_all_bytes(win10 / "packages" / (std::string(name) + "_0"), std::span<const u8>{}); !wrote.ok()) {
            return std::vector<Diagnostic>(wrote.diagnostics().begin(), wrote.diagnostics().end());
        }
        std::printf("STAND-IN manifest %s lists %zu corpus rows\n", name, sizes.size());
    }
    return dir / "install";
}

}  // namespace echo::testing

// quest_pkg_dump <rad15/<platform> folder> [--platform android|win10] [--rows] [--read]
//
// Lists a platform's stock packages read-only: per manifest its header and table sizes, then the
// row count and byte total per type. --rows lists every row; --read also decompresses every row
// from its package. A damaged manifest prints "FAIL <code>: <message>" and exits 1.

#include <echo/distribution/engine_mount.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/platform/platform.hpp>
#include <echo/quest/platform_corpus.hpp>

#include <cstdio>
#include <map>
#include <string>
#include <string_view>

namespace {

using namespace echo;
using platform::Platform;

std::string type_name(u64 type, Platform target) {
    const std::string suffix(platform::platform_suffix(target));
    for (const platform::TypeSwap& s : platform::type_swaps()) {
        if ((target == Platform::Android ? s.android : s.win10) == type) return std::string(s.name) + suffix;
    }
    for (const platform::TypeSwap& s : platform::sidecar_swaps()) {
        if ((target == Platform::Android ? s.android : s.win10) == type) return std::string(s.name) + suffix + "gpu";
    }
    return {};
}

int usage() {
    std::printf("usage: quest_pkg_dump <rad15/<platform> folder> [--platform android|win10] [--rows] [--read]\n");
    return 2;
}

int fail(std::span<const Diagnostic> diagnostics) {
    for (const Diagnostic& d : diagnostics) std::printf("FAIL %s: %s [%s]\n", d.code.c_str(), d.message.c_str(), d.subject.c_str());
    return 1;
}

}  // namespace

int main(int argc, char** argv) {
    std::string root;
    Platform    target = Platform::Android;
    bool        rows = false, read = false;
    for (int i = 1; i < argc; ++i) {
        const std::string_view a = argv[i];
        if (a == "--rows") rows = true;
        else if (a == "--read") read = true;
        else if (a == "--platform" && i + 1 < argc) {
            const std::string_view p = argv[++i];
            if (p == "android") target = Platform::Android;
            else if (p == "win10") target = Platform::Win10;
            else return usage();
        } else if (!a.starts_with("--") && root.empty()) root = a;
        else return usage();
    }
    if (root.empty()) return usage();

    const Result<quest::PlatformCorpus> loaded = quest::PlatformCorpus::load(path_from_utf8(root), target);
    if (!loaded.has_value()) return fail(loaded.diagnostics());
    const quest::PlatformCorpus& corpus = loaded.value();

    for (const quest::CorpusManifest& m : corpus.manifests) {
        const dist::ManifestPayload& p = m.payload;
        std::printf("manifest %016llx  layout=%s align=0x%X package_count=%u block_size=0x%X rows=%zu frames=%zu (capacity %llu)\n",
                    static_cast<unsigned long long>(m.hash), p.variant == dist::ManifestVariant::Boot ? "boot" : "current",
                    m.header_align, p.manifest.package_count, p.manifest.block_size, p.manifest.resources.size(),
                    p.manifest.frames.size(), static_cast<unsigned long long>(p.capacity[2]));
        for (std::size_t i = 0; i < m.part_sizes.size(); ++i) {
            std::printf("  part %zu: %llu bytes\n", i, static_cast<unsigned long long>(m.part_sizes[i]));
        }
        std::map<u64, std::pair<std::size_t, u64>> per_type;
        for (const dist::ResourceIndexEntry& r : p.manifest.resources) {
            auto& [count, bytes] = per_type[r.type_hash];
            ++count;
            bytes += r.size;
        }
        std::printf("  %-18s %8s %14s  %s\n", "type", "rows", "bytes", "name");
        for (const auto& [type, totals] : per_type) {
            std::printf("  %016llx   %8zu %14llu  %s\n", static_cast<unsigned long long>(type), totals.first,
                        static_cast<unsigned long long>(totals.second), type_name(type, target).c_str());
        }
        if (rows) {
            for (const dist::ResourceIndexEntry& r : p.manifest.resources) {
                std::printf("  row %016llx %016llx frame=%u offset=%u size=%u align=%u\n", static_cast<unsigned long long>(r.type_hash),
                            static_cast<unsigned long long>(r.resource_hash), r.frame_index, r.offset, r.size, r.package_index);
            }
        }
    }
    std::printf("total: %zu manifests, %zu rows\n", corpus.manifests.size(), corpus.row_count());

    if (read) {
        std::size_t visited = 0;
        u64         bytes = 0;
        const Status walked = corpus.for_each_row([&](const quest::CorpusManifest&, const dist::ResourceIndexEntry&, std::span<const u8> b) {
            ++visited;
            bytes += b.size();
        });
        if (!walked.ok()) return fail(walked.diagnostics());
        std::printf("read: %zu rows, %llu bytes decompressed from the packages\n", visited, static_cast<unsigned long long>(bytes));
        if (visited != corpus.row_count()) {
            std::printf("FAIL QUEST.PKG.ROWS_UNREAD: %zu of %zu rows were read\n", visited, corpus.row_count());
            return 1;
        }
    }
    return 0;
}

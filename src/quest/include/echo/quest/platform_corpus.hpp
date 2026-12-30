#pragma once

#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <vector>

#include <echo/distribution/engine_mount.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/platform/platform.hpp>

namespace echo::quest {

using platform::Platform;

// A manifest file is a 24-byte wrapper {"ZSTD"|"NONE", u32 alloc_align, u64 payload size,
// u64 stored size} followed by exactly `stored size` bytes.
struct ManifestFile {
    u32             header_align{};
    std::vector<u8> payload;
};
Result<ManifestFile> unwrap_manifest_file(std::span<const u8> bytes);

struct CorpusManifest {
    u64                   hash{};   // the file name
    std::filesystem::path file;
    u32                   header_align{};
    dist::ManifestPayload payload;
    std::vector<u64>      part_sizes;   // packages/<hash>_<part>, one per package_count
};

// The manifest `file` as manifest `hash` of the packages under `root`: every row must point inside its frame and every
// referenced frame inside its part.
Result<CorpusManifest> load_corpus_manifest(const std::filesystem::path& root, const std::filesystem::path& file, u64 hash, Platform);

using RowVisitor = std::function<void(const CorpusManifest&, const dist::ResourceIndexEntry&,
                                      std::span<const u8> bytes)>;

std::filesystem::path package_part_path(const std::filesystem::path& root, u64 hash, u32 part);

// One platform's stock packages: <root>/manifests/<016llx> and <root>/packages/<016llx>_<part>,
// where root is e.g. .../rad15/android. Nothing under root is ever written.
struct PlatformCorpus {
    Platform                    platform{Platform::Win10};
    std::filesystem::path       root;
    std::vector<CorpusManifest> manifests;   // sorted by hash

    static Result<PlatformCorpus> load(const std::filesystem::path& root, Platform);

    std::size_t row_count() const;

    // Decompresses each referenced frame once and visits its rows in manifest order. With `wanted`, only the rows it
    // names are visited and only their frames read.
    Status for_each_row(const RowVisitor&, const std::function<bool(const dist::ResourceIndexEntry&)>& wanted = {}) const;
};

// Decompresses one frame at a time of `corpus`, which must outlive it. For one thread.
class FrameReader {
public:
    explicit FrameReader(const PlatformCorpus& corpus);
    ~FrameReader();
    FrameReader(const FrameReader&) = delete;
    FrameReader& operator=(const FrameReader&) = delete;
    // Good until the next read. The frame read last is kept, so asking for it again costs nothing.
    Result<std::span<const u8>> read(const CorpusManifest&, u32 frame);

private:
    struct State;
    std::unique_ptr<State> state_;
};

}  // namespace echo::quest

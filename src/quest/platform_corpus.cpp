#include <echo/quest/platform_corpus.hpp>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <utility>

#include <zstd.h>

namespace echo::quest {
namespace {

namespace fs = std::filesystem;

constexpr std::size_t kWrapperSize = 24;
// Above the largest stock frame (120,763,408 bytes on PC), so a damaged size cannot drive a huge allocation.
constexpr u64 kMaxFrameBytes = u64{1} << 30;
constexpr u64 kMaxPayloadBytes = u64{1} << 30;

Diagnostic refusal(std::string code, std::string message, const fs::path& subject = {}) {
    return {Severity::Blocking, "QUEST.PKG." + std::move(code), std::move(message), path_utf8(subject), {}};
}

template <class T>
Result<T> refused(std::string code, std::string message, const fs::path& subject = {}) {
    return Result<T>(std::vector<Diagnostic>{refusal(std::move(code), std::move(message), subject)});
}

template <class T>
std::vector<Diagnostic> diagnostics_of(const T& result) {
    return {result.diagnostics().begin(), result.diagnostics().end()};
}

u64 read_u64(std::span<const u8> b, std::size_t at) {
    u64 v = 0;
    std::memcpy(&v, b.data() + at, sizeof v);
    return v;
}

std::string hex16(u64 v) {
    char buf[17];
    std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(v));
    return buf;
}

bool parse_hex16(const std::string& text, u64& out) {
    if (text.size() != 16) return false;
    out = 0;
    for (char c : text) {
        const int digit = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
        if (digit < 0) return false;
        out = (out << 4) | static_cast<u64>(digit);
    }
    return true;
}

}  // namespace

fs::path package_part_path(const fs::path& root, u64 hash, u32 part) { return root / "packages" / (hex16(hash) + "_" + std::to_string(part)); }

Result<CorpusManifest> load_corpus_manifest(const fs::path& root, const fs::path& file, u64 hash, Platform target) {
    const Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(file);
    if (!bytes.has_value()) return diagnostics_of(bytes);
    Result<ManifestFile> unwrapped = unwrap_manifest_file(bytes.value());
    if (!unwrapped.has_value()) {
        std::vector<Diagnostic> d = diagnostics_of(unwrapped);
        for (Diagnostic& x : d) x.subject = path_utf8(file);
        return d;
    }
    Result<dist::ManifestPayload> payload = dist::read_manifest_payload(unwrapped.value().payload, target);
    if (!payload.has_value()) {
        std::vector<Diagnostic> d = diagnostics_of(payload);
        for (Diagnostic& x : d) x.subject = path_utf8(file);
        return d;
    }

    CorpusManifest m;
    m.hash = hash;
    m.file = file;
    m.header_align = unwrapped.value().header_align;
    m.payload = std::move(payload.value());
    const dist::Manifest& manifest = m.payload.manifest;
    std::error_code ec;
    for (u32 part = 0; part < manifest.package_count; ++part) {
        const fs::path p = package_part_path(root, hash, part);
        const u64      size = fs::file_size(p, ec);
        if (ec) return refused<CorpusManifest>("PART_MISSING", "the manifest names package part " + std::to_string(part) + ", which is missing", p);
        m.part_sizes.push_back(size);
    }
    std::vector<bool> referenced(manifest.frames.size());
    for (std::size_t i = 0; i < manifest.resources.size(); ++i) {
        const dist::ResourceIndexEntry& row = manifest.resources[i];
        if (row.frame_index >= manifest.frames.size()
            || u64{row.offset} + row.size > manifest.frames[row.frame_index].decompressed_size) {
            return refused<CorpusManifest>("ROW_OUTSIDE_FRAME", "row " + std::to_string(i) + " points outside its frame", file);
        }
        referenced[row.frame_index] = true;
    }
    for (std::size_t i = 0; i < manifest.frames.size(); ++i) {
        const dist::FrameEntry& f = manifest.frames[i];
        if (!referenced[i]) continue;
        if (f.decompressed_size > kMaxFrameBytes || f.package_path_index >= m.part_sizes.size()
            || u64{f.cumulative_offset} + f.compressed_size > m.part_sizes[f.package_path_index]) {
            return refused<CorpusManifest>("FRAME_OUTSIDE_PART", "frame " + std::to_string(i) + " lies outside its package part", file);
        }
    }
    return m;
}

Result<ManifestFile> unwrap_manifest_file(std::span<const u8> bytes) {
    if (bytes.size() < kWrapperSize) {
        return refused<ManifestFile>("WRAPPER_SHORT", "the manifest file is shorter than its 24-byte header");
    }
    const bool zstd = std::memcmp(bytes.data(), "ZSTD", 4) == 0;
    if (!zstd && std::memcmp(bytes.data(), "NONE", 4) != 0) {
        return refused<ManifestFile>("WRAPPER_MAGIC", "the manifest header's magic is neither ZSTD nor NONE");
    }
    ManifestFile out;
    std::memcpy(&out.header_align, bytes.data() + 4, 4);
    const u64 payload_size = read_u64(bytes, 8);
    const u64 stored_size = read_u64(bytes, 16);
    if (stored_size != bytes.size() - kWrapperSize) {
        return refused<ManifestFile>("WRAPPER_SIZE", "the manifest header declares " + std::to_string(stored_size)
                                                         + " stored bytes but the file holds " + std::to_string(bytes.size() - kWrapperSize));
    }
    if (payload_size > kMaxPayloadBytes || (!zstd && payload_size != stored_size)) {
        return refused<ManifestFile>("WRAPPER_PAYLOAD_SIZE", "the manifest header declares an impossible payload size");
    }
    const std::span<const u8> stored = bytes.subspan(kWrapperSize);
    if (!zstd) {
        out.payload.assign(stored.begin(), stored.end());
        return out;
    }
    if (ZSTD_getFrameContentSize(stored.data(), stored.size()) != payload_size) {
        return refused<ManifestFile>("WRAPPER_PAYLOAD_SIZE", "the zstd frame's content size differs from the header's payload size");
    }
    out.payload.resize(static_cast<std::size_t>(payload_size));
    const std::size_t got = ZSTD_decompress(out.payload.data(), out.payload.size(), stored.data(), stored.size());
    if (ZSTD_isError(got) || got != out.payload.size()) {
        return refused<ManifestFile>("WRAPPER_ZSTD", "the manifest payload does not decompress");
    }
    return out;
}

Result<PlatformCorpus> PlatformCorpus::load(const fs::path& root, Platform target) {
    PlatformCorpus corpus;
    corpus.platform = target;
    corpus.root = root;
    std::error_code ec;
    fs::directory_iterator it(root / "manifests", ec);
    if (ec) return refused<PlatformCorpus>("NO_MANIFESTS", "there is no manifests folder", root / "manifests");
    for (const fs::directory_entry& entry : it) {
        if (!entry.is_regular_file(ec)) continue;
        const std::string name = path_utf8(entry.path().filename());
        u64               hash = 0;
        // <manifest>.stock and <manifest>.echoconstruct: what an installed EchoConstruct pack keeps beside the manifest
        if (name.size() > 16 && name[16] == '.' && parse_hex16(name.substr(0, 16), hash)) continue;
        if (!parse_hex16(name, hash)) {
            return refused<PlatformCorpus>("MANIFEST_NAME", "a manifest file name is not 16 lowercase hex digits", entry.path());
        }
        Result<CorpusManifest> m = load_corpus_manifest(root, entry.path(), hash, target);
        if (!m.has_value()) return diagnostics_of(m);
        corpus.manifests.push_back(std::move(m.value()));
    }
    if (corpus.manifests.empty()) {
        return refused<PlatformCorpus>("NO_MANIFESTS", "the manifests folder holds no manifest", root / "manifests");
    }
    std::sort(corpus.manifests.begin(), corpus.manifests.end(),
              [](const CorpusManifest& a, const CorpusManifest& b) { return a.hash < b.hash; });
    return corpus;
}

std::size_t PlatformCorpus::row_count() const {
    std::size_t total = 0;
    for (const CorpusManifest& m : manifests) total += m.payload.manifest.resources.size();
    return total;
}

struct FrameReader::State {
    const PlatformCorpus&                                corpus;
    std::unique_ptr<ZSTD_DCtx, decltype(&ZSTD_freeDCtx)> dctx{ZSTD_createDCtx(), &ZSTD_freeDCtx};
    std::map<std::pair<u64, u32>, std::ifstream>         parts;
    std::vector<u8>                                      compressed, frame;
    std::optional<std::pair<u64, u32>>                   held;   // the manifest and index of `frame`
};

FrameReader::FrameReader(const PlatformCorpus& corpus) : state_(new State{corpus}) {}
FrameReader::~FrameReader() = default;

Result<std::span<const u8>> FrameReader::read(const CorpusManifest& m, u32 frame) {
    State& s = *state_;
    if (s.held == std::pair{m.hash, frame}) return std::span<const u8>(s.frame);
    s.held.reset();
    const dist::FrameEntry& f = m.payload.manifest.frames[frame];
    const fs::path          part_file = package_part_path(s.corpus.root, m.hash, f.package_path_index);
    std::ifstream&          part = s.parts[{m.hash, f.package_path_index}];
    if (!part.is_open()) part.open(part_file, std::ios::binary);
    s.compressed.resize(f.compressed_size);
    part.seekg(static_cast<std::streamoff>(f.cumulative_offset));
    if (!part.read(reinterpret_cast<char*>(s.compressed.data()), static_cast<std::streamsize>(s.compressed.size()))) {
        s.parts.erase({m.hash, f.package_path_index});   // a failed stream stays failed
        return refused<std::span<const u8>>("PART_READ", "could not read frame " + std::to_string(frame), part_file);
    }
    s.frame.resize(f.decompressed_size);
    const std::size_t got = ZSTD_decompressDCtx(s.dctx.get(), s.frame.data(), s.frame.size(), s.compressed.data(), s.compressed.size());
    if (ZSTD_isError(got) || got != s.frame.size()) {
        return refused<std::span<const u8>>("FRAME_ZSTD", "frame " + std::to_string(frame) + " does not decompress to its declared size", part_file);
    }
    s.held = std::pair{m.hash, frame};
    return std::span<const u8>(s.frame);
}

Status PlatformCorpus::for_each_row(const RowVisitor& visit, const std::function<bool(const dist::ResourceIndexEntry&)>& wanted) const {
    const auto  skipped = [&wanted](const dist::ResourceIndexEntry& row) { return wanted && !wanted(row); };
    FrameReader reader(*this);
    for (const CorpusManifest& m : manifests) {
        const dist::Manifest& manifest = m.payload.manifest;
        // Rows grouped by frame (counting sort, so rows keep manifest order within a frame).
        std::vector<std::size_t> first(manifest.frames.size() + 1, 0);
        for (const dist::ResourceIndexEntry& row : manifest.resources)
            if (!skipped(row)) ++first[row.frame_index + 1];
        for (std::size_t i = 1; i < first.size(); ++i) first[i] += first[i - 1];
        std::vector<std::size_t> by_frame(first.back());
        std::vector<std::size_t> fill(first.begin(), first.end() - 1);
        for (std::size_t i = 0; i < manifest.resources.size(); ++i)
            if (!skipped(manifest.resources[i])) by_frame[fill[manifest.resources[i].frame_index]++] = i;

        for (u32 frame = 0; frame < manifest.frames.size(); ++frame) {
            if (first[frame] == first[frame + 1]) continue;
            const Result<std::span<const u8>> bytes = reader.read(m, frame);
            if (!bytes.has_value()) return Status(diagnostics_of(bytes));
            for (std::size_t k = first[frame]; k < first[frame + 1]; ++k) {
                const dist::ResourceIndexEntry& row = manifest.resources[by_frame[k]];
                visit(m, row, bytes.value().subspan(row.offset, row.size));
            }
        }
    }
    return {};
}

}  // namespace echo::quest

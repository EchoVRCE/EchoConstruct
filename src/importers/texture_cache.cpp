#include <echo/foundation/primitives.hpp>
#include <echo/importers/texture_cache.hpp>

#include <echo/importers/palette_index.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>

namespace echo::importers {
namespace {

std::atomic<detail::ImportFixMutant> g_mutant{detail::ImportFixMutant::None};

// Bumped whenever import_texture's resize or mip rules change what the same request encodes to.
constexpr std::string_view kMipRecipe = "pow2-max4096 box-down cubic-up linear-light mips; normals renormalised; v1";
constexpr std::string_view kEntryMagic = "EMK2-TEXCACHE-2";

// FIPS 180-4. The bakes module's SHA-256 is private to it; this one serves the cache key only.
class Sha256 {
public:
    void update(const void* data, std::size_t size) {
        const auto* p = static_cast<const u8*>(data);
        total_ += size;
        while (size > 0) {
            const std::size_t take = std::min(size, std::size_t{64} - fill_);
            std::memcpy(block_.data() + fill_, p, take);
            fill_ += take;
            p += take;
            size -= take;
            if (fill_ == 64) {
                compress();
                fill_ = 0;
            }
        }
    }
    void update(std::string_view s) { update(s.data(), s.size()); }
    template <class T>
    void update_value(T v) { update(&v, sizeof v); }

    std::string hex() {
        const u64 bits = total_ * 8;
        const u8 one = 0x80, zero = 0;
        update(&one, 1);
        while (fill_ != 56) update(&zero, 1);
        for (int i = 7; i >= 0; --i) {
            const u8 b = static_cast<u8>(bits >> (i * 8));
            update(&b, 1);
        }
        std::string out;
        char text[9];
        for (u32 word : h_) {
            std::snprintf(text, sizeof text, "%08x", word);
            out += text;
        }
        return out;
    }

private:
    static u32 rotr(u32 x, int n) { return (x >> n) | (x << (32 - n)); }
    void compress() {
        static constexpr std::array<u32, 64> k{
            0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be,
            0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa,
            0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85,
            0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3,
            0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f,
            0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
        std::array<u32, 64> w{};
        for (int i = 0; i < 16; ++i) {
            w[i] = (u32{block_[i * 4]} << 24) | (u32{block_[i * 4 + 1]} << 16) | (u32{block_[i * 4 + 2]} << 8) | u32{block_[i * 4 + 3]};
        }
        for (int i = 16; i < 64; ++i) {
            const u32 s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const u32 s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        u32 a = h_[0], b = h_[1], c = h_[2], d = h_[3], e = h_[4], f = h_[5], g = h_[6], h = h_[7];
        for (int i = 0; i < 64; ++i) {
            const u32 t1 = h + (rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)) + ((e & f) ^ (~e & g)) + k[i] + w[i];
            const u32 t2 = (rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
            h = g;
            g = f;
            f = e;
            e = d + t1;
            d = c;
            c = b;
            b = a;
            a = t1 + t2;
        }
        const std::array<u32, 8> add{a, b, c, d, e, f, g, h};
        for (int i = 0; i < 8; ++i) h_[i] += add[i];
    }

    std::array<u32, 8> h_{0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    std::array<u8, 64> block_{};
    std::size_t        fill_{};
    u64                total_{};
};

class Writer {
public:
    template <class T>
    void value(T v) {
        const auto* p = reinterpret_cast<const u8*>(&v);
        out.insert(out.end(), p, p + sizeof v);
    }
    void text(std::string_view s) {
        value(static_cast<u32>(s.size()));
        out.insert(out.end(), s.begin(), s.end());
    }
    void bytes(std::span<const u8> b) {
        value(static_cast<u64>(b.size()));
        out.insert(out.end(), b.begin(), b.end());
    }
    std::vector<u8> out;
};

class Reader {
public:
    explicit Reader(std::span<const u8> in) : in_(in) {}
    template <class T>
    bool value(T& v) {
        if (in_.size() - at_ < sizeof v) return false;
        std::memcpy(&v, in_.data() + at_, sizeof v);
        at_ += sizeof v;
        return true;
    }
    bool text(std::string& s) {
        u32 n = 0;
        if (!value(n) || in_.size() - at_ < n) return false;
        s.assign(reinterpret_cast<const char*>(in_.data() + at_), n);
        at_ += n;
        return true;
    }
    bool bytes(std::vector<u8>& b) {
        u64 n = 0;
        if (!value(n) || in_.size() - at_ < n) return false;
        b.assign(in_.begin() + static_cast<std::ptrdiff_t>(at_), in_.begin() + static_cast<std::ptrdiff_t>(at_ + n));
        at_ += static_cast<std::size_t>(n);
        return true;
    }
    bool done() const { return at_ == in_.size(); }

private:
    std::span<const u8> in_;
    std::size_t         at_{};
};

std::vector<u8> serialise(const TextureImportResult& r) {
    Writer w;
    w.text(kEntryMagic);
    w.value(r.body.dxgi_format);
    w.value(static_cast<u8>(r.body.streaming_disabled));
    w.value(r.source_width);
    w.value(r.source_height);
    w.value(r.resident_bytes);
    w.value(static_cast<u32>(r.body.mips.size()));
    for (const model::TextureMip& m : r.body.mips) {
        w.value(m.width);
        w.value(m.height);
        w.bytes(m.blocks);
    }
    w.value(static_cast<u32>(r.notes.size()));
    for (const Diagnostic& d : r.notes) {
        w.value(static_cast<u8>(d.severity));
        w.text(d.code);
        w.text(d.message);
    }
    w.value(static_cast<u8>(r.alpha));
    return std::move(w.out);
}

std::optional<TextureImportResult> deserialise(std::span<const u8> bytes) {
    Reader r(bytes);
    TextureImportResult out;
    std::string magic;
    u8 streaming = 0;
    u32 mips = 0, notes = 0;
    if (!r.text(magic) || magic != kEntryMagic || !r.value(out.body.dxgi_format) || !r.value(streaming) || !r.value(out.source_width)
        || !r.value(out.source_height) || !r.value(out.resident_bytes) || !r.value(mips) || mips > 32) {
        return std::nullopt;
    }
    out.body.streaming_disabled = streaming != 0;
    out.body.mips.resize(mips);
    for (model::TextureMip& m : out.body.mips) {
        if (!r.value(m.width) || !r.value(m.height) || !r.bytes(m.blocks)) return std::nullopt;
    }
    if (!r.value(notes) || notes > 64) return std::nullopt;
    for (u32 i = 0; i < notes; ++i) {
        u8 severity = 0;
        Diagnostic d;
        if (!r.value(severity) || !r.text(d.code) || !r.text(d.message)) return std::nullopt;
        d.severity = static_cast<Severity>(severity);
        out.notes.push_back(std::move(d));
    }
    u8 alpha = 0;
    if (!r.value(alpha) || alpha > static_cast<u8>(TextureAlpha::Graded)) return std::nullopt;
    out.alpha = static_cast<TextureAlpha>(alpha);
    if (!r.done()) return std::nullopt;
    return out;
}

std::optional<std::vector<u8>> read_file(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return std::nullopt;
    in.seekg(0, std::ios::end);
    const std::streamoff size = in.tellg();
    if (size < 0) return std::nullopt;
    std::vector<u8> bytes(static_cast<std::size_t>(size));
    in.seekg(0);
    if (!in.read(reinterpret_cast<char*>(bytes.data()), size)) return std::nullopt;
    return bytes;
}

std::filesystem::path entry_path(const std::filesystem::path& dir, const std::string& key) { return dir / (key + ".tex"); }

std::mutex                          g_shared_mutex;
std::unique_ptr<TextureEncodeCache> g_shared;

}  // namespace

namespace detail {
void            set_import_fix_mutant(ImportFixMutant m) noexcept { g_mutant.store(m); }
ImportFixMutant import_fix_mutant() noexcept { return g_mutant.load(); }
}  // namespace detail

std::string TextureEncodeCache::running_build_identity_text() { return running_build_identity(); }

TextureEncodeCache::TextureEncodeCache(std::filesystem::path dir, u64 cap_bytes, std::string build)
    : dir_(std::move(dir)), cap_(cap_bytes), build_(std::move(build)) {}

std::string TextureEncodeCache::key_of(const TextureImportRequest& request) const {
    Sha256 h;
    h.update(request.file.data(), request.file.size());
    h.update(std::string_view("\0", 1));
    h.update_value(request.dxgi_format);
    h.update_value(static_cast<u8>(request.role));
    h.update_value(static_cast<u8>(request.bc7_quality));
    h.update_value(static_cast<u8>(request.gpu != nullptr));
    h.update_value(static_cast<u8>(request.mutant));
    h.update_value(static_cast<u8>(request.census_slot.has_value()));
    if (request.census_slot) {
        h.update_value(request.census_slot->shaderset);
        h.update_value(request.census_slot->element);
        h.update_value(request.census_slot->input);
    }
    h.update(kMipRecipe);
    if (detail::import_fix_mutant() != detail::ImportFixMutant::CacheKeyWithoutBuild) h.update(build_);
    return h.hex();
}

void TextureEncodeCache::load_index() {
    indexed_ = true;
    std::error_code ec;
    std::filesystem::create_directories(dir_, ec);
    std::vector<std::pair<std::filesystem::file_time_type, std::string>> by_age;
    for (std::filesystem::directory_iterator it(dir_, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->path().extension() != ".tex") continue;
        std::error_code entry_ec;
        const u64 size = it->file_size(entry_ec);
        const auto time = it->last_write_time(entry_ec);
        if (entry_ec) continue;
        const std::string key = echo::path_utf8(it->path().stem());   // our own hex names: ASCII
        entries_[key].bytes = size;
        stats_.bytes += size;
        by_age.emplace_back(time, key);
    }
    std::sort(by_age.begin(), by_age.end());
    for (const auto& [time, key] : by_age) entries_[key].last_use = ++clock_;
    evict_to_cap();
}

void TextureEncodeCache::evict_to_cap() {
    while (stats_.bytes > cap_ && !entries_.empty()) {
        auto oldest = std::min_element(entries_.begin(), entries_.end(), [](const auto& a, const auto& b) { return a.second.last_use < b.second.last_use; });
        std::error_code ec;
        std::filesystem::remove(entry_path(dir_, oldest->first), ec);
        stats_.bytes -= std::min(stats_.bytes, oldest->second.bytes);
        ++stats_.evictions;
        entries_.erase(oldest);
    }
}

Result<TextureImportResult> TextureEncodeCache::import(const TextureImportRequest& request) {
    const bool caching = !dir_.empty() && detail::import_fix_mutant() != detail::ImportFixMutant::NoEncodeCache;
    std::string key;
    if (caching) {
        key = key_of(request);
        std::lock_guard lock(mutex_);
        if (!indexed_) load_index();
        if (const auto found = entries_.find(key); found != entries_.end()) {
            if (std::optional<std::vector<u8>> bytes = read_file(entry_path(dir_, key))) {
                if (std::optional<TextureImportResult> hit = deserialise(*bytes)) {
                    found->second.last_use = ++clock_;
                    ++stats_.hits;
                    return std::move(*hit);
                }
            }
            // Unreadable or torn entry: drop it and encode again.
            std::error_code ec;
            std::filesystem::remove(entry_path(dir_, key), ec);
            stats_.bytes -= std::min(stats_.bytes, found->second.bytes);
            entries_.erase(found);
        }
    }

    Result<TextureImportResult> encoded = import_texture(request);
    std::lock_guard lock(mutex_);
    ++stats_.encodes;
    if (!caching || !encoded.has_value()) return encoded;

    // Written beside and renamed, so a concurrent reader never sees half an entry. A failed store is a later miss.
    const std::vector<u8> bytes = serialise(encoded.value());
    const std::filesystem::path final_path = entry_path(dir_, key);
    const std::filesystem::path temp_path = dir_ / (key + ".part");
    {
        std::ofstream out(temp_path, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        if (!out) return encoded;
    }
    std::error_code ec;
    std::filesystem::rename(temp_path, final_path, ec);
    if (ec) {
        std::filesystem::remove(temp_path, ec);
        return encoded;
    }
    Entry& entry = entries_[key];
    stats_.bytes -= std::min(stats_.bytes, entry.bytes);
    entry.bytes = bytes.size();
    entry.last_use = ++clock_;
    stats_.bytes += entry.bytes;
    evict_to_cap();
    return encoded;
}

EncodeCacheStats TextureEncodeCache::stats() const {
    std::lock_guard lock(mutex_);
    return stats_;
}

TextureEncodeCache& shared_texture_cache() {
    std::lock_guard lock(g_shared_mutex);
    if (!g_shared) {
        std::error_code ec;
        const std::filesystem::path temp = std::filesystem::temp_directory_path(ec);
        g_shared = std::make_unique<TextureEncodeCache>(ec ? std::filesystem::path{} : temp / "echo_editor_texture_cache");
    }
    return *g_shared;
}

void configure_shared_texture_cache(std::filesystem::path dir, u64 cap_bytes, std::string build) {
    std::lock_guard lock(g_shared_mutex);
    g_shared = std::make_unique<TextureEncodeCache>(std::move(dir), cap_bytes, std::move(build));
}

Result<TextureImportResult> import_texture_cached(const TextureImportRequest& request) { return shared_texture_cache().import(request); }

}  // namespace echo::importers

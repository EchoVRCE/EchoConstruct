#pragma once
// The texture encode cache (F11 §7, D8): a repeat import of the same source reuses the encoded mips instead of
// encoding again. Deletable cache, keyed by content and encoder identity; a hit hands back a copy of the bytes, so the
// caller stores it as a NEW texture resource and two imports never share one.
#include <echo/importers/texture_import.hpp>

#include <filesystem>
#include <mutex>
#include <string>
#include <unordered_map>

namespace echo::importers {

namespace detail {
// Test seams for the must-fails of F11 §10 M3; production leaves None.
enum class ImportFixMutant : u8 {
    None,
    NoCatalogCandidates,         // (a) transparency import ignores the catalog
    NoVsGate,                    // (b) catalog candidates skip the vertex-input gate
    TemplateClearsDoubleSided,   // (c) a stock template overwrites the source's bit 0
    NoEncodeCache,               // (d) every import encodes
    CacheKeyWithoutBuild,        // (e) the key leaves out the build identity
    SharedTextureResource,       // (f) a repeat import binds the first import's texture resource
    SlotWithoutCensus,           // (g) a material slot's import is not told its census row
    TransmissionIgnored,         // (h) F11 P5: the file's Transmission never reaches the import
    WhiteKept,                   // (i) an unusable white material keeps 1.0
    UnlitIgnored,                // (j) an unlit material places as a lit one
    TextureAlphaIgnored,         // (k) an opaque material's base-map alpha is never offered
    UnnamedAsks,                 // (l) dropped extensions and doubleSided go unnamed
    MetalUnnoted,                // (m) F11 P9: metal with no metal texture imports without MAT.LOOK.IMPORT_METAL
};
void            set_import_fix_mutant(ImportFixMutant) noexcept;
ImportFixMutant import_fix_mutant() noexcept;
}  // namespace detail

struct EncodeCacheStats {
    u64 hits{};
    u64 encodes{};     // misses that ran the encoder
    u64 evictions{};
    u64 bytes{};       // on disk now
};

class TextureEncodeCache {
public:
    static constexpr u64 kDefaultCapBytes = u64{1} << 30;

    // An empty `dir` caches nothing. `build` is mixed into every key, so a rebuilt editor never serves an older
    // encoder's bytes.
    TextureEncodeCache(std::filesystem::path dir, u64 cap_bytes = kDefaultCapBytes, std::string build = running_build_identity_text());

    // import_texture, through the cache. Thread-safe; the encode itself runs outside the lock.
    Result<TextureImportResult> import(const TextureImportRequest&);
    EncodeCacheStats            stats() const;

    static std::string running_build_identity_text();

private:
    struct Entry {
        u64 bytes{};
        u64 last_use{};
    };
    std::string key_of(const TextureImportRequest&) const;
    void        load_index();   // under mutex_
    void        evict_to_cap(); // under mutex_

    std::filesystem::path                  dir_;
    u64                                    cap_{};
    std::string                            build_;
    mutable std::mutex                     mutex_;
    bool                                   indexed_{false};
    std::unordered_map<std::string, Entry> entries_;
    u64                                    clock_{};
    EncodeCacheStats                       stats_;
};

// The process-wide cache imports go through: under the temp folder unless configured. Configure before the first
// import (the app at start, a test with its scratch folder); a later call replaces the cache.
TextureEncodeCache&         shared_texture_cache();
void                        configure_shared_texture_cache(std::filesystem::path dir, u64 cap_bytes = TextureEncodeCache::kDefaultCapBytes,
                                                           std::string build = TextureEncodeCache::running_build_identity_text());
Result<TextureImportResult> import_texture_cached(const TextureImportRequest&);

}  // namespace echo::importers

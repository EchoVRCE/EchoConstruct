#include <echo/assembler/package.hpp>

#include "package_image.hpp"

#include <echo/codecs/tables.hpp>

#include <algorithm>
#include <cstring>
#include <map>
#include <mutex>

namespace echo {
namespace {

BuilderState& state(PackageBuilder& b) noexcept { return static_cast<BuilderState&>(b); }
const BuilderState& state(const PackageBuilder& b) noexcept {
    return static_cast<const BuilderState&>(b);
}

u64 fnv1a(const u8* data, std::size_t size, u64 seed) noexcept {
    u64 h = seed;
    for (std::size_t i = 0; i < size; ++i) {
        h ^= data[i];
        h *= 0x00000100000001B3ull;
    }
    return h;
}

bool index_order_less(const BuilderState::Artifact& a, const BuilderState::Artifact& b) noexcept {
    const auto at = static_cast<u64>(a.type);
    const auto bt = static_cast<u64>(b.type);
    if (at != bt) return signed64_less(at, bt);
    return signed64_less(static_cast<u64>(a.name), static_cast<u64>(b.name));
}

constexpr std::size_t kSealedRetained = 8;

std::mutex& sealed_mutex() {
    static std::mutex m;
    return m;
}
std::map<u64, std::vector<IdentityRange>>& sealed_store() {
    static std::map<u64, std::vector<IdentityRange>> store;
    return store;
}
std::vector<u64>& sealed_order() {
    static std::vector<u64> order;
    return order;
}

}  // namespace

BuilderState::Artifact* BuilderState::find(ResourceTypeHash type, ResourceNameHash name) noexcept {
    for (Artifact& a : artifacts) {
        if (a.type == type && a.name == name) return &a;
    }
    return nullptr;
}

void PackageBuilder::add(ResourceTypeHash type, ResourceNameHash name, SpecId layout,
                         std::span<const u8> bytes) {
    BuilderState& s = state(*this);
    if (s.sealing) {
        // Phase two (D-13): this is the only code in the program that may touch Package's storage.
        if (!s.package) {
            // Sized once: growing a level-sized buffer by doubling holds two copies of it at each step.
            s.package = std::unique_ptr<Package>(new Package());
            std::size_t total = 0;
            for (const BuilderState::Artifact& a : s.artifacts) total += a.bytes.size();
            s.package->bytes_.reserve(total);
            s.package->index_.reserve(s.artifacts.size());
        }
        s.package->index_.push_back({type, name, layout, static_cast<u32>(bytes.size())});
        s.package->bytes_.insert(s.package->bytes_.end(), bytes.begin(), bytes.end());
        return;
    }
    BuilderState::Artifact artifact;
    artifact.type = type;
    artifact.name = name;
    artifact.layout = layout;
    artifact.bytes.assign(bytes.begin(), bytes.end());
    s.artifacts.push_back(std::move(artifact));
}

// The SOLE SINK for a LevelToken's value. It writes the identity into an artifact AND records the
// byte range while doing so, so a range cannot be forgotten and `identity-isolation` diffs against
// a declaration made by construction rather than by a stage remembering to make it.
void PackageBuilder::write_identity(ResourceTypeHash type, ResourceNameHash name, u32 offset,
                                    const model::LevelToken& token) {
    BuilderState& s = state(*this);
    BuilderState::Artifact* artifact = s.find(type, name);
    if (artifact == nullptr) {
        s.diagnostics.push_back({Severity::Blocking, "ASM.IDENTITY.NOARTIFACT",
                                 "write_identity names an artifact that was never added", {}, {}});
        return;
    }
    if (offset == kIdentityNameSlot) {
        // D-16: naming the artifact after the level. The builder is the only code that can see a
        // token's value, so it is the only code that can do this, and it records the range while
        // doing it — the same rule the contract already applies to identity bytes.
        artifact->name = static_cast<ResourceNameHash>(token.value());
        s.identity_ranges.push_back({type, artifact->name, kIdentityNameSlot,
                                     static_cast<u32>(sizeof(u64))});
        return;
    }
    if (static_cast<std::size_t>(offset) + sizeof(u64) > artifact->bytes.size()) {
        s.diagnostics.push_back({Severity::Blocking, "ASM.IDENTITY.RANGE",
                                 "write_identity names a range outside the artifact", {}, {}});
        return;
    }
    // A null LevelToken means "no parent". The engine's on-disk encoding of an unset CSymbol64 is
    // all-ones, not zero — r14_glb_global_root ships 0xFFFFFFFFFFFFFFFF — so the sink translates.
    // This is the only place that can: nothing else may see a token's value.
    const u64 written = token.is_null() ? codecs::kUnsetSymbol : token.value();
    std::memcpy(artifact->bytes.data() + offset, &written, sizeof written);
    s.identity_ranges.push_back({type, name, offset, static_cast<u32>(sizeof(u64))});
}

void PackageBuilder::declare_identity_range(ResourceTypeHash type, ResourceNameHash name, u32 offset,
                                            u32 length) {
    state(*this).identity_ranges.push_back({type, name, offset, length});
}

std::size_t PackageBuilder::artifact_count() const noexcept {
    return state(*this).artifacts.size();
}

// ─────────────────────────────────────────────────────────────────────────────
// Package
// ─────────────────────────────────────────────────────────────────────────────
// ★★★ THE HASH IS OVER THE SHIPPED FILE IMAGE, NOT OVER A SUMMARY OF IT.
//
//     It used to fold `{type, name, bytes}` per entry plus the payload -- omitting the layout
//     column, which SHIPS. Every determinism check in the project compares this number or something
//     derived from it, so all of them were blind to a package that described its artifacts
//     differently, and stayed green while the bytes on disk diverged. See package_image.hpp: the
//     hash and the writer now walk one function, so the omission cannot be re-made in either.
//
//     `noexcept` is preserved by construction: the walk allocates nothing and the fold is in place.
u64 Package::content_hash() const noexcept {
    u64 h = 0xCBF29CE484222325ull;
    package_image::walk(index_, bytes_,
                        [&h](const u8* p, std::size_t n) { h = fnv1a(p, n, h); });
    return h;
}

std::span<const Package::IndexEntry> Package::index() const& noexcept { return index_; }

std::span<const u8> Package::bytes() const& noexcept { return bytes_; }

// ─────────────────────────────────────────────────────────────────────────────
// AssembleCtx
// ─────────────────────────────────────────────────────────────────────────────
const model::Document& AssembleCtx::doc() const noexcept {
    return *static_cast<const CtxState&>(*this).document;
}

PackageBuilder& AssembleCtx::pkg() noexcept { return *static_cast<CtxState&>(*this).builder; }

void AssembleCtx::report(Diagnostic diagnostic) {
    static_cast<CtxState&>(*this).diagnostics.push_back(std::move(diagnostic));
}

// ─────────────────────────────────────────────────────────────────────────────
// Sealing
// ─────────────────────────────────────────────────────────────────────────────
std::vector<IdentityRange> sealed_identity_ranges(u64 content_hash) {
    const std::lock_guard<std::mutex> lock(sealed_mutex());
    const auto it = sealed_store().find(content_hash);
    if (it == sealed_store().end()) return {};
    return it->second;
}

Result<Package> seal_package(BuilderState& builder) {
    if (builder.artifacts.empty()) {
        return Result<Package>(std::vector<Diagnostic>{
            Diagnostic{Severity::Blocking, "ASM.PACKAGE.EMPTY",
                       "the assembler produced no artifacts; a package with no entries is not a level",
                       {}, {}}});
    }

    std::stable_sort(builder.artifacts.begin(), builder.artifacts.end(), index_order_less);

    builder.sealing = true;
    for (const BuilderState::Artifact& a : builder.artifacts) builder.add(a.type, a.name, a.layout, a.bytes);
    builder.sealing = false;

    Package package = std::move(*builder.package);
    builder.package.reset();

    {
        const std::lock_guard<std::mutex> lock(sealed_mutex());
        const u64 hash = package.content_hash();
        auto& store = sealed_store();
        auto& order = sealed_order();
        if (store.find(hash) == store.end()) {
            order.push_back(hash);
            while (order.size() > kSealedRetained) {
                store.erase(order.front());
                order.erase(order.begin());
            }
        }
        store[hash] = builder.identity_ranges;
    }
    return Result<Package>(std::move(package));
}

}  // namespace echo

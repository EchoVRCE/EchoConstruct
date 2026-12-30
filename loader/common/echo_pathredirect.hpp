#pragma once

// The FileOpen / FileExists path redirect (HOOK_LOADER_DESIGN.md 10.3 stage B), scoped to one
// package name hash.
//
// AddManifestPackage builds "<dataroot>/<plat>/manifests/%016llx" and
// "<dataroot>/<plat>/packages/%016llx_%u" against the STOCK data root, where our hash does not
// exist. This rewrites exactly those two patterns, for exactly our hash, into the loader's staging
// directory. Every other path -- including both stock boot manifests -- passes through untouched,
// which is what keeps the mount additive instead of a data-root replacement.
//
// Runs on engine threads inside a file-IO hook: no allocation, no locks, no statics.

#include <cstddef>
#include <cstdint>

namespace echo::loader {

// The engine converts the incoming narrow path into a 0x200-wide-character stack buffer before it
// touches the filesystem (measured from FileExists). A rewritten path longer
// than that buffer would be silently truncated, so the redirect refuses instead of producing one.
inline constexpr std::size_t kEnginePathChars = 0x200;

struct RedirectConfig {
    std::uint64_t package_hash{};
    const char*   stage_root{};   // absolute, no trailing separator
    const char*   platform{};     // the engine's platform directory, "win10" on this build
};

enum class RedirectOutcome {
    NotOurs = 0,        // pass through untouched; stock resolves normally
    Manifest,           // matched  .../manifests/<H>
    Package,            // matched  .../packages/<H>_<n>
    RefusedTooLong,     // ours, but the rewritten path exceeds what the engine can carry
    RefusedStockHash,   // the configured hash is a stock boot manifest -- never shadow stock
    RefusedBadConfig,   // stage root or platform missing
};

const char* redirect_outcome_name(RedirectOutcome) noexcept;

// True for the two package manifests the engine mounts at boot (HOOK_LOADER_DESIGN.md 10.2).
// Claiming either would replace stock content rather than add to it.
bool is_stock_package_hash(std::uint64_t) noexcept;

// Writes the rewritten path into `out` and returns Manifest or Package when `path` is ours.
// `out` is left untouched for every other outcome.
RedirectOutcome redirect_package_path(const RedirectConfig& cfg, const char* path,
                                      char* out, std::size_t out_cap) noexcept;

}  // namespace echo::loader
